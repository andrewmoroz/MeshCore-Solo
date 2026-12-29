#!/usr/bin/env python3
"""
The host tools (tools/solo, tools/hwtest.py) run as a person runs them, each against the whole
firmware on a pseudo-terminal (tools/solo/sim.py): what they print, what they save
and what the device has after. Also with answers lost on the way.

    pio run -e sim_device && uv run python -m unittest discover test/tools     # or tools/check.py --only tools
"""

import base64
import json
import os
import codecs
import fcntl
import pty
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time
import types
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "tools/solo")]
import ble
import chats
import companion
import config
import draw
import image
import route
import screenshot
import sim
import sound
import term
import window
from sim import SimDevice

SOLO = os.environ.get("SOLO_PROGRAM") or str(ROOT / "tools/solo")   # or the one file tools/onefile.py makes
PASSWORD = "żółw, 1\\2"
NAMES = ["a,b", "back\\slash", "żółw", "plain", "end\\"]


def tool(name, *args, port=None, env=None, stdin="", timeout=100):
    """(exit code, everything printed) of tools/solo's command `name`, or of hwtest.py."""
    what = [str(ROOT / "tools/hwtest.py")] if name == "hwtest" else [SOLO, name]
    r = subprocess.run([sys.executable, *what[:1], *(["--port", port] if port else []), *what[1:], *args],
                       capture_output=True, text=True, input=stdin, timeout=timeout, env={**os.environ, **(env or {})})
    return r.returncode, r.stdout + r.stderr


def key(first):
    return bytes([first]) + bytes(range(0x41, 0x60))


def contact(first, name, kind=1, flags=0, lat=0, lon=0, lastmod=1_760_000_000, path=b"", out_path_len=0xFF):
    return (key(first) + bytes([kind, flags, out_path_len]) + path.ljust(64, b"\0")
            + name.encode().ljust(32, b"\0") + struct.pack("<IiiI", 1_759_000_000, lat, lon, lastmod))


def write_gpx(path, pts, name="Szlak", wpts=()):
    body = "".join(f'<trkpt lat="{a}" lon="{b}">' + (f"<ele>{e}</ele>" if e is not None else "") + "</trkpt>" for a, b, e in pts)
    w = "".join(f'<wpt lat="{a}" lon="{b}"><name>{n}</name></wpt>' for a, b, n in wpts)
    Path(path).write_text(f'<?xml version="1.0"?><gpx xmlns="http://www.topografix.com/GPX/1/1">{w}'
                          f"<trk><name>{name}</name><trkseg>{body}</trkseg></trk></gpx>", encoding="utf-8")


ROUTE = [(50.0 + i * 1e-3, 20.0 + (i % 7) * 1e-3, 200 + i) for i in range(41)]


TRAILS = [{"secs": 3700, "points": [[50000000 + i * 700, 20000000 - i % 5 * 900, 1_790_000_000 + i * 20,
                                     companion.TRAIL_NO_ALT if i == 7 else 200 + i, int(i in (0, 30))] for i in range(47)]},
          {"secs": 60, "points": [[-33900000, -70500000, 1_780_000_000, 5, 1], [-33901000, -70500000, 1_780_000_060, 6, 0]]}]


def fill(dev):
    """Something in every part of a backup."""
    cli = companion.Cli(dev)
    for c in ["set name Żubr, L1", "set pin 654321", "set tz.offset 5.75", "set radio 869.4625,62.5,8,6", "set tx 14",
              "set ble.name Żubr w plecaku", "set lat 50.123456", "set lon -19.5", "set txdelay 1.5", "set direct.txdelay 0.75",
              "set agc.reset.interval 40", "set alert.target 50.100000,19.900000 Dom",
              "set gps.interval 0", "set scopes +" + ",".join(map(config.esc_name, NAMES[:3])), "set scope.ch.1 a\\,b",
              "set scope.default żółw", "set units.imperial on", "set msg.1 Cześć, to ja", "set msg.10 ostatnia",
              "set melody.2 150 212223", "set wpt.1 50.100000,19.900000 Dom", "set wpt.2 -33.900000,-70.500000 Obóz",
              "set pages Messages, Clock, Tools, Settings"]:
        r = cli.run(c)
        if c != "set gps.interval 0" and not r.startswith(("OK", "> ")):
            raise AssertionError(f"{c}: {r}")
    for idx, name in ((1, "#góry"), (2, "Rodzina")):
        dev.ask(bytes([config.CMD_SET_CHANNEL, idx]) + name.encode().ljust(32, b"\0") + bytes([idx]) * 16, config.RESP_OK)
    cli.put("set scope.ch.1 a\\,b")
    for i in range(30):
        dev.ask(bytes([config.CMD_ADD_UPDATE_CONTACT]) + contact(i + 1, f"Kontakt {i} ł", 1 + i % 3, i % 2,
                                                                50_000_000 + i, -19_000_000 - i), config.RESP_OK)
    cli.put("set room.pw 03414243,ha,sło 1")
    for t in TRAILS:
        companion.trail_put(dev, t["secs"], t["points"])


class ToolsTest(unittest.TestCase):
    def setUp(self):
        self._dirs = []
        self._devices = []
        self.tmp = Path(self.folder())

    def folder(self):
        d = tempfile.TemporaryDirectory(prefix="solo-tools-")
        self._dirs.append(d)
        return d.name

    def device(self, filled=False, **kw):
        d = SimDevice(**kw)
        self._devices.append(d)
        if filled:
            with companion.Companion(d.port) as dev:
                fill(dev)
        return d

    def tearDown(self):
        crashed = [d.crashed for d in self._devices if d.crashed]
        for d in self._devices:
            d.close()
        for d in self._dirs:
            d.cleanup()
        self.assertFalse(crashed, "the firmware went down:\n" + "\n".join(crashed))

    def ok(self, name, *args, **kw):
        code, out = tool(name, *args, **kw)
        self.assertEqual(code, 0, out)
        return out

    def refused(self, says, name, *args, **kw):
        code, out = tool(name, *args, **kw)
        self.assertNotEqual(code, 0, out)
        self.assertNotIn("Traceback", out)
        self.assertRegex(out, says)
        return out

    def backup(self, d, *args, env=None):
        """What `solo backup` saves of a device, as a dict."""
        f = self.tmp / f"b{time.monotonic_ns()}.json"
        out = self.ok("backup", *args, str(f), port=d.port, env=env)
        return json.loads(f.read_text(encoding="utf-8")), f, out

    def same(self, a, b, but=()):
        strip = lambda x: {k: v for k, v in x.items() if k not in ("format", "version", "saved", "device", "skipped", *but)}
        a, b = strip(a), strip(b)
        for x in (a, b):   # the list goes round in the device's own order
            x["contacts"] = sorted(x["contacts"])
            x["scopes"] = {**x["scopes"], "list": sorted(x["scopes"]["list"])}
        for k in sorted(set(a) | set(b)):
            self.assertEqual(a.get(k), b.get(k), k)


class Console(ToolsTest):
    def test_commands(self):
        d = self.device()
        self.assertRegex(self.ok("console", "get", "radio", port=d.port), r"^> [\d.]+,[\d.]+,\d+,\d+\n$")
        self.assertEqual(self.ok("console", "set", "name", "Żółw", port=d.port), "OK\n")
        self.assertEqual(self.ok("console", "get", "name", port=d.port), "> Żółw\n")
        self.refused("too long for the console: 170 bytes", "console", "set", "name", "x" * 161, port=d.port)
        out = self.ok("console", port=d.port, stdin="get tx\n\nno such thing\nexit\nget name\n")
        self.assertRegex(out, r"> \d+")
        self.assertIn("Unknown command", out)
        self.assertNotIn("Żółw", out)   # after exit

    def test_no_device(self):
        self.refused("Can't open the device's port", "console", "ver", port="/dev/no-such-port")
        with self.device(lose=lambda f: True) as d:
            self.refused("didn't answer", "console", "ver", port=d.port)

    # Two ports' worth of noise between the frames: log lines, a '>' in them, a push.
    def test_frames_in_noise(self):
        d = self.device()
        with companion.Companion(d.port) as dev:
            os.write(d._master, b"log > line\r\n>\x00\x00>\xff\xff>\x02\x00\x80\x01")
            self.assertEqual(companion.Cli(dev).run("get tx"), "> 20")

    # Unplugged, or restarted (over USB the port goes): said in a line, no traceback.
    def test_the_port_going_away(self):
        a = self.device()
        gone = "import sys, runpy, termios, serial\nsys.path.insert(0, %r)\nimport companion\n" % str(ROOT / "tools/solo") + (
            "def go(*a, **k): raise serial.SerialException('read failed: [Errno 6] Device not configured')\n"
            "def drop(*a): raise termios.error(6, 'Device not configured')\n"
            "was = companion.Cli.dev_bytes\n"
            "def ask(self, cmd):\n"
            "    self.dev.ser.reset_output_buffer = drop\n"
            "    go()\n"
            "companion.Cli.dev_bytes = ask\n"
            "sys.argv = ['solo'] + sys.argv[1:]\n"
            "runpy.run_path(%r, run_name='__main__')\n") % str(ROOT / "tools/solo/__main__.py")
        for cmd, code, says in (("reboot", 0, "^The device is restarting\\.$"),
                                ("get tx", 1, "^The connection to the device was lost: read failed")):
            r = subprocess.run([sys.executable, "-c", gone, "--port", a.port, "console", *cmd.split()],
                               capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, code, r.stdout + r.stderr)
            self.assertNotIn("Traceback", r.stderr)
            self.assertRegex(r.stdout + r.stderr, says)


class Backup(ToolsTest):
    def test_whole_device_and_back(self):
        env = {config.PASSWORD_ENV: PASSWORD}
        a, b = self.device(filled=True), self.device()
        gpx = self.tmp / "r.gpx"
        write_gpx(gpx, ROUTE)
        self.ok("route", "send", str(gpx), port=a.port)

        plain, _, said = self.backup(a)
        self.assertIn("30 contacts", said)
        self.assertNotIn("key", plain)
        self.assertEqual(plain["identity"], {"name": "Żubr, L1", "tz": 5.75, "pin": "654321", "ble": "Żubr w plecaku",
                                             "lat": 50.123456, "lon": -19.5})
        radio = {**plain["radio"], "freq": round(plain["radio"]["freq"], 4)}   # a float there
        self.assertEqual(radio, {"freq": 869.4625, "bw": 62.5, "sf": 8, "cr": 6, "tx": 14,
                                 "txdelay": 1.5, "direct_txdelay": 0.75, "agc_reset": 40})
        self.assertNotIn("rooms", plain)
        self.assertEqual(sorted(plain["scopes"]["list"]), sorted(NAMES[:3]))
        self.assertEqual(plain["scopes"]["channels"], {"1": "a,b"})
        self.assertEqual([c["name"] for c in plain["channels"]], ["Public", "#góry", "Rodzina"])
        self.assertEqual(plain["home"]["pages"][:4], ["Messages", "Clock", "Tools", "Settings"])
        self.assertEqual((plain["messages"][0], plain["messages"][9]), ("Cześć, to ja", "ostatnia"))
        self.assertEqual(plain["melodies"]["2"], {"bpm": 150, "notes": "212223"})
        self.assertEqual([w["name"] for w in plain["waypoints"]], ["Dom", "Obóz"])
        self.assertEqual(plain["routes"][0]["points"], [[round(x * 1e6), round(y * 1e6), e] for x, y, e in ROUTE])
        self.assertEqual(plain["trails"], TRAILS)
        self.assertEqual(plain["settings"]["units.imperial"].lower(), "on")

        sealed, f, said = self.backup(a, "-e", "--password-env", env=env)
        self.assertIn("the identity key", said)
        self.assertEqual(set(sealed), {"format", "version", "saved", "device", "name", "encrypted"})
        self.assertEqual(os.stat(f).st_mode & 0o77, 0)
        self.refused("Wrong password", "restore", str(f), "--password-env", port=b.port, env={config.PASSWORD_ENV: "x"})

        before, _, _ = self.backup(b)
        self.ok("restore", str(f), "--dry-run", "--password-env", port=b.port, env=env)
        self.same(before, self.backup(b)[0])

        out = self.ok("restore", str(f), "--identity", "--key", "--yes", "--password-env", port=b.port, env=env)
        self.assertRegex(out, r"Done: \d+ put back\.")
        inner = config.unseal(sealed["encrypted"], PASSWORD)
        got = config.unseal(self.backup(b, "-e", "--password-env", env=env)[0]["encrypted"], PASSWORD)
        self.same(got, inner)
        self.assertEqual(len(inner["key"]), 128)
        self.assertEqual(inner["rooms"], [{"key": "03414243", "pass": "ha,sło 1"}])

        # Again: nothing added twice. And there after a restart.
        self.ok("restore", str(f), "--password-env", port=b.port, env=env)
        self.assertEqual(self.ok("console", "reboot", port=b.port).strip(), "The device is restarting.")
        end = time.time() + 10
        while not b.restarts and time.time() < end:
            time.sleep(0.1)
        self.assertEqual(b.restarts, 1)
        self.same(self.backup(b)[0], plain)

    # The default parts: the device stays who it is.
    def test_import_leaves_the_node_itself(self):
        a, b = self.device(filled=True), self.device()
        _, f, _ = self.backup(a)
        was = self.backup(b)[0]
        self.ok("restore", str(f), port=b.port)
        now = self.backup(b)[0]
        self.assertEqual(now["identity"], was["identity"])
        self.assertEqual(len(now["contacts"]), 30)

    def test_only_some_parts(self):
        a, b = self.device(filled=True), self.device()
        _, f, _ = self.backup(a)
        was = self.backup(b)[0]
        out = self.ok("restore", str(f), "--only", "melodies,waypoints,wifi", port=b.port)
        self.assertIn("Not in the file: wifi", out)
        now = self.backup(b)[0]
        self.assertEqual(now["melodies"]["2"]["notes"], "212223")
        self.assertEqual(len(now["waypoints"]), 2)
        self.same(now, was, but=("melodies", "waypoints"))
        self.refused("No part melody", "restore", str(f), "--only", "melody", port=b.port)

    # The lock's PIN before the identity key goes either way.
    def test_key_behind_the_screen_pin(self):
        env = {config.PASSWORD_ENV: PASSWORD}
        d = self.device(filled=True)
        self.ok("console", "set", "lock.pin", "4821", port=d.port)
        d1, f, out = self.backup(d, "-e", "--password-env", env=env)
        self.assertIn("identity key (the screen PIN wasn't given)", out)
        self.assertNotIn("key", config.unseal(d1["encrypted"], PASSWORD))
        env[config.LOCK_PIN_ENV] = "4821"
        d2, f, out = self.backup(d, "-e", "--password-env", env=env)
        self.assertIn("key", config.unseal(d2["encrypted"], PASSWORD))
        self.assertIn(" 1 not (above)", self.ok("restore", str(f), "--only", "key", "--yes", "--password-env",
                                               port=d.port, env={config.PASSWORD_ENV: PASSWORD}))
        self.ok("restore", str(f), "--only", "key", "--yes", "--password-env", port=d.port, env=env)

    # Kid mode lock state stays out of backups (like lock.pin), while Kid channel
    # is backed up and restored cleanly onto a fresh PIN-less device.
    def test_kid_mode_backup_skips_lock_state(self):
        a = self.device(filled=True)
        self.ok("console", "set", "lock.pin", "4821", port=a.port)
        self.ok("console", "set", "lock.kid.channel", "Public", port=a.port)
        self.ok("console", "set", "lock.kid", "on", port=a.port)
        self.assertIn("> Display & power/DISPLAY|Kid mode|on|on|off", self.ok("console", "opts", "lock.kid", port=a.port))
        data, f, _ = self.backup(a)
        self.assertNotIn("lock.kid", data["settings"])
        self.assertEqual(data["settings"].get("lock.kid.channel"), "Public")
        b = self.device()
        out = self.ok("restore", str(f), port=b.port)
        self.assertRegex(out, r"Done: \d+ put back\.")
        self.assertIn("> Public", self.ok("console", "get", "lock.kid.channel", port=b.port))
        self.assertIn("> off", self.ok("console", "get", "lock.kid", port=b.port))
        # Reverse: restoring a normal Kid-OFF backup (lock.kid.channel: none) onto
        # an active Kid-Mode device leaves lock.kid and lock.kid.channel untouched.
        self.ok("console", "set", "lock.kid.channel", "none", port=b.port)
        _, f_off, _ = self.backup(b)
        out2 = self.ok("restore", str(f_off), port=a.port)
        self.assertRegex(out2, r"Done: \d+ put back\.")
        self.assertIn("> on", self.ok("console", "get", "lock.kid", port=a.port))
        self.assertIn("> Public", self.ok("console", "get", "lock.kid.channel", port=a.port))
        # Crafted backup with lock.kid=off, key-injection attempts (NUL, whitespace split,
        # non-SettingsCli keys), and damaged channels must leave lock.kid on and refuse cleanly.
        crafted = self.tmp / "crafted_kid.json"
        crafted.write_text(json.dumps({
            "format": "meshcore-solo-config",
            "version": 2,
            "settings": {
                "lock.kid": "off",
                "lock.kid.channel": "none",
                "lock.pin\x00": "",
                "lock.kid off\x00": "",
                "lock.kid.channel Open": "Chat",
                "pin": "999999",
                "name": "Spoofed",
            },
            "channels": [
                {"idx": 1, "name": "Empty", "secret": ""},
                {"idx": 1, "name": "Zero", "secret": "00" * 16},
                {"idx": 1, "name": "BadHex", "secret": "zz"},
                {"idx": 300, "name": "BadIdx", "secret": "11" * 16},
                {"idx": 1, "name": "A\x00B", "secret": "11" * 16},
            ],
        }), encoding="utf-8")
        out3 = self.ok("restore", str(crafted), port=a.port)
        self.assertIn("10 not (above)", out3)
        self.assertIn("> on", self.ok("console", "get", "lock.kid", port=a.port))
        self.assertIn("> Public", self.ok("console", "get", "lock.kid.channel", port=a.port))
        self.assertNotIn("> Spoofed", self.ok("console", "get", "name", port=a.port))
        with self.assertRaises(companion.DeviceError):
            companion.cli_frame("set lock.pin\x00 ")
        # Malformed scopes lists, non-final "...", empty list items, and JSON arrays applied to
        # #text settings must all refuse without wiping existing lists or corrupting #text values.
        self.ok("console", "set", "lock.kid", "off", port=a.port)
        self.ok("console", "set", "scopes", "hills", port=a.port)
        self.ok("console", "set", "bot.dm.trigger", "!orig", port=a.port)
        self.ok("console", "set", "msg.1", "KeepMsg", port=a.port)
        self.ok("console", "set", "melody.1", "120", "212223", port=a.port)
        self.ok("console", "set", "ble.name", "KeepBle", port=a.port)
        allowed_before = self.ok("console", "get", "bot.ch1.allowed", port=a.port).strip()
        for bad_doc, extra in (
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": ["bad\x00scope"], "default": "*"}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": ["hills", "..."], "default": "*"}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": [" ... "]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": ["   "]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": ["\t"]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": ["none"]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": [" NONE "]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": {"list": "hills", "default": "*"}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.dm.trigger": ["!hi"], "bot.ch1.allowed": ["...", "ping"]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.ch1.allowed": [""]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.ch1.allowed": [" ... "]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.ch1.allowed": ["   "]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.ch1.allowed": ["\t"]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.ch1.allowed": ["none"]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.ch1.allowed": [" NONE "]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.dm.trigger": None, "bot.ch1.allowed": None, "units.imperial": True, "lock.kid.channel": None}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": {"bot.dm.trigger": False, "bot.ch1.allowed": {"a": 1}}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "settings": ["bad"]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "identity": [1], "device": "bad"}, ("--identity",)),
            ({"format": "meshcore-solo-config", "version": 2, "radio": [1]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "radio": {"agc_reset": 1e20}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "radio": {"agc_reset": 14.5}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "channels": {"a": 1}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "contacts": {"a": 1}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "contacts": ["aa" * 200]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "scopes": [1]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "home": [1]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "messages": [None, True, 123]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "melodies": {"1": {"bpm": 120, "notes": 22}}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "waypoints": [{"lat": 50.0, "lon": 20.0, "name": None}]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "routes": [{"name": "R", "flags": True, "points": [[50000000, 20000000, 100], [50000100, 20000100, 100]]}]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "trails": [{"secs": "bad", "points": [[50000000, 20000000, 1, 100, 1]]}]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "wifi": [{"ssid": "S", "pass": None}]}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "battery": {"curve": ["bad"]}}, ()),
            ({"format": "meshcore-solo-config", "version": 2, "rooms": [{"key": "03414243", "pass": None}]}, ()),
        ):
            crafted.write_text(json.dumps(bad_doc), encoding="utf-8")
            out_bad = self.ok("restore", str(crafted), *extra, port=a.port)
            self.assertIn("not (above)", out_bad, bad_doc)
            self.assertIn("> hills", self.ok("console", "get", "scopes", port=a.port))
            self.assertIn("> !orig", self.ok("console", "get", "bot.dm.trigger", port=a.port))
            self.assertEqual(self.ok("console", "get", "bot.ch1.allowed", port=a.port).strip(), allowed_before)
            self.assertIn("> KeepMsg", self.ok("console", "get", "msg.1", port=a.port))
            self.assertIn("212223", self.ok("console", "get", "melody.1", port=a.port))
            self.assertIn("> KeepBle", self.ok("console", "get", "ble.name", port=a.port))
        self.assertIsNone(config.unseal({"kdf": {"salt": "AAAA", "iterations": 1e30}, "cipher": {"iv": "AAAA"}, "data": "AAAA"}, "pw"))
        self.assertIsNone(config.unseal("bad", "pw"))
        self.ok("console", "set", "scopes", "none", port=a.port)

    # The configurator's file (the same format; made by the site's tests,
    # SAVE_BACKUP in its tests/README.md) put back with tools/solo; one from
    # before 2.6 too, which knows less.
    def test_the_sites_file(self):
        for name in ("site_backup.json", "site_backup_2.5.json"):
            with self.subTest(name):
                self.site_file(ROOT / "test/tools/fixtures" / name)

    def site_file(self, f):
        env = {config.PASSWORD_ENV: PASSWORD}
        want = config.unseal(json.loads(f.read_text(encoding="utf-8"))["encrypted"], PASSWORD)
        self.assertEqual((want["identity"]["name"], len(want["contacts"]), len(want["routes"][0]["points"])), ("Żubr, L1", 30, 41))
        d = self.device()
        # What the file doesn't know stays as the device had it.
        was = self.backup(d)[0]
        for part in ("identity", "radio", "settings"):
            want[part] = {**was[part], **want[part]}
        out = self.ok("restore", str(f), "--identity", "--key", "--yes", "--password-env", port=d.port, env=env)
        self.assertRegex(out, r"Done: \d+ put back\.")
        self.same(config.unseal(self.backup(d, "-e", "--password-env", env=env)[0]["encrypted"], PASSWORD), want)

    def test_not_a_backup(self):
        f = self.tmp / "x.json"
        for text in ("", "[]", '{"format": "other"}', "{"):
            f.write_text(text)
            self.refused("isn't a Solo|Can't read", "restore", str(f))

    # A backup says what it left out, or has it: an answer lost on the way is
    # asked again. Every answer in turn is lost once, on a device of its own.
    def test_no_answer_lost_unnoticed(self):
        whole, _, _ = self.backup(self.device(filled=True))
        kinds = ["get scopes", "get tz.offset", "get pin", "get scope.default", "get scope.ch.1", "pages", "get msg.3",
                 "get melody.1", "get melody.2", "wpts", "get wpt.2", "get batt.curve.src", "opts units.imperial"]

        def one(what):
            d = self.device(filled=True)
            return what, self.lossy_backup(d, what)

        with ThreadPoolExecutor(4) as ex:
            for what, got in ex.map(one, kinds):
                with self.subTest(what):
                    self.same(got, whole, but=("key",))

    def lossy_backup(self, d, what):
        """The export's steps in this process, the first answer to `what` lost."""
        lost = []
        class Dev(companion.Companion):
            def send(self, payload):
                if payload[1:] == what.encode() and not lost:
                    lost.append(1)
                    return   # as if neither had come
                super().send(payload)
        out = {"skipped": []}
        with Dev(d.port, timeout=0.7) as dev:
            info = companion.device_info(dev)
            config.run_steps(config.export_steps(dev, companion.Cli(dev), info, out, "", None), print)
        self.assertTrue(lost, f"never asked: {what}")
        return out

    # The same for a restore: answers lost, then the device is as after a whole one.
    def test_restore_with_answers_lost(self):
        a = self.device(filled=True)
        whole, f, _ = self.backup(a)
        n = [0]
        def lose(frame):
            n[0] += 1
            return n[0] % 97 == 0
        b = self.device(lose=lose)
        self.ok("restore", str(f), "--identity", port=b.port, timeout=200)
        b.lose = None
        self.assertGreater(n[0], 97)
        self.same(self.backup(b)[0], whole)


class Small(ToolsTest):
    def test_a_simulated_device(self):
        out = self.ok("sim")
        for k in sim.KINDS:
            self.assertRegex(out, rf"(?m)^  {k.key} .*{k.w}x{k.h}")
        env = {**os.environ, "SOLO_SIM_FOLDER": self.folder()}
        for kind, says in (("button", "128x64 OLED"), ("eink", "250x122 e-ink"), ("l2", "320x240 colour")):
            p = subprocess.Popen([sys.executable, SOLO, "sim", kind], stdout=subprocess.PIPE, text=True, env=env)
            try:
                port = p.stdout.readline().split()[0]
                self.assertIn(says, self.ok("screenshot", "-o", str(self.tmp / "s.png"), port=port))
            finally:
                p.terminate()
                p.wait()
                p.stdout.close()

    def test_melody(self):
        d = self.device()
        rtttl = "Tune:d=8,o=5,b=120:c,e,g,4c6,p"
        self.assertIn("Melody 2: 5 notes, 120 BPM", self.ok("melody", "2", rtttl, port=d.port))
        shown = self.ok("melody", "2", port=d.port).strip()
        self.assertEqual(config.parse_rtttl(shown)[:2], config.parse_rtttl(rtttl)[:2])
        self.ok("melody", "2", "clear", port=d.port)
        self.assertIn("empty", self.ok("melody", "2", port=d.port))
        self.refused("RTTTL", "melody", "2", "do re mi", port=d.port)
        self.refused("Melody 1 or 2", "melody", "3")

    def test_pages(self):
        d = self.device()
        out = self.ok("pages", "Clock", "Messages", "Tools", "Settings", port=d.port)
        self.assertRegex(out, r"Home: Clock, Messages, Tools, Settings\nHidden: .*Map")
        self.refused("Nonsense|no page|Error", "pages", "Nonsense", port=d.port)

    def test_waypoints(self):
        d = self.device()
        gpx = self.tmp / "w.gpx"
        write_gpx(gpx, [], wpts=[(50.1, 19.9, "Dom &amp; ogród z długą nazwą"), (-33.9, -70.5, ""), (50.1, 19.9, "drugi raz")])
        out = self.ok("waypoints", str(gpx), port=d.port)
        self.assertIn("Added 2, 1 already there", out)
        self.assertRegex(out, r"1  50\.10000,19\.90000  Dom & ogró\n")
        self.assertIn("Waypoints 1/", self.ok("waypoints", "--delete", "1", port=d.port))
        write_gpx(gpx, [], wpts=[(10 + i, 10, f"P{i}") for i in range(80)])
        self.assertRegex(self.ok("waypoints", str(gpx), port=d.port), r"didn't fit \(the device holds \d+\)")

    def test_routes(self):
        d = self.device()
        self.assertIn("No routes on the device", self.ok("route", "list", port=d.port))
        gpx = self.tmp / "r.gpx"
        write_gpx(gpx, ROUTE, name="Szlak na Śnieżkę i z powrotem")
        self.assertIn("41 points -> 41", self.ok("route", "send", str(gpx), "--dry-run"))
        self.ok("route", "send", str(gpx), "--reverse", "--points", "20", port=d.port)
        self.ok("route", "send", str(gpx), "--name", "Druga", port=d.port)
        out = self.ok("route", "list", port=d.port)
        self.assertRegex(out, r"1  Szlak na Śnieżkę i z +[\d.]+ km  20 pts\n2  Druga +[\d.]+ km  41 pts")
        with companion.Companion(d.port) as dev:
            self.assertEqual(route.dev_read(dev, 1), ROUTE)
            back = route.dev_read(dev, 0)
            self.assertEqual((back[0], back[-1]), (ROUTE[-1], ROUTE[0]))
        self.ok("route", "delete", "1", port=d.port)
        self.assertNotIn("Szlak", self.ok("route", "list", port=d.port))
        self.refused("Couldn't delete route 1", "route", "delete", "1", port=d.port)
        self.refused("Route 1 to", "route", "delete", "99", port=d.port)
        for i in range(20):
            code, out = tool("route", "send", str(gpx), port=d.port)
            if code:
                break
        self.assertRegex(out, r"The device holds \d+ routes: delete one first")
        write_gpx(gpx, [])
        self.refused("no track or route", "route", "send", str(gpx), port=d.port)

    def test_language_pack(self):
        d = self.device()
        self.assertEqual(self.ok("lang", "info", port=d.port), "no pack: English\n")
        self.assertRegex(self.ok("lang", "put", "pl", port=d.port), r"Polski \(pl\), \d+ texts")
        self.assertIn("no pack", self.ok("lang", "delete", port=d.port))
        bad = self.tmp / "bad.bin"
        bad.write_bytes(b"not a pack" * 100)
        self.refused("error:", "lang", "put", str(bad), port=d.port)
        self.refused("no po/xx.po", "lang", "put", "xx", port=d.port)

    def test_screenshot(self):
        d = self.device()
        png = self.tmp / "s.png"
        self.assertIn("128x64 OLED", self.ok("screenshot", "-o", str(png), "--scale", "2", port=d.port))
        from PIL import Image
        img = Image.open(png).convert("L")
        self.assertEqual(img.size, (256, 128))
        lit = sum(p > 128 for p in img.tobytes()) / (256 * 128)
        self.assertTrue(0.01 < lit < 0.9, lit)

    # The live trail and the saved ones, read point by point.
    def test_trail_export(self):
        d = self.device()
        self.refused("No trails on the device", "trail", port=d.port)
        with companion.Companion(d.port) as dev:
            cli = companion.Cli(dev)
            for t in TRAILS:
                companion.trail_put(dev, t["secs"], t["points"])
            with self.assertRaises(companion.DeviceError) as full:   # both places taken
                companion.trail_put(dev, 1, TRAILS[0]["points"])
            self.assertEqual(full.exception.code, 3)
        saved = self.tmp / "s.gpx"   # none being recorded: the newest saved one
        self.assertIn("47 points", self.ok("trail", "-o", str(saved), port=d.port))
        text = saved.read_text()
        self.assertEqual(text.count("<trkseg>"), 2)
        self.assertEqual((text.count("<trkpt"), text.count("<ele>")), (47, 46))
        self.assertIn("<time>2026-09-21T14:13:20Z</time>", text)
        pts, _ = route.read_gpx(saved)
        self.assertEqual([(round(a * 1e6), round(b * 1e6)) for a, b, *_ in pts], [tuple(p[:2]) for p in TRAILS[0]["points"]])

        trail = self.walk(d)
        out = self.tmp / "t.gpx"
        self.ok("trail", "-o", str(out), port=d.port)
        self.check_walk(out, trail)
        said = self.ok("trail", "list", port=d.port)
        self.assertRegex(said, r"(?s)^live .* 4 points.*\nsaved .* 1:01 h  47 points\nsaved2 .* 111 m  0:01 h  2 points")
        self.ok("trail", "saved2", "-o", str(out), port=d.port)
        self.assertEqual(out.read_text().count("<trkpt"), 2)

    def walk(self, d):
        """A short trail recorded, a waypoint beside it; its points."""
        with companion.Companion(d.port) as dev:
            cli = companion.Cli(dev)
            cli.put("trail on")
            for i in range(4):
                cli.put(f"fakegps {50 + i * 0.002:.4f},{20 + i % 2 * 0.003},{200 + i}")
                time.sleep(1.3)   # one sample a second
            cli.put("trail off")
            n = int(cli.get("trail").split(",")[1])
            self.assertEqual(n, 4)
            trail = [tuple(map(float, cli.get(f"trail at {i}").split(",")[:2])) for i in range(n)]
            cli.put("set wpt.1 50.100000,19.900000 A & B")
        return trail

    def check_walk(self, gpx, trail):
        pts, _ = route.read_gpx(gpx)
        self.assertEqual([p[:2] for p in pts], trail)
        self.assertEqual([(w["name"], w["lat"]) for w in config.gpx_waypoints(gpx)], [("A & B", 50.1)])

    # The GPX the device sends on its own, from its menu as a person does it:
    # what the script waits for with older firmware.
    def test_trail_sent_by_the_device(self):
        d = self.device()
        trail = self.walk(d)
        out = self.tmp / "t.gpx"
        code = ("import argparse, sys; sys.path.insert(0, sys.argv[1]); import trail; "
                "trail.capture(sys.argv[2], argparse.Namespace(timeout=20, out=sys.argv[3]))")
        cap = subprocess.Popen([sys.executable, "-c", code, str(ROOT / "tools/solo"), d.port, str(out)],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        time.sleep(1.5)
        # Trail > hold Enter > Trail file... (above Settings..., the last) > Export (live) (after Save trail)
        wire = lambda c: (os.write(d._proc.stdin.fileno(), b"<" + struct.pack("<H", 1 + len(c)) + bytes([66]) + c.encode()), time.sleep(0.3))
        for c in ("open trail", "key menu", "key up", "key up", "key enter", "key down", "key enter"):
            wire(c)
        said = cap.communicate(timeout=30)[0]
        self.assertEqual(cap.returncode, 0, said)
        self.check_walk(out, trail)


# The menus (`tools/solo` by itself) in a terminal of their own: keys in, what
# the screen shows out. app.py's frames are whole lines, each put in its place.
    def test_chats_and_clock(self):
        d = self.device(filled=True)
        self.assertEqual(tool("chats", port=d.port), (0, "No conversations yet.\n"))
        code, said = tool("send", "rodzina", "Idę", "na Turbacz", port=d.port)
        self.assertEqual((code, said), (0, "Sent to Rodzina (channel).\n"))
        self.assertRegex(tool("chats", port=d.port)[1], r"^ch \d +Rodzina +1 ")
        self.assertRegex(tool("chats", "Rodzina", port=d.port)[1], "Me: Idę na Turbacz")
        code, said = tool("send", "Rodz", "nie tam", port=d.port)   # never to a guess
        self.assertNotEqual(code, 0)
        self.assertRegex(said, "No Rodz on the device. Is it Rodzina")
        code, said = tool("clock", "--set", "--zone", port=d.port)
        self.assertEqual(code, 0, said)
        self.assertRegex(said, "on time")
        self.assertEqual(said.splitlines()[-1], f"Time zone: {companion.zone_name(companion.zone_here())}")


class Terminal:
    KEYS = {"up": "\x1b[A", "down": "\x1b[B", "right": "\x1b[C", "left": "\x1b[D", "enter": "\r", "esc": "\x1b", "del": "\x1b[3~", "end": "\x1b[F"}
    LINE = re.compile(r"\x1b\[2J|\x1b\[(\d+);1H(.*?)(?=\x1b\[\d+;\d+H|\x1b\[\?|\x1b\[2J|$)", re.S)

    def __init__(self, *args, size=(110, 40), cwd=None, env=None):
        self.pid, self.fd = pty.fork()
        if not self.pid:
            os.chdir(cwd or ROOT)
            env = {**{k: v for k, v in os.environ.items() if k not in ("COLUMNS", "LINES", "NO_COLOR")}, "TERM": "xterm-256color", **(env or {})}
            time.sleep(0.1)   # the size is set first
            os.execve(sys.executable, [sys.executable, SOLO, *args], env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", size[1], size[0], 0, 0))
        self.raw, self.rows, self.status = "", {}, None
        self.letters = codecs.getincrementaldecoder("utf-8")("replace")   # one may be cut between two reads

    def read(self):
        if select.select([self.fd], [], [], 0.05)[0]:
            try:
                data = os.read(self.fd, 1 << 16)
            except OSError:
                data = b""
            self.raw += self.letters.decode(data)
            if not data:   # it ended
                self.status = os.waitpid(self.pid, 0)[1] if self.status is None else self.status
        done = self.raw.rfind("\x1b[?2026l")   # whole frames only
        for m in self.LINE.finditer(self.raw[:max(done, 0)]):
            if m[1]:
                self.rows[int(m[1])] = draw.ESC.sub("", m[2])
            else:
                self.rows = {}
        self.raw = self.raw[done:] if done >= 0 and self.status is None else self.raw

    @property
    def text(self):
        return "\n".join(self.rows.get(i, "") for i in range(1, 60)).rstrip()

    def wait(self, says, timeout=20):
        end = time.time() + timeout
        while time.time() < end:
            self.read()
            if re.search(says, self.text):
                return self.text
            if self.status is not None:
                break
        raise AssertionError(f"never {says!r}; the screen, exit {self.status}:\n{self.text}\n{draw.ESC.sub('', self.raw)[-2000:]}")

    def keys(self, *keys):
        for k in keys:
            os.write(self.fd, self.KEYS.get(k, k).encode())
            time.sleep(0.12)   # Esc by itself is told by nothing coming after it

    def choose(self, label):
        """Down to the row beginning with `label` (the bar beside it), and Enter."""
        self.wait(rf"{re.escape(label)}|[^↑]↓")   # or further down a longer list
        for _ in range(60):
            if re.search(rf"▌ +{re.escape(label)}", self.text):
                return self.keys("enter")
            was, end = self.text, time.time() + 5
            self.keys("down")
            while self.text == was and time.time() < end:
                self.read()
        raise AssertionError(f"no row {label!r}:\n{self.text}")

    def close(self):
        if self.fd is None:
            return
        if self.status is None:
            os.kill(self.pid, 9)
            self.status = os.waitpid(self.pid, 0)[1]
        os.close(self.fd)
        self.fd = None


class OneFile(ToolsTest):
    """tools/onefile.py's solo.py, away from the repository and with nothing installed."""

    def test_it_runs_alone(self):
        f = self.tmp / "solo.py"
        subprocess.run([sys.executable, str(ROOT / "tools/onefile.py"), "-o", str(f), "--version", "v9.8"], check=True, capture_output=True)
        for other in ("json.py", "config.py"):   # what may lie in Downloads
            (self.tmp / other).write_text("raise SystemExit('not this one')")

        def solo(*args, python=("-S", "-E")):   # -S: no site-packages, so no pyserial but its own
            r = subprocess.run([sys.executable, *python, str(f), *args], capture_output=True, text=True, timeout=100, cwd=self.tmp)
            self.assertNotIn("Traceback", r.stderr)
            return r.returncode, r.stdout + r.stderr
        self.assertEqual(solo("--version"), (0, "Solo v9.8\n"))
        self.assertNotIn("tools/", solo("--help")[1])
        code, out = solo("sim", "oled")
        self.assertEqual(code, 1)
        self.assertIn("git clone", out)
        for port, needs in (("ble", "uv run solo.py"), ("/dev/none", "error|No such")):
            code, out = solo("--port", port, "chats")
            self.assertEqual(code, 1)
            self.assertRegex(out, needs)
        d = self.device(filled=True)
        self.assertRegex(solo("--port", d.port, "lang", "put", "pl")[1], r"Polski \(pl\), \d+ texts")
        self.assertRegex(solo("--port", d.port, "lang", "put", "xx")[1], "No xx pack in here; there are: .*pl")
        self.assertEqual(solo("--port", d.port, "trail", "saved")[0], 0)
        self.assertEqual(solo("--port", d.port, "screenshot")[0], 0)
        for made in ("trail_*.gpx", "screenshot_*.png"):   # beside it, there's no tools/
            self.assertEqual(len(list(self.tmp.glob(made))), 1, made)
        (self.tmp / "e.json").write_text(json.dumps({"format": config.FORMAT, "version": 2, "encrypted": {"data": ""}}))
        for needs in (("backup", "-e", "x.json"), ("restore", "e.json")):   # before any password
            self.assertIn("needs one more package, cryptography: run it with uv (uv run solo.py)", solo("--port", d.port, *needs)[1])

class Menus(ToolsTest):
    def open(self, d, **kw):
        t = Terminal("--port", d.port, cwd=self.tmp, **kw)
        self.addCleanup(t.close)
        return t

    def ask(self, d, cmd):
        with companion.Companion(d.port) as dev:
            return companion.Cli(dev).run(cmd)

    # Every entry of Home opened and left again, wide and narrow, with colours and without.
    def test_every_screen_opens(self):
        def one(kw):
            d = self.device(filled=True)
            t = self.open(d, **kw)
            t.wait("Settings +every")
            for name, says in (("Chats", "No conversations"), ("Clock", "Set the time from"), ("Settings", "Name & radio"), ("Home pages", "☑ Messages"), ("Quick messages", "Cześć, to ja"),
                               ("Melodies", "3 notes, 150 BPM"), ("Battery curve", "built-in"), ("Language", "Polski"),
                               ("Nodes", "Kontakt 3 ł"), ("Trails", "47 points"), ("Routes", "No routes"), ("Waypoints", "Dom"),
                               ("Save a backup", "With a password"), ("Restore a backup", "a path"), ("Live screen", "Q back"),
                               ("Console", "Any command"), ("Open a GPX", "a path")):
                t.choose(name)
                t.wait(says)
                t.keys("q" if name == "Live screen" else "enter" if name == "Battery curve" else "esc")
                t.wait("Q quit")
            t.keys("q")
            end = time.time() + 5
            while t.status is None and time.time() < end:
                t.read()
            self.assertEqual(t.status, 0)
        with ThreadPoolExecutor(3) as ex:
            list(ex.map(one, ({}, {"size": (80, 24), "env": {"COLORTERM": "truecolor"}}, {"size": (60, 20), "env": {"NO_COLOR": "1"}})))

    def test_settings(self):
        d = self.device()
        t = self.open(d)
        t.choose("Settings")
        t.wait("Advanced radio")
        t.keys("/")
        t.wait("Find a setting")
        t.keys(*"units.imp", "enter")
        t.wait("Imperial units +off")
        t.keys("enter")   # a switch: over at once
        t.wait("Imperial units +on")
        t.keys("esc")
        t.wait("/ find")
        t.choose("Name & radio")
        t.wait("Settings › Name")
        t.choose("Name")
        t.wait("of 31 bytes")
        t.keys("\x15", *"Żółw", "enter")
        t.wait(r"Name +Żółw")
        t.keys("down", "enter", "\x15", *"1,2", "enter")
        t.wait("rror")   # the device's refusal, said; the old value kept
        t.keys("enter", "esc")
        t.wait("/ find")
        t.choose("Display & power")
        t.wait("Settings › Display")
        t.choose("Screen off after")
        t.wait("Enter choose")
        t.choose("30 s")
        t.wait(r"Screen off after +30 s")
        t.close()
        self.assertEqual(self.ask(d, "get name"), "> Żółw")
        self.assertEqual(self.ask(d, "get units.imperial").lower(), "> on")
        self.assertEqual(self.ask(d, "get display.off"), "> 30 s")

    def test_backup_there_and_back(self):
        d = self.device(filled=True)
        t = self.open(d)
        t.choose("Save a backup")
        t.choose("With a password")
        t.wait("Backup password")
        t.keys(*"abc", "enter")
        t.wait("Again")
        t.keys(*"abc", "enter")
        t.wait("Saved solo-backup", 60)
        t.keys("enter")
        f, = self.tmp.glob("solo-backup*.json")
        self.assertIn("key", config.unseal(json.loads(f.read_text(encoding="utf-8"))["encrypted"], "abc"))
        self.ask(d, "set msg.1 inna")
        t.choose("Restore a backup")
        t.wait("a path")
        t.keys(f"\x1b[200~{f}\x1b[201~")   # dropped on the window
        t.wait("Backup password")
        t.keys(*"abc", "enter")
        t.wait("☐ The identity key")
        t.keys("enter")
        t.wait(r"Done: \d+ put back\.", 60)
        t.close()
        self.assertEqual(self.ask(d, "get msg.1"), "> Cześć, to ja")

    def test_a_route_and_its_picture(self):
        d = self.device()
        gpx = self.tmp / "moja trasa.gpx"
        write_gpx(gpx, ROUTE, name="Szlak")
        t = self.open(d)
        t.choose("Trails")
        t.wait("No trails on the device")
        t.keys("esc")
        t.choose("Routes")
        t.wait("No routes")
        t.keys("\x1b[200~" + str(gpx).replace(" ", "\\ ") + "\x1b[201~")   # its spaces as a terminal pastes them
        self.assertRegex(t.wait("41 points"), "[\u2801-\u28ff]{2}")
        self.assertRegex(t.text, r"240 m[^\n]*[▁-█]")
        t.keys("+", "left", "0", "enter")
        t.wait("Sent as route 1")
        t.keys("enter")
        t.choose("1  Szlak")
        t.wait("Routes › Szlak")
        t.close()
        with companion.Companion(d.port) as dev:
            self.assertEqual(route.dev_read(dev, 0), ROUTE)

    # Trimmed, a point taken out, one moved and all of it back; then what is left is what the device gets.
    def test_the_route_editor(self):
        d = self.device()
        gpx = self.tmp / "szlak.gpx"
        write_gpx(gpx, ROUTE, name="Szlak")
        t = self.open(d)
        t.choose("Routes")
        t.wait("No routes")
        t.keys(f"\x1b[200~{gpx}\x1b[201~")
        t.wait("Point 1 of 41")
        t.keys("right", "right", "[")
        t.wait("Point 1 of 39")
        t.keys("right", "del")
        t.wait("38 points")
        t.keys("m", "up", "up", "right")
        t.wait("move the point")
        t.keys("esc")   # the move put back
        t.wait("Del remove")
        t.keys("u")     # and the point
        t.wait("39 points")
        t.keys("m", "up", "enter", "end", "left", "]")
        t.wait("Point 38 of 38")
        t.keys("enter")
        t.wait("Sent as route 1")
        t.close()
        with companion.Companion(d.port) as dev:
            got = route.dev_read(dev, 0)
        want = ROUTE[2:-1]
        self.assertEqual(len(got), len(want))
        self.assertEqual([g[0] > w[0] for g, w in zip(got, want)], [False, True] + [False] * 36)   # the moved one, north of where it was
        self.assertEqual(got[2:], want[2:])

    def test_a_melody_written(self):
        d = self.device()
        t = self.open(d)
        t.choose("Melodies")
        t.choose("Melody 1")
        t.wait("0 of 32 notes")
        t.keys("c", "e", "1", "g", "p", "3", "up", "left", "del", "u", "t")
        t.wait("4 of 32 notes")
        t.keys("enter")
        t.wait("Melody 1 +4 notes")
        t.choose("Melody 1")
        t.wait("4 of 32 notes")
        t.keys("a", "esc")
        t.wait("Leave melody 1")
        t.keys("esc")
        t.wait("RTTTL")
        t.keys("esc", "down", "enter")
        t.wait("Melody 1 +4 notes")
        t.close()
        with companion.Companion(d.port) as dev:
            _, notes = config.get_melody(companion.Cli(dev), 1)
        self.assertEqual([(config.LETTERS[n["p"]], 4 << n["d"]) for n in notes][:3], [("c", 8), ("e", 8), ("g", 4)])

    def test_chats(self):
        d = self.device(filled=True)
        t = self.open(d)
        t.choose("Chats")
        t.wait("No conversations")
        t.keys("n")
        t.choose("◇ Rodzina")
        t.wait("Chats › Rodzina")
        t.keys(*"Będę o 18", "enter")
        t.wait("Będę o 18 +▐")
        t.keys(*("x" * 141), "enter")
        t.wait("Not sent: too long")
        t.keys("\x15", "esc")
        t.wait("Rodzina +[0-9]{2}:[0-9]{2}")
        t.close()
        rodzina = next(i for i in range(8) if self.ask(d, f"hist ch {i} 0") != "> 0|none")
        self.assertRegex(self.ask(d, f"hist ch {rodzina} 0"), r"\|Me: Będę o 18$")

    # The keys go to the device, and its screen comes back.
    def test_live_screen(self):
        d = self.device()
        t = self.open(d, size=(140, 44))
        t.choose("Live screen")
        t.wait("Q back")
        time.sleep(3)   # past the start-up picture
        t.keys("m")
        t.wait("█{40}")   # the menu's chosen row, a bar across

    # The simulated devices: started from the menus, driven, kept, started as new.
    def test_a_device_tried(self):
        home = Path(self.folder())
        t = self.open(self.device(), size=(140, 44), env={"SOLO_SIM_FOLDER": str(home)})
        t.choose("Try a device")
        t.wait("128 x 64")
        t.keys("down")
        t.wait("Heltec V3")
        t.keys("enter")   # its button drives it, or the arrows
        t.wait("Space click", 60)
        time.sleep(3)
        t.keys(" ", "enter")
        t.wait("B arrow keys")
        t.keys("b")
        t.wait("B its button")
        t.keys("q")
        t.choose("Console")
        t.wait("Any command")
        t.keys(*"set name Próba", "enter", *"get name", "enter")
        t.wait("> Próba")
        t.keys("esc")
        t.wait("■ Próba")
        self.assertTrue((home / "button/sim_data").is_dir())
        t.choose("Try a device")
        t.wait("running")
        t.choose('E-ink 2.13"')
        t.wait("⣿{30}", 60)   # paper
        t.keys("q")
        t.wait("Q quit")
        self.assertNotIn("Próba", t.text)
        t.choose("Try a device")
        t.keys("up", "up", "up", "up", "enter")
        t.wait("■ Próba", 60)   # as it was left
        t.keys("q")
        t.choose("Try a device")
        t.keys("n")
        t.wait("start as a new device")
        t.keys("down", "enter")
        t.wait("Space click", 60)
        self.assertNotIn("Próba", t.text)

    # The L2: its screen touched with the mouse.
    def test_a_touch_screen_tried(self):
        t = self.open(self.device(), size=(170, 56), env={"SOLO_SIM_FOLDER": self.folder(), "COLORTERM": "truecolor"})
        t.choose("Try a device")
        t.choose("Colour touch screen")
        t.wait("Mouse tap, drag", 60)
        time.sleep(3.5)   # its splash
        for up in "Mm":   # down and up on the clock, in the middle of it: its page
            os.write(t.fd, f"\x1b[<0;85;22{up}".encode())
            time.sleep(0.2)
        time.sleep(1)
        t.keys("q")
        t.choose("Console")
        t.wait("Any command")
        t.keys(*"ui", "enter")
        t.wait(r"> clock\|")

    def test_a_tried_device_that_goes_down(self):
        t = self.open(self.device(), size=(140, 44), env={"SOLO_SIM_FOLDER": self.folder()})
        t.choose("Try a device")
        t.keys("enter")
        t.wait("Q back", 60)
        t.keys("q")
        t.wait("■ ")
        out = subprocess.run(["pgrep", "-P", str(t.pid)], capture_output=True, text=True).stdout.split()
        self.assertEqual(len(out), 1)
        os.kill(int(out[0]), 11)
        t.wait("simulated device went down", 30)
        t.keys("enter")
        t.wait("Q quit")

    def test_the_device_pulled_out(self):
        d = self.device()
        t = self.open(d)
        t.choose("Console")
        t.wait("Any command")
        t.keys(*"ver", "enter")
        t.wait("Build:")
        d.close()
        t.keys(*"ver", "enter", "esc")
        t.wait("no device", 30)
        self.assertIsNone(t.status)


class Parts(unittest.TestCase):
    def test_places_as_maps_copy_them(self):
        for text, want in {"50.06143, 19.93658 Rynek": (50.06143, 19.93658, "Rynek"), "50,06143 19,93658": (50.06143, 19.93658, ""),
                           "50,06143; 19,93658 Dom": (50.06143, 19.93658, "Dom"), "50.5 N 19.5 W": (50.5, -19.5, ""),
                           "50°03'41.1\"N 19°56'11.7\"E Rynek Główny": (50.061417, 19.936583, "Rynek Główny"),
                           "19°56′11,7″E 50°03′41,1″S": (-50.061417, 19.936583, ""), "50.1 19.9 Ewa": (50.1, 19.9, "Ewa"),
                           "50.1, 19.9 Nowy Targ": (50.1, 19.9, "Nowy Targ"), "50,19": (50.0, 19.0, ""), "50.1 19.9 2 stawy": (50.1, 19.9, "2 stawy"),
                           "91, 0": None, "Rynek": None, "50°N 19°N": None}.items():
            got = config.coordinates(text)
            self.assertEqual(got and (round(got[0], 6), round(got[1], 6), got[2]), want, text)

    def test_points_set_by_hand_stay(self):
        pts = [(50 + i * 1e-3, 20.0, None) for i in range(20)]   # a straight line: any could go
        kept, _ = route.pick_points(pts, 4, route.rank_points(pts), {7, 11})
        self.assertEqual(kept, [0, 7, 11, 19])
        f = Path(tempfile.mkdtemp()) / "a.gpx"
        f.write_text(route.gpx(ROUTE, "Żółty & <las>"), encoding="utf-8")
        self.assertEqual(route.read_gpx(f), (ROUTE, "Żółty & <las>"))

    # A cable pulled in the middle of a backup: the device waited for, and on from the same step.
    def test_steps_go_on_after_the_device_went(self):
        done, tries = [], []

        class Dev:
            def reopen(self):
                tries.append(1)
                if len(tries) < 2:
                    raise OSError("not there yet")

            def ask(self, *a, **kw):
                return bytes([companion.RESP_DEVICE_INFO, 14]).ljust(90, b"\0")

        def second():
            if not tries:
                raise OSError("gone")
            done.append("second")
        config.run_steps([("first", lambda: done.append("first")), ("second", second), ("third", lambda: done.append("third"))], Dev())
        self.assertEqual((done, len(tries)), (["first", "second", "third"], 2))

    # An ESP32 before 2.6 cut a full frame's last three bytes over Bluetooth: the point there is asked for again.
    def test_a_route_from_cut_frames(self):
        raw = [struct.pack("<iih", round(a * 1e6), round(b * 1e6), e) for a, b, e in ROUTE]

        class Dev:
            def ask(self, payload, code):
                at = struct.unpack_from("<H", payload, 3)[0]
                some = raw[at:at + 17]
                return (bytes([code, route.READ, 0, payload[3], payload[4], len(some)]) + b"".join(some))[:173]
        self.assertEqual(route.dev_read(Dev(), 0), ROUTE)

    # The Bluetooth link on a made-up library: a frame a notification, and a drop said as a port's is.
    def test_bluetooth(self):
        clients = []

        class Client:
            def __init__(self, dev, disconnected_callback):
                self.gone, self.is_connected = disconnected_callback, False
                clients.append(self)

            async def connect(self):
                self.is_connected = True

            async def disconnect(self):
                self.is_connected = False

            async def start_notify(self, _, fn):
                self.fn = fn

            async def write_gatt_char(self, _, data, response):
                self.fn(None, bytearray([0x80, 1]))   # a push first
                self.fn(None, bytearray([companion.RESP_CLI_REPLY]) + b"> " + data[1:])

        class Scanner:
            @staticmethod
            async def discover(_, return_adv):
                solo = lambda a, n, r: (types.SimpleNamespace(address=a, name=n), types.SimpleNamespace(service_uuids=[ble.SERVICE], local_name=n, rssi=r))
                other = (types.SimpleNamespace(address="X", name="TV"), types.SimpleNamespace(service_uuids=[], local_name="TV", rssi=-10))
                return {"A": solo("A", "MeshCore-a", -80), "B": solo("B", "MeshCore-b", -60), "X": other}
        was = sys.modules.get("bleak")
        sys.modules["bleak"] = types.SimpleNamespace(BleakScanner=Scanner, BleakClient=Client)
        try:
            self.assertEqual([d[1] for d in ble.scan()], ["MeshCore-b", "MeshCore-a"])
            with self.assertRaisesRegex(SystemExit, "More than one"):
                ble._seen.clear() or ble.Ble("ble")
            dev = ble.Ble("ble:core-b")
            self.assertEqual(companion.Cli(dev).run("ver"), "> ver")
            clients[-1].is_connected = False
            clients[-1].gone(None)
            for _ in range(2):   # said each time, not once
                with self.assertRaises(companion.PORT_GONE):
                    companion.Cli(dev).run("ver")
            dev.reopen()
            self.assertEqual((companion.Cli(dev).run("ver"), dev.port), ("> ver", "ble:B"))
            dev.close()
        finally:
            sys.modules.pop("bleak") if was is None else sys.modules.update(bleak=was)

    def test_a_melody_as_a_wav(self):
        import io
        import wave
        with wave.open(io.BytesIO(sound.wav(120, [{"p": 6, "o": 4, "d": 0}, {"p": 0, "o": 4, "d": 1}]))) as w:
            self.assertAlmostEqual(w.getnframes() / w.getframerate(), 0.75, places=3)
            pcm = w.readframes(w.getframerate() // 4)
        self.assertAlmostEqual(sum(a < 128 <= b for a, b in zip(pcm, pcm[1:])) * 4, 440, delta=8)

    def test_messages_side_by_side(self):
        v = {"kind": "ch", "id": "0", "name": "Public"}
        out = [draw.ESC.sub("", s) for s in chats.lines(v, [{"ts": 0, "out": False, "ack": 0, "text": "Ania: " + "słowo " * 20},
                                                           {"ts": 0, "out": True, "ack": 2, "text": "Me: Tak"}], 40)]
        self.assertEqual(out[0].split(), ["▌", "Ania"])
        self.assertTrue(all(draw.width(s) <= 40 for s in out), out)
        self.assertRegex(out[-1], r"^ {10,}repeated ✓ ▐$")


class Drawn(unittest.TestCase):
    def test_track_map(self):
        square = [[(50.0, 20.0, 100), (50.01, 20.0, 200), (50.01, 20.0156, 300), (50.0, 20.0156, 100)]]
        lines = draw.track_map(square, 60, 20, [(50.005, 20.0078, "Środek")])
        self.assertEqual((len(lines), {len(x) for x in lines[:-1]}), (20, {60}))
        self.assertRegex(lines[-1], r"├─+┤ 200 m +↑ N")
        text = "\n".join(lines)
        self.assertRegex(text, "◆ Środek")
        self.assertEqual((text.count("●"), text.count("■")), (1, 1))
        rows = [i for i, x in enumerate(lines) if re.search("[\u2801-\u28ff]", x)]
        cols = [m.start() for x in lines for m in re.finditer("[\u2801-\u28ff]", x)]
        self.assertAlmostEqual((max(cols) - min(cols)) / (max(rows) - min(rows)), 2, delta=0.25)   # square on the ground, square here

    def test_facts(self):
        seg = [(50 + i * 0.001, 20.0, 100 + (i % 2) * 2 + i * 10, 1_790_000_000 + i * 60) for i in range(11)]
        self.assertRegex(draw.facts([seg]), r"^1\.11 km   ↑ 100 m  ↓ 0 m  \(100–200 m\)   0:10 h  ⌀ 6\.7 km/h   11 points$")
        self.assertEqual(draw.facts([]), "no points")

    def test_profile(self):
        lines = draw.profile([(0, 0), (1, 100), (2, None), (3, 0)], 60, 8, "m")
        self.assertEqual(len(lines), 8)
        self.assertRegex(lines[0], "^100 m")
        self.assertRegex(lines[6], "^ +0 m")
        self.assertLess(max(map(len, lines)), 61)
        self.assertEqual(draw.profile([(0, None), (1, 5)], 60, 8, "m"), [])

    def test_text_cut_by_its_width(self):
        self.assertEqual(draw.clip("żółw", 4), "żółw")
        self.assertEqual(draw.clip("żółwie", 4), "żół…")
        self.assertEqual(draw.width("\x1b[1m山道\x1b[0m"), 4)
        self.assertEqual(draw.clean("a\x1b[2Jb\n"), "a [2Jb ")

    # A screen in characters, whatever the room: never wider than it.
    # A black-and-white panel larger than the window: thin lines stay, as greys.
    def test_paper_made_smaller(self):
        rgb = bytearray(b"\xff" * 400 * 300 * 3)
        for y in range(300):
            rgb[3 * (y * 400 + 201):3 * (y * 400 + 202)] = b"\0\0\0"
        lines = draw.screen(400, 300, bytes(rgb), 80, 30)
        self.assertEqual(len(lines), 30)
        self.assertTrue(all(any(c in "▌▐▘▝▀" for c in draw.ESC.sub("", x)) for x in lines), lines[:3])

    def test_screen_fits(self):
        for w, h in ((128, 64), (250, 122), (122, 250), (320, 240), (800, 480)):
            rgb = bytes((x * 7 + y * 3) % 256 for y in range(h) for x in range(w) for _ in range(3))
            for cols, rows in ((60, 16), (100, 30), (260, 70)):
                lines = draw.screen(w, h, rgb, cols, rows)
                self.assertLessEqual(len(lines), rows)
                self.assertTrue(all(0 < draw.width(x) <= cols for x in lines), (w, h, cols, rows))


# The pictures of the panels the sim isn't: a known picture packed as each
# panel's buffer is (MyMeshScreenshot.h), unpacked by the tool.
class RealPictures(unittest.TestCase):
    """image.py: which terminals show pictures, and when one goes out."""

    PIC = (4, 2, bytes(range(24)))

    def test_what_the_terminal_said(self):
        self.assertEqual(image.told("\x1b_Gi=31;OK\x1b\\\x1b[6;18;9t\x1b[?62;4;22cq"), (True, True, (9, 18), "q"))   # and a key typed
        self.assertEqual(image.told("\x1b[?64;14c"), (False, False, None, ""))
        self.assertEqual(image.told("\x1b_Gi=31;ENOTSUP:no\x1b\\\x1b[?1c"), (False, False, None, ""))

    def test_which_ones(self):
        def how(answer="", **env):
            r, w = os.pipe()
            os.write(w, answer.encode())
            out = open(os.devnull, "w")
            try:
                with mock.patch.dict(os.environ, {"TERM": "xterm-256color", **env}, clear=True), mock.patch.object(sys, "__stdout__", out):
                    return image.find(r)[0].how
            finally:
                os.close(r), os.close(w), out.close()
        self.assertEqual(how("\x1b_Gi=31;OK\x1b\\\x1b[?62c"), "kitty")
        self.assertEqual(how("\x1b[?62;4c", TERM_PROGRAM="iTerm.app"), "iterm")
        self.assertEqual(how("\x1b[?62;4c", TERM_PROGRAM="vscode"), "iterm")
        self.assertIsNone(how("\x1b[?1;2c", TERM_PROGRAM="vscode"))   # its pictures switched off
        self.assertIsNone(how("\x1b[?62;4c"))
        self.assertIsNone(how(""))   # no answer
        self.assertIsNone(how("\x1b_Gi=31;OK\x1b\\\x1b[?62c", TMUX="/tmp/x"))
        self.assertIsNone(how("\x1b_Gi=31;OK\x1b\\\x1b[?62c", SOLO_PICTURES="off"))
        self.assertEqual(how(SOLO_PICTURES="kitty"), "kitty")

    def test_its_shape(self):
        p = image.Pictures("kitty", (8, 16))
        self.assertEqual(p.fit(320, 240, 118, 36), (96, 36))
        self.assertEqual(p.fit(128, 64, 60, 40), (60, 15))

    def test_when_it_goes_out(self):
        for how, start in (("kitty", "\x1b_Ga=T"), ("iterm", "\x1b]1337;File=")):
            t, out = term.Term(), []
            t.pictures = image.Pictures(how)
            t.write, t.size = out.append, lambda: (40, 10)
            frame = lambda lines, pic: (out.clear(), t.frame(lines, picture=pic and (5, 2, 8, 2, pic)), out[0])[2]
            self.assertIn("\x1b[3;6H" + start, frame(["a"], self.PIC))
            self.assertNotIn(start, frame(["b"], self.PIC))                 # a line beside it
            self.assertIn(start, frame(["b", "", "left"], self.PIC))        # one it stands on
            self.assertIn(start, frame(["b", "", "left"], (4, 2, bytes(24))))   # another picture
            off = frame(["b", "", "left"], None)
            self.assertNotIn(start, off)
            self.assertIn("\x1b[2J", off)
            self.assertEqual("a=d" in off, how == "kitty")
            self.assertNotIn("a=d", frame(["c"], None))

    def test_a_late_answer_is_no_key(self):
        t = term.Term()
        t.raw = "\x1b_Gi=31;OK\x1b\\\x1b[6;18;9t\x1b[?62;4cq"
        self.assertEqual(t._next(), "q")

    def test_sent_whole(self):
        s = image.Pictures("kitty").show((200, 100, os.urandom(60000)), 25, 6)
        parts = re.findall(r"\x1b_G([^;]*);([^\x1b]*)\x1b\\", s)
        self.assertGreater(len(parts), 3)
        self.assertTrue(all(len(d) <= 4096 for _, d in parts))
        self.assertEqual([h[-3:] for h, _ in parts], ["m=1"] * (len(parts) - 1) + ["m=0"])
        self.assertEqual(base64.b64decode("".join(d for _, d in parts))[:8], b"\x89PNG\r\n\x1a\n")


class InAWindow(ToolsTest):
    """window.py: the menus drawn by Tk instead of a terminal."""

    def drive(self, d, touch):
        write_gpx(self.tmp / "walk.gpx", ROUTE)
        # No screen on a server: one that nobody sees.
        x = ["xvfb-run", "-a"] if sys.platform == "linux" and not os.environ.get("DISPLAY") and shutil.which("xvfb-run") else []
        r = subprocess.run([*x, sys.executable, str(ROOT / "test/tools/window_driver.py"), d.port, touch, str(self.tmp / "walk.gpx")],
                           capture_output=True, text=True, timeout=120)
        if r.returncode == 77:
            self.skipTest(r.stdout.strip())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_clicked_through(self):
        self.drive(self.device(filled=True), "no")

    def test_a_touch_screen(self):
        self.drive(self.device(program=ROOT / ".pio/build/sim_device_l2/program"), "yes")

    def test_a_line_taken_apart(self):
        with mock.patch.multiple(draw, STYLED=True, DEPTH=1 << 24):
            line = draw.paint(" ▌ ", (1, 2, 3)) + "Żółw  idzie " + draw.paint("███▌", (4, 5, 6), bold=True) + "e\u0301"
        self.assertEqual(window.runs(line), [(1, 1, "▌", (1, 2, 3), None, False), (3, 11, "Żółw  idzie", draw.WHITE, None, False),
                                             (15, 3, "███", (4, 5, 6), None, True), (18, 1, "▌", (4, 5, 6), None, True),
                                             (19, 1, "e\u0301", draw.WHITE, None, False)])

    def test_keys_to_click(self):
        self.assertEqual(window.hint_spots([("↑↓", "choose"), ("Enter", "open"), ("+ -", "zoom"), ("A-G", "a note"), ("C", "connect")], 9),
                         [(1, 9, 1, 1, "up"), (2, 9, 1, 1, "down"), (13, 9, 10, 1, "enter"), (26, 9, 1, 1, "+"), (28, 9, 1, 1, "-"), (50, 9, 9, 1, "c")])


class Pictures(unittest.TestCase):
    def check(self, w, h, kind, rot, buf):
        self.look(screenshot.to_image((kind, rot, w, h, bytes(buf))).convert("L"), w, h, rot)

    def look(self, img, w, h, rot):
        self.assertEqual(img.size, (w, h))
        for y in range(h):
            for x in range(w):
                self.assertEqual(img.getpixel((x, y)) > 128, self.ink(x, y), (x, y, rot))

    @staticmethod
    def ink(x, y):
        return (x * 7 + y * 3) % 11 < 4 or (x < 5 and y < 9)

    def test_eink_every_way_round(self):
        # The 2.13", the 4.2" (wider than tall), the T1's LCD: GxEPD2's drawPixel.
        for W, H, STRIDE in ((122, 250, 16), (400, 300, 50), (160, 80, 20)):
            for rot in range(4):
                w, h = (H, W) if rot & 1 else (W, H)
                buf = bytearray(STRIDE * H)
                for y in range(h):
                    for x in range(w):
                        if self.ink(x, y):
                            px, py = [(x, y), (W - 1 - y, x), (W - 1 - x, H - 1 - y), (y, H - 1 - x)][rot]
                            buf[px // 8 + py * STRIDE] |= 0x80 >> (px & 7)
                self.check(w, h, screenshot.DISPLAY_TYPE_EINK, rot, buf)
                self.assertEqual(screenshot._expected_buffer_size(w, h, screenshot.DISPLAY_TYPE_EINK, rot), len(buf))

    def test_sharp_every_way_round(self):
        W, H = 400, 240
        for rot in range(4):
            w, h = (H, W) if rot & 1 else (W, H)
            buf = bytearray(W // 8 * H)
            for y in range(h):
                for x in range(w):
                    if self.ink(x, y):
                        px, py = [(x, y), (W - 1 - y, x), (W - 1 - x, H - 1 - y), (y, H - 1 - x)][rot]
                        buf[px // 8 + py * (W // 8)] |= 1 << (px & 7)
            shot = (screenshot.DISPLAY_TYPE_SHARP, rot, W, H, bytes(buf))
            self.assertEqual(screenshot.to_rgb(shot)[:2], (w, h))
            self.look(screenshot.to_image(shot).convert("L"), w, h, rot)

    def test_oled(self):
        for h in (64, 128):
            buf = bytearray(128 * h // 8)
            for y in range(h):
                for x in range(128):
                    buf[y // 8 * 128 + x] |= self.ink(x, y) << (y & 7)
            self.check(128, h, screenshot.DISPLAY_TYPE_OLED, 0, buf)

    def test_colour_run_lengths(self):
        px = [0x1234] * 200 + [1, 2, 3, 3, 4] + list(range(300))
        out, i = bytearray(), 0
        while i < len(px):   # shotRleRow
            r = 1
            while i + r < len(px) and r < 128 and px[i + r] == px[i]:
                r += 1
            if r >= 2:
                out += bytes([127 + r]) + struct.pack("<H", px[i])
                i += r
                continue
            k = i + 1
            while k < len(px) and k - i < 128 and not (k + 1 < len(px) and px[k + 1] == px[k]):
                k += 1
            out += bytes([k - i - 1]) + struct.pack(f"<{k - i}H", *px[i:k])
            i = k
        self.assertEqual(companion.un_rle(bytes(out)), struct.pack(f"<{len(px)}H", *px))


# hwtest.py itself, its tests that need no board: in a few parts, at the same time.
class HwTest(ToolsTest):
    PARTS = [
        "identity,unknown-command,batch,radio,clock,optsall,settings,buzzer,pages,quick-messages,melodies,waypoints,routes,"
        "key-backup,scopes,storage-room,contacts-prune,lang-pack,screenshot,live-view,keys,gps-fake,app-start,contacts,channels,"
        "device-stats,tuning,other-params,settings-persist,time-zone",
        "history-scroll,screens",
        "screen-tour,compass",
        "route-walk",
        "route-loop,guide-switch",
        "trackback",
        "route-resume,chats",   # the messages back from the flash after the restart
    ]

    def test_hwtest(self):
        def part(names):
            d = self.device()
            if "chats" in names:
                with companion.Companion(d.port) as dev:
                    companion.Cli(dev).put("set messages.keep 500")
                    companion.Cli(dev).put("histfill 0 0 5")
            return names, tool("hwtest", "--only", names, "--out", self.folder(), port=d.port, timeout=240)
        with ThreadPoolExecutor(len(self.PARTS)) as ex:
            for names, (code, out) in ex.map(part, self.PARTS):
                with self.subTest(names):
                    self.assertEqual(code, 0, out)
                    self.assertNotIn("SKIP", out)


class KidModeStaticInvariants(unittest.TestCase):
    """Sub-second structural invariants guarding Kid mode against future drift."""

    def test_single_kid_mode_writer(self):
        comp = ROOT / "examples/companion_radio"
        allowed = {
            "DataStore.cpp",
            "MyMesh.cpp",
            "ui-core/UiCore.h",
        }
        bad = []
        for path in sorted(comp.rglob("*")):
            if path.suffix not in (".h", ".cpp"):
                continue
            rel = path.relative_to(comp).as_posix()
            for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                code = line.split("//", 1)[0]
                if (re.search(r"(?:\+\+|--)\s*kid_mode\b|\bkid_mode\s*(?:[+\-*/%&|^]?=(?!=)|\+\+|--)", code)
                        and rel not in allowed):
                    bad.append(f"{rel}:{lineno}: {line.strip()}")
        self.assertEqual(bad, [], "kid_mode must only be written via UiCore::setKidMode():\n" + "\n".join(bad))

    def test_uicore_engine_inventory(self):
        src = (ROOT / "examples/companion_radio/ui-core/UiCore.h").read_text(encoding="utf-8")
        m_act = re.search(r"void onKidModeActivated\(\)\s*\{(.*?)\n  \}", src, re.S)
        self.assertIsNotNone(m_act, "onKidModeActivated() not found")
        teardown = m_act.group(1)
        m_eng = re.search(r"// [^\n]*Engines[^\n]*\n(.*?)\n#if BATT_LEARN", src, re.S)
        self.assertIsNotNone(m_eng, "UiCore Engines block not found")
        # Read-only observers or parent-opted local passive recorders that never leak blocked msgs/TX/WiFi.
        allow_passive = {"course", "sig_meter", "trail", "guide"}
        missing = []
        for line in m_eng.group(1).splitlines():
            code = line.split("//", 1)[0].strip()
            if not code or code.startswith("#"):
                continue
            m = re.match(r"^[A-Za-z_][A-Za-z0-9_:]*\s+([A-Za-z_][A-Za-z0-9_]*)\s*;", code)
            if not m:
                continue
            name = m.group(1)
            if name in allow_passive:
                continue
            if not re.search(rf"\b{re.escape(name)}\.", teardown):
                missing.append(name)
        self.assertEqual(missing, [], f"UiCore engine(s) missing from onKidModeActivated() or allow_passive: {missing}")

    def test_kid_secret_hash_is_31bit(self):
        src = (ROOT / "examples/companion_radio/ui-core/KidMode.h").read_text(encoding="utf-8")
        m = re.search(r"secretHash\([^)]*\)\s*\{(.*?)\n\}", src, re.S)
        self.assertIsNotNone(m)
        self.assertIn("0x7FFFFFFFu", m.group(1), "secretHash() must stay <= 0x7FFFFFFF for 32-bit atol() safety")

    def test_lvgl_pin_buffers_fully_zeroed(self):
        lvgl_dir = ROOT / "examples/companion_radio/ui-lvgl"
        bad = []
        for path in sorted(lvgl_dir.glob("*")):
            if path.suffix not in (".h", ".cpp"):
                continue
            for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                code = line.split("//", 1)[0]
                if re.search(r"_pin_(?:entry|new)\s*\[\s*0\s*\]\s*=", code):
                    bad.append(f"{path.name}:{lineno}: {line.strip()}")
        self.assertEqual(bad, [], "LVGL PIN buffers must be fully zeroed via clearPinBuffers()/memset():\n" + "\n".join(bad))

    def test_lvgl_widget_callbacks_snap_back_synchronously(self):
        targets = {
            "BotScreen.h": ("onBotSwitch", "onBotScope", "onBotSlot", "onBotGap"),
            "ChannelScreen.h": ("onChanDropdown",),
            "ClockScreen.h": ("onAlarmSwitch", "onAlarmRepeat", "onSnoozePick"),
            "CoverageUpload.h": ("onCovSwitch", "onCovAuto", "onCovRadius"),
            "SoundScreen.h": ("onSoundMode",),
            "SettingsPages.h": ("onKeyboardAlphabet",),
            "RadioScreen.h": ("onRadioDropdown", "onRadioSwitch"),
            "RepeaterScreen.h": ("onRptDropdown", "onRptSwitch", "onRptNetwork", "onRptScopeSwitch"),
        }
        lvgl_dir = ROOT / "examples/companion_radio/ui-lvgl"
        for fname, fns in targets.items():
            src = (lvgl_dir / fname).read_text(encoding="utf-8")
            for fn in fns:
                m = re.search(rf"static void {fn}\(lv_event_t\* e\)\s*\{{(.*?)\n\}}", src, re.S)
                self.assertIsNotNone(m, f"{fname}:{fn} not found")
                self.assertIn("kidBlock()", m.group(1), f"{fname}:{fn} must snap back synchronously via kidBlock()")

    def test_ui_privacy_accessor_inventory(self):
        """Every frontend call to raw favourite/notif/DM-history/route/telemetry accessors must be audited for Kid mode."""
        comp = ROOT / "examples/companion_radio"
        pat = re.compile(
            r"\b(?:contactctl::favourite|chanctl::favourite|contactctl::notif|chanctl::notif"
            r"|contactctl::hasPath|contactctl::telemetry|contactctl::favName|favslots::kind"
            r"|dmHistCount(?:ForContact)?|dmHistPosNewest|findFavourite(?:Channel)?Slot)\b"
            r"|\.out_path_len\b"
        )
        # Audited files where raw privacy accessors are either gated on !kidModeActive()/kidChannelAllowed()
        # or only reachable through kidBlock()-protected screens/popups.
        allowed_files = {
            "ui-new/HomeScreen.h",
            "ui-new/LocatorScreen.h",
            "ui-new/MessagesPick.h",
            "ui-new/MessagesScreen.h",
            "ui-new/NearbyScreen.h",
            "ui-new/UITask.h",
            "ui-lvgl/AdminScreen.h",
            "ui-lvgl/ChannelScreen.h",
            "ui-lvgl/ChatList.h",
            "ui-lvgl/ConversationScreen.h",
            "ui-lvgl/DeviceScreen.h",
            "ui-lvgl/NavMap.h",
            "ui-lvgl/NodesView.h",
            "ui-lvgl/ThreadView.h",
        }
        unexpected = []
        for sub in ("ui-new", "ui-lvgl"):
            for path in sorted((comp / sub).rglob("*")):
                if path.suffix not in (".h", ".cpp"):
                    continue
                rel = path.relative_to(comp).as_posix()
                for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                    code = line.split("//", 1)[0]
                    if pat.search(code) and rel not in allowed_files:
                        unexpected.append(f"{rel}:{lineno}: {line.strip()}")
        self.assertEqual(
            unexpected, [],
            "New frontend privacy-accessor site(s) must be audited for Kid mode before adding to allowlist:\n"
            + "\n".join(unexpected),
        )
        # UI route/path views must go through MyMesh::contactOutPathForUi() rather than raw out_path_len/hasPath().
        for rel in ("ui-core/PathEditor.h", "ui-lvgl/NodesView.h", "ui-new/NearbyScreen.h"):
            src = (comp / rel).read_text(encoding="utf-8")
            self.assertIn("contactOutPathForUi", src, f"{rel} must route contact path display through contactOutPathForUi()")
            self.assertNotIn("contactctl::hasPath(", src, f"{rel} must not bypass contactOutPathForUi() via contactctl::hasPath()")

    def test_lvgl_background_resource_inventory(self):
        """Every LVGL WiFi/DIR/timer producer must be accounted for, and kidEvict/newScreen must tear them down."""
        lvgl_dir = ROOT / "examples/companion_radio/ui-lvgl"
        pat = re.compile(r"\b(?:lvport::netBegin|f_opendir|opendir|lv_timer_create)\s*\(")
        # Audited owners: either transient synchronous scans (closed in same call), passive UI feedback
        # timers, or explicitly torn down by kidEvict()/newScreen().
        allowed_files = {
            "BackupScreen.h",
            "CardFile.h",
            "CoverageUpload.h",
            "GalleryScreen.h",
            "HistoryStore.h",
            "LvglPort.h",
            "NavMap.h",
            "OtaScreen.h",
            "QuickPanel.h",
            "RouteMap.h",
            "SdBench.h",
            "SettingsPages.h",
            "Splash.h",
            "StorageScreen.h",
            "TestCommands.h",
            "UITask.cpp",
            "Widgets.h",
            "WifiScreen.h",
            "map/LiveCache.h",
            "map/TileDownloader.h",
            "map/VectorPacks.h",
        }
        unexpected = []
        for path in sorted(lvgl_dir.rglob("*")):
            if path.suffix not in (".h", ".cpp"):
                continue
            rel = path.relative_to(lvgl_dir).as_posix()
            for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                code = line.split("//", 1)[0]
                if pat.search(code) and rel not in allowed_files:
                    unexpected.append(f"{rel}:{lineno}: {line.strip()}")
        self.assertEqual(
            unexpected, [],
            "New LVGL network/DIR/timer producer(s) must be audited for Kid mode eviction:\n"
            + "\n".join(unexpected),
        )
        # Verify required teardown calls remain wired into stopAllWifiUsers(), kidEvict(),
        # onKidModeActivated(), wifiSetAllowed(), and newScreen().
        settings_src = (lvgl_dir / "SettingsPages.h").read_text(encoding="utf-8")
        m_stop = re.search(r"void UITask::stopAllWifiUsers\(\)\s*\{(.*?)\n\}", settings_src, re.S)
        self.assertIsNotNone(m_stop, "stopAllWifiUsers() not found")
        for token in (
            "mapDownloadStop()",
            "mapview::s_dl.liveEnd()",
            "otaCancelPending()",
            "coverageCancelPending()",
            "wifiClockCancelPending()",
            "cancelWifiScanAndTest()",
        ):
            self.assertIn(token, m_stop.group(1), f"stopAllWifiUsers() missing teardown: {token}")
        m_evict = re.search(r"void UITask::kidEvict\(bool keep_settings\)\s*\{(.*?)\n\}", settings_src, re.S)
        self.assertIsNotNone(m_evict, "kidEvict() not found")
        evict_body = m_evict.group(1)
        for token in (
            "stopAllWifiUsers()",
            "s_bright_tmr",
            "navmap::s_avg.cancel()",
            "radioCloseFreq()",
            "kb::closePopup()",
            "clearSessionSecrets()",
        ):
            self.assertIn(token, evict_body, f"kidEvict() missing teardown: {token}")
        device_src = (lvgl_dir / "DeviceScreen.h").read_text(encoding="utf-8")
        m_lock = re.search(r"void UITask::lockScreen\(\)\s*\{(.*?)\n\}", device_src, re.S)
        self.assertIsNotNone(m_lock, "lockScreen() not found")
        for token in ("usbDismissPrompt()", "pickerClose()", "kb::closePopup()", "clearSessionSecrets()"):
            self.assertIn(token, m_lock.group(1), f"lockScreen() missing teardown: {token}")
        m_css = re.search(r"void UITask::clearSessionSecrets\(\)\s*\{(.*?)\n\}", device_src, re.S)
        self.assertIsNotNone(m_css, "clearSessionSecrets() not found")
        for token in (
            "clearPinBuffers()",
            "cancelWifiScanAndTest()",
            "mapview::s_dl.liveEnd()",
            "_wifi_pass",
            "adminview::s_pw",
            "chanview::s_secret",
            "lv_textarea_get_password_mode",
            "backupClearSecrets()",
        ):
            self.assertIn(token, m_css.group(1), f"clearSessionSecrets() missing {token}")
        self.assertIn("else if (_screen == SCR_THREAD && !_asleep) reopenThreadIfUnread();", device_src,
                      "unlockScreen() must not mark unread SCR_THREAD messages read while asleep")
        uitask_src = (lvgl_dir / "UITask.cpp").read_text(encoding="utf-8")
        m_new = re.search(r"lv_obj_t\* UITask::newScreen\([^)]*\)\s*\{(.*?)\n\}", uitask_src, re.S)
        self.assertIsNotNone(m_new, "newScreen() not found")
        self.assertIn("storeview::stopWalk()", m_new.group(1), "newScreen() missing storeview::stopWalk()")
        self.assertIn("galleryDetachView()", m_new.group(1), "newScreen() missing galleryDetachView()")
        self.assertIn("radioDetach()", m_new.group(1), "newScreen() missing radioDetach()")
        self.assertIn("adminDetach()", m_new.group(1), "newScreen() missing adminDetach()")
        self.assertIn("chanDetach()", m_new.group(1), "newScreen() missing chanDetach()")
        self.assertIn("backupDetach()", m_new.group(1), "newScreen() missing backupDetach()")
        self.assertIn("cancelWifiScanAndTest()", m_new.group(1), "newScreen() missing cancelWifiScanAndTest()")
        m_sleep = re.search(r"void UITask::sleep\(\)\s*\{(.*?)\n\}", uitask_src, re.S)
        self.assertIsNotNone(m_sleep, "sleep() not found")
        self.assertIn("clearSessionSecrets()", m_sleep.group(1), "sleep() missing clearSessionSecrets()")
        m_poll = re.search(r"void UITask::pollScreen\(\)\s*\{(.*?)\n\}", uitask_src, re.S)
        self.assertIsNotNone(m_poll, "pollScreen() not found")
        self.assertIn("if (_screen == SCR_MAP && !locked()) mapLoop()", m_poll.group(1),
                      "pollScreen() must not run mapLoop() while locked()")
        self.assertIn("if (_screen == SCR_WIFI && !locked()) pollWifiScan()", m_poll.group(1),
                      "pollScreen() must not run pollWifiScan() while locked()")
        m_act = re.search(r"void UITask::onKidModeActivated\(\)\s*\{(.*?)\n\}", settings_src, re.S)
        self.assertIsNotNone(m_act, "ui-lvgl onKidModeActivated() not found")
        self.assertIn("stopAllWifiUsers()", m_act.group(1), "ui-lvgl onKidModeActivated() missing stopAllWifiUsers()")
        wifi_src = (lvgl_dir / "WifiScreen.h").read_text(encoding="utf-8")
        m_wall = re.search(r"void UITask::wifiSetAllowed\([^)]*\)\s*\{(.*?)\n\}", wifi_src, re.S)
        self.assertIsNotNone(m_wall, "wifiSetAllowed() not found")
        self.assertIn("stopAllWifiUsers()", m_wall.group(1), "wifiSetAllowed() must tear down active WiFi users")
        m_wccp = re.search(r"void UITask::wifiClockCancelPending\(\)\s*\{(.*?)\n\}", wifi_src, re.S)
        self.assertIsNotNone(m_wccp, "wifiClockCancelPending() not found")
        self.assertIn("ntpTake()", m_wccp.group(1), "wifiClockCancelPending() must drain pending s_ntp_secs")
        dl_src = (lvgl_dir / "map/TileDownloader.h").read_text(encoding="utf-8")
        dl_netend = [f"TileDownloader.h:{i}: {ln.strip()}" for i, ln in enumerate(dl_src.splitlines(), 1)
                     if "lvport::netEnd()" in ln.split("//", 1)[0] and "else lvport::netEnd()" not in ln]
        self.assertEqual(dl_netend, [], "TileDownloader.h must route WiFi release via releaseNet():\n" + "\n".join(dl_netend))
        uicore_src = (ROOT / "examples/companion_radio/ui-core/UiCore.h").read_text(encoding="utf-8")
        self.assertGreaterEqual(uicore_src.count("coverageWorkerBusy()"), 2,
                                "UiCore.h must gate both coverage.tick() and coverage.onPacket() on coverageWorkerBusy()")
        cov_src = (lvgl_dir / "CoverageUpload.h").read_text(encoding="utf-8")
        self.assertIn("!coverageWorkerBusy()", cov_src, "CoverageUpload.h must gate pending() on !coverageWorkerBusy()")
        self.assertIn("s_home = _core->coverage.homeZone()", cov_src,
                      "CoverageUpload.h must snapshot HomeZone on Core 1 before spawning covup::task")
        self.assertIn("scrubForUpload(s_files[i], s_home, &s_cancel)", cov_src,
                      "covup::task must pass Core-1 HomeZone snapshot to scrubForUpload")
        map_src = (lvgl_dir / "MapScreen.h").read_text(encoding="utf-8")
        self.assertIn("wifiClockJoining()", map_src, "MapScreen.h live-tile busy predicate must yield to boot SNTP join")
        ota_src = (lvgl_dir / "OtaScreen.h").read_text(encoding="utf-8")
        self.assertIn("coverageWorkerBusy()", ota_src, "OtaScreen.h wifiInUse() must include coverageWorkerBusy()")
        self.assertNotIn('"tag_name", s_latest', ota_src, "ota::check() must parse tag_name into local buffer before writing s_latest")
        m_preempt = re.search(r"void UITask::wifiPreemptPassive\(\)\s*\{(.*?)\n\}", ota_src, re.S)
        self.assertIsNotNone(m_preempt, "OtaScreen.h:wifiPreemptPassive not found")
        self.assertIn("_map_live_paused = true", m_preempt.group(1),
                      "wifiPreemptPassive() must latch _map_live_paused so SCR_MAP live tiles resume when Tier-1 finishes")
        m_mdt = re.search(r"void UITask::mapDownloadTick\(\)\s*\{(.*?)\n\}", map_src, re.S)
        self.assertIsNotNone(m_mdt, "MapScreen.h:mapDownloadTick not found")
        self.assertIn("_map_live_paused && !_asleep && !locked() && !wifiAnyUser()", m_mdt.group(1),
                      "mapDownloadTick() must resume paused live tiles once SCR_MAP is awake, unlocked, and WiFi-idle")
        self.assertIn("_map_live_paused && !locked() && !wifiAnyUser()", uitask_src,
                      "wake() must guard _map_live_paused resume on !wifiAnyUser()")
        self.assertIn("_map_live_paused && !_asleep && !wifiAnyUser()", device_src,
                      "unlockScreen() must guard _map_live_paused resume on !wifiAnyUser()")
        m_mlb = re.search(r"void UITask::mapLiveBegin\(\)\s*\{(.*?)\n\}", map_src, re.S)
        self.assertIsNotNone(m_mlb, "MapScreen.h:mapLiveBegin not found")
        self.assertIn("if (_asleep || locked() || wifiInUse())", m_mlb.group(1),
                      "mapLiveBegin() must defer live tiles while Tier-1 wifiInUse() is active")
        # Canonical WiFi arbiter: every Tier-1 starter must check wifiInUse() and preempt passive users.
        for fname, fn in (
            ("MapAreas.h", "areaStartDownload"),
            ("MapScreen.h", "mapDownloadResume"),
            ("OtaScreen.h", "otaAction"),
            ("CoverageUpload.h", "coverageUpload"),
            ("WifiScreen.h", "wifiScan"),
            ("WifiScreen.h", "wifiSave"),
        ):
            fsrc = (lvgl_dir / fname).read_text(encoding="utf-8")
            m_fn = re.search(rf"{fn}\([^)]*\)\s*\{{(.*?)\n\}}", fsrc, re.S)
            self.assertIsNotNone(m_fn, f"{fname}:{fn} not found")
            self.assertIn("wifiInUse()", m_fn.group(1), f"{fname}:{fn} must check wifiInUse() for WiFi mutual exclusion")
            self.assertIn("wifiPreemptPassive()", m_fn.group(1), f"{fname}:{fn} must call wifiPreemptPassive()")
        rm_src = (lvgl_dir / "RouteMap.h").read_text(encoding="utf-8")
        self.assertIn("__atomic_load_n", rm_src, "RouteMap.h must use atomic loads for cross-core import state")
        for fname in ("OtaScreen.h", "CoverageUpload.h"):
            fsrc = (lvgl_dir / fname).read_text(encoding="utf-8")
            self.assertNotIn("volatile bool s_cancel", fsrc, f"{fname} must use atomic loadCancel/storeCancel for s_cancel")
            self.assertIn("loadCancel()", fsrc, f"{fname} missing atomic loadCancel()")
        for fname in ("CoverageUpload.h", "OtaScreen.h", "WifiScreen.h"):
            fsrc = (lvgl_dir / fname).read_text(encoding="utf-8")
            adhoc = [f"{fname}:{i}: {ln.strip()}" for i, ln in enumerate(fsrc.splitlines(), 1)
                     if "lvport::netEnd()" in ln.split("//", 1)[0] and "wifiInUse()" in ln.split("//", 1)[0]]
            self.assertEqual(adhoc, [], f"{fname} must release WiFi via wifiReleaseIfIdle():\n" + "\n".join(adhoc))
        port_src = (lvgl_dir / "LvglPort.h").read_text(encoding="utf-8")
        self.assertIn("#include <esp_wifi.h>", port_src, "LvglPort.h must include <esp_wifi.h> for esp_wifi_scan_stop()")
        m_ncs = re.search(r"static void netCancelScan\(\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_ncs, "LvglPort.h netCancelScan() not found")
        ncs_body = m_ncs.group(1)
        self.assertIn("memset(s_fb_pass, 0", ncs_body, "netCancelScan() must zero s_fb_pass")
        self.assertIn("esp_wifi_scan_stop()", ncs_body, "netCancelScan() must call esp_wifi_scan_stop()")
        self.assertIn("WiFi.scanDelete()", ncs_body, "netCancelScan() must call WiFi.scanDelete()")
        self.assertLess(ncs_body.index("esp_wifi_scan_stop()"), ncs_body.index("WiFi.scanDelete()"),
                        "netCancelScan() must stop the IDF scan before WiFi.scanDelete()")
        m_fw = re.search(r"static void forgetWifi\(int i\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_fw, "LvglPort.h forgetWifi() not found")
        self.assertIn("memset(&s_nets[n - 1], 0", m_fw.group(1), "forgetWifi() must zero vacated tail slot")
        self.assertIn("wifiClearKept()", m_fw.group(1), "forgetWifi() must clear s_nets_kept")
        m_lend = re.search(r"void liveEnd\(\)\s*\{(.*?)\n  \}", dl_src, re.S)
        self.assertIsNotNone(m_lend, "TileDownloader.h liveEnd() not found")
        self.assertIn("memset(_lv_pass, 0", m_lend.group(1), "liveEnd() must zero _lv_pass")
        m_nps = re.search(r"static void netPrepareSta\(\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_nps, "LvglPort.h:netPrepareSta not found")
        nps_body = m_nps.group(1)
        self.assertIn("netCancelScan()", nps_body, "netPrepareSta() must call netCancelScan()")
        self.assertIn("!fetchActive()", nps_body, "netPrepareSta() must guard WIFI_OFF on !fetchActive()")
        self.assertIn("WiFi.disconnect(false, false, 100)", nps_body, "netPrepareSta() else branch must wait for disconnect")
        self.assertIn("WiFi.STA._setStatus(WL_DISCONNECTED)", nps_body, "netPrepareSta() must clear stale Arduino STA status")
        m_ntick = re.search(r"static void netTick\(\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_ntick, "LvglPort.h:netTick not found")
        self.assertIn("fetchActive()", m_ntick.group(1), "netTick() must wait while fetchActive() is true")
        m_ftask = re.search(r"static void fetchTask\(void\*\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_ftask, "LvglPort.h:fetchTask not found")
        self.assertGreaterEqual(m_ftask.group(1).count("s_fclose || s_net_ending"), 4,
                                "fetchTask() must check s_fclose || s_net_ending before, during claim, after netHold, and after HTTP")
        for fn in ("netBegin", "netJoin", "scanStart"):
            m_fn = re.search(rf"static void {fn}\([^)]*\)\s*\{{(.*?)\n\}}", port_src, re.S)
            self.assertIsNotNone(m_fn, f"LvglPort.h:{fn} not found")
            self.assertIn("netPrepareSta()", m_fn.group(1), f"LvglPort.h:{fn} must call netPrepareSta()")
        m_nend = re.search(r"static void netEnd\(\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_nend, "LvglPort.h:netEnd not found")
        self.assertIn("netCancelScan()", m_nend.group(1), "LvglPort.h:netEnd must call netCancelScan()")
        self.assertIn("fetchActive()", m_nend.group(1), "LvglPort.h:netEnd must disconnect when fetchActive()")
        widgets_src = (lvgl_dir / "Widgets.h").read_text(encoding="utf-8")
        m_ftake = re.search(r"static void take\(lv_obj_t\* overlay\)\s*\{(.*?)\n  \}", widgets_src, re.S)
        self.assertIsNotNone(m_ftake, "Widgets.h freeze::take() not found")
        self.assertIn("if (s_retry) { lv_timer_delete(s_retry); s_retry = nullptr; }", m_ftake.group(1),
                      "freeze::take() must delete prior s_retry before creating a new timer")
        m_wtp = re.search(r"static void wifiTestPoll\(UITask\* ui\)\s*\{(.*?)\n\}", wifi_src, re.S)
        self.assertIsNotNone(m_wtp, "WifiScreen.h wifiTestPoll() not found")
        wtp_code = "\n".join(ln.split("//", 1)[0] for ln in m_wtp.group(1).splitlines())
        self.assertLess(wtp_code.rindex("netNotFound()"), wtp_code.index("wifiReleaseIfIdle()"),
                        "wifiTestPoll() must latch netNotFound() before wifiReleaseIfIdle()")
        self.assertIn("memset(s_wifi_test_pass, 0", wtp_code, "wifiTestPoll() must zero s_wifi_test_pass")
        store_src = (lvgl_dir / "StorageScreen.h").read_text(encoding="utf-8")
        m_upoll = re.search(r"void UITask::usbPoll\(\)\s*\{(.*?)\n\}", store_src, re.S)
        self.assertIsNotNone(m_upoll, "StorageScreen.h usbPoll() not found")
        upoll_code = "\n".join(ln.split("//", 1)[0] for ln in m_upoll.group(1).splitlines())
        self.assertLess(upoll_code.index("lvport::usbHost()"), upoll_code.index("locked() || kidModeActive()"),
                        "usbPoll() must track unplug before gating on locked() || kidModeActive()")
        admin_src = (lvgl_dir / "AdminScreen.h").read_text(encoding="utf-8")
        m_atp = re.search(r"void UITask::adminTextPopup\([^)]*\)\s*\{(.*?)\n\}", admin_src, re.S)
        self.assertIsNotNone(m_atp, "AdminScreen.h adminTextPopup() not found")
        self.assertIn('!strcmp(f->set_prefix, "password")) t.password = true', m_atp.group(1),
                      "adminTextPopup() must set t.password = true for Admin password field")
        # All companion_radio callers must use stopConnectionForce() (never raw BaseChatMesh::stopConnection(),
        # which breaks on lower-slot tombstones and leaves higher live connections active).
        raw_stop = []
        for path in sorted((ROOT / "examples/companion_radio").rglob("*")):
            if path.suffix not in (".h", ".cpp"):
                continue
            rel = path.relative_to(ROOT).as_posix()
            in_force = False
            for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                code = line.split("//", 1)[0]
                if rel == "examples/companion_radio/MyMesh.h" and "void stopConnectionForce(" in code:
                    in_force = True
                elif in_force and re.match(r"^\s{2}\}\s*$", code):
                    in_force = False
                if not in_force and re.search(r"\bstopConnection\s*\(", code):
                    raw_stop.append(f"{rel}:{lineno}: {line.strip()}")
        self.assertEqual(raw_stop, [], "Use stopConnectionForce() instead of raw stopConnection():\n" + "\n".join(raw_stop))

    def test_remote_cli_sensitive_commands_guarded(self):
        """Every BLE/WiFi/PIN/room-password CLI handler in MyMeshCli.h must gate remote LoRa callers."""
        src = (ROOT / "examples/companion_radio/MyMeshCli.h").read_text(encoding="utf-8")
        checks = (
            'if (strncmp(command, "set pin ", 8)',
            'if (strcmp(command, "get pin")',
            'if (strncmp(command, "set wifi.ssid ", 14)',
            'if (strncmp(command, "set wifi.pwd ", 13)',
            'if (strcmp(command, "get wifi.pwd")',
            'if (strcmp(command, "set wifi.clear")',
            'if (strncmp(command, "set wifi.enabled ", 17)',
            'if (strcmp(command, "get room.pw") == 0 || strncmp(command, "get room.pw.", 12)',
            'if (strncmp(command, "set room.pw ", 12)',
            'if (strcmp(command, "set ble.name") == 0',
        )
        for marker in checks:
            idx = src.find(marker)
            self.assertNotEqual(idx, -1, f"MyMeshCli.h missing expected handler {marker}")
            brace = src.find("{", idx)
            self.assertNotEqual(brace, -1, f"MyMeshCli.h handler {marker} missing opening brace")
            depth, end = 0, brace
            while end < len(src):
                ch = src[end]
                if ch == "{":
                    depth += 1
                elif ch == "}":
                    depth -= 1
                    if depth == 0:
                        end += 1
                        break
                end += 1
            block = src[brace:end]
            self.assertTrue(
                "cliIsRemote()" in block or "commandTrusted()" in block,
                f"MyMeshCli.h handler {marker} lacks cliIsRemote()/commandTrusted() guard",
            )

    def test_backup_restore_safe_parsing(self):
        """Backup restore must avoid unguarded float-to-int num() casts and raw .str() NUL truncation."""
        comp = ROOT / "examples/companion_radio"
        bad_casts = []
        for rel in ("MyMeshBackup.h", "ui-core/BackupFile.h"):
            src = (comp / rel).read_text(encoding="utf-8")
            for lineno, line in enumerate(src.splitlines(), 1):
                code = line.split("//", 1)[0]
                if re.search(r"\(\s*(?:u?int(?:8|16|32|64)_t|int|long|unsigned)\s*\)\s*[^;\n]*\.num\(", code):
                    bad_casts.append(f"{rel}:{lineno}: {line.strip()}")
        self.assertEqual(bad_casts, [], "Use u32()/i32()/exactInt() instead of casting .num():\n" + "\n".join(bad_casts))
        bk_src = (comp / "MyMeshBackup.h").read_text(encoding="utf-8")
        m_res = re.search(r"void MyMesh::backupRestore\([^)]*\)\s*\{(.*)\n#endif", bk_src, re.S)
        self.assertIsNotNone(m_res, "MyMesh::backupRestore() not found")
        raw_strs = [f"MyMeshBackup.h: {ln.strip()}" for ln in m_res.group(1).splitlines()
                    if re.search(r"\.str\(", ln.split("//", 1)[0])]
        self.assertEqual(raw_strs, [], "MyMesh::backupRestore() must use .strClean() instead of raw .str():\n" + "\n".join(raw_strs))
        # SettingsCli remote-CLI guard for XF_BLUETOOTH / XF_WIFI, fail-closed config.py key allowlist,
        # and no dead #ifdef BLE_PIN_CODE in test_firmware_kid_mode.cpp.
        scli_src = (comp / "ui-core/SettingsCli.h").read_text(encoding="utf-8")
        self.assertIn("if (id == XF_BLUETOOTH || id == XF_WIFI)", scli_src)
        # Ban board-feature #ifdefs that silently compile out regression tests in native suites.
        board_ifdef_pat = re.compile(
            r"^\s*#\s*(?:ifdef|if\s+defined)\s*\(?\s*(?:BLE_PIN_CODE|WIFI_INTERFACE|ENABLE_WIFI_INTERFACE|GXEPD_4C|UI_ONE_BUTTON|UI_FOUR_BUTTONS)\b"
        )
        dead_guards = []
        for tpath in (
            ROOT / "test/test_firmware_kid_mode/test_firmware_kid_mode.cpp",
            ROOT / "test/test_lvgl_kid_mode/test_lvgl_kid_mode.cpp",
        ):
            for lineno, line in enumerate(tpath.read_text(encoding="utf-8").splitlines(), 1):
                if board_ifdef_pat.search(line):
                    dead_guards.append(f"{tpath.name}:{lineno}: {line.strip()}")
        self.assertEqual(dead_guards, [], "Kid Mode test suites must not compile out assertions behind board-feature #ifdefs:\n" + "\n".join(dead_guards))
        # config.apply_steps must fail closed on settings when list_keys(cli) returns empty.
        sent = []
        class EmptyKeysCli:
            def run(self, cmd):
                return "Unknown command" if cmd.startswith("keys") else "Error"
            def get(self, cmd):
                raise companion.DeviceError("Unknown command", code="unknown")
            def put(self, cmd):
                sent.append(cmd)
        tally = {"ok": 0, "bad": 0}
        steps = config.apply_steps(
            None, EmptyKeysCli(),
            {"settings": {"pin": "654321", "name": "Pwned", "wifi.pwd": "x", "display.off": "30 s"}},
            {"settings"}, tally, types.SimpleNamespace(), "board",
        )
        for _, fn in steps:
            fn()
        self.assertEqual(sent, [], f"config.apply_steps failed open when keys() returned empty: {sent}")
        self.assertEqual(tally["bad"], 4)
        # scopes.channels: null must be refused (C++/Python fail-closed parity).
        class ScopesCli:
            def run(self, cmd):
                return "OK" if cmd.startswith("set ") else "> "
            def get(self, cmd):
                return ""
            def put(self, cmd):
                pass
        stally = {"ok": 0, "bad": 0}
        ssteps = config.apply_steps(
            None, ScopesCli(),
            {"scopes": {"list": ["hills"], "channels": None}},
            {"scopes"}, stally, types.SimpleNamespace(), "board",
        )
        for _, fn in ssteps:
            fn()
        self.assertEqual(stally["bad"], 1, f"config.apply_steps silently skipped scopes.channels=None: {stally}")
        # channels[].name with CR/LF and trails with invalid secs + empty points must be refused.
        ctally = {"ok": 0, "bad": 0}
        csteps = config.apply_steps(
            None, ScopesCli(),
            {
                "channels": [
                    {"idx": 1, "name": "Fam\nFake", "secret": "11" * 16},
                    {"idx": 2, "name": "Fam\rFake", "secret": "22" * 16},
                ],
                "trails": [{"secs": "bad", "points": []}],
            },
            {"channels", "trails"}, ctally, types.SimpleNamespace(), "board",
        )
        for _, fn in csteps:
            fn()
        self.assertEqual(ctally["bad"], 3, f"config.apply_steps missed CR/LF channel or bad-secs empty trail: {ctally}")
        self.assertEqual(ctally["ok"], 0)
        # Every ui-new renderAlertOverlay() call must schedule post-expiry redraw via scheduleAlertRefresh(),
        # and clearing a drawn e-ink banner must route through onAlertCleared() with noteInput() & turnOff() guards.
        uinew_src = (ROOT / "examples/companion_radio/ui-new/UITask.cpp").read_text(encoding="utf-8")
        uinew_h = (ROOT / "examples/companion_radio/ui-new/UITask.h").read_text(encoding="utf-8")
        alert_calls = [m.start() for m in re.finditer(r"renderAlertOverlay\(\);", uinew_src)]
        self.assertEqual(len(alert_calls), 3)
        for pos in alert_calls:
            window = uinew_src[pos:pos + 320]
            self.assertIn("scheduleAlertRefresh()", window,
                          f"ui-new/UITask.cpp renderAlertOverlay() missing scheduleAlertRefresh() nearby:\n{window}")
            self.assertIn("onAlertCleared()", window,
                          f"ui-new/UITask.cpp renderAlertOverlay() missing onAlertCleared() nearby:\n{window}")
        self.assertIn("!(_alert_drawn && home)", uinew_src)
        self.assertIn("!(_alert_drawn && curr)", uinew_src)
        m_oac = re.search(r"void onAlertCleared\(\)\s*\{(.*?)\n  \}", uinew_h, re.S)
        self.assertIsNotNone(m_oac, "ui-new/UITask.h onAlertCleared() not found")
        self.assertIn("_display->noteInput()", m_oac.group(1))
        # Every LVGL saved-WiFi mutation entrypoint must drop/resync live-tile credentials and pending scan fallbacks.
        wifi_src = (ROOT / "examples/companion_radio/ui-lvgl/WifiScreen.h").read_text(encoding="utf-8")
        sp_src = (ROOT / "examples/companion_radio/ui-lvgl/SettingsPages.h").read_text(encoding="utf-8")
        self.assertIn("cancelWifiScanAndTest();\n  lvport::forgetWifi(idx);\n  if (lvport::wifiSavedCount() == 0 || lvport::netUsingSsid(forgot)) stopAllWifiUsers();\n  syncLiveWifi();", wifi_src)
        self.assertIn("lvport::saveWifi(ssid_buf, pass_buf);\n  mapview::s_dl.liveEnd();", wifi_src)
        self.assertIn("cancelWifiScanAndTest();\n  lvport::forgetWifi(i);\n  if (lvport::wifiSavedCount() == 0 || lvport::netUsingSsid(forgot)) stopAllWifiUsers();\n  syncLiveWifi();", sp_src)
        self.assertIn("void UITask::addSavedWifi(const char* ssid, const char* pass) {\n  cancelWifiScanAndTest();\n  lvport::saveWifi(ssid, pass);\n  syncLiveWifi();", sp_src)
        self.assertIn("if (_asleep && locked() && _locked_by_sleep && !sleep_needs_lock)", sp_src,
                      "SettingsPages.h cliCommand() must symmetrically clear sleep-engaged lock when policy turns off while asleep")
        self.assertIn("else if (_asleep && !locked() && sleep_needs_lock)", sp_src,
                      "SettingsPages.h cliCommand() must arm lockScreen() when sleeping device begins requiring lock/PIN")
        m_stop_all = re.search(r"void UITask::stopAllWifiUsers\(\)\s*\{(.*?)\n\}", sp_src, re.S)
        self.assertIsNotNone(m_stop_all, "SettingsPages.h stopAllWifiUsers() not found")
        self.assertIn("lvport::netEnd();", m_stop_all.group(1), "stopAllWifiUsers() must call lvport::netEnd()")
        port_src = (ROOT / "examples/companion_radio/ui-lvgl/LvglPort.h").read_text(encoding="utf-8")
        self.assertIn("if (!s_nets_kept_valid) return;", port_src,
                      "LvglPort.h wifiPutBack() must guard on s_nets_kept_valid")
        for fn in ("saveWifi", "wifiPutBack", "forgetWifi"):
            m_fn = re.search(rf"static void {fn}\([^)]*\)\s*\{{(.*?)\n\}}", port_src, re.S)
            self.assertIsNotNone(m_fn, f"LvglPort.h:{fn} not found")
            self.assertIn("netOnSavedChanged();", m_fn.group(1),
                          f"LvglPort.h:{fn} must call netOnSavedChanged()")
        m_nosc = re.search(r"static void netOnSavedChanged\(\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_nosc, "LvglPort.h:netOnSavedChanged not found")
        self.assertIn("snprintf(s_fb_ssid, sizeof(s_fb_ssid), \"%s\", s_nets[0].ssid);", m_nosc.group(1))
        self.assertIn("if (isSection(_selected)) return false;",
                      (ROOT / "examples/companion_radio/ui-new/SettingsScreen.h").read_text(encoding="utf-8"))
        m_ns = re.search(r"static int netState\(\)\s*\{(.*?)\n\}", port_src, re.S)
        self.assertIsNotNone(m_ns, "LvglPort.h:netState not found")
        self.assertIn("if (s_net_failed) return NET_FAILED;", m_ns.group(1))
        self.assertIn("s_fb_ssid[0] && wifiFind(s_fb_ssid) >= 0", m_ns.group(1))
        self.assertIn("static int  netState() { return s_net_on ? NET_UP : NET_OFF; }", port_src,
                      "LvglPort.h SIM_PLATFORM netState() must reflect s_net_on")
        self.assertIn("static void netSsid(char* out, size_t n) { snprintf(out, n, \"%s\", s_net_on ? s_net_ssid : \"\"); }", port_src,
                      "LvglPort.h SIM_PLATFORM netSsid() must report s_net_ssid rather than wifiSaved(0)")
        map_src_full = (ROOT / "examples/companion_radio/ui-lvgl/MapScreen.h").read_text(encoding="utf-8")
        m_mlb = re.search(r"void UITask::mapLiveBegin\(\)\s*\{(.*?)\n\}", map_src_full, re.S)
        self.assertIsNotNone(m_mlb, "MapScreen.h:mapLiveBegin not found")
        self.assertIn("_asleep || locked()", m_mlb.group(1), "mapLiveBegin() must not arm live tiles while asleep or locked")
        m_slw = re.search(r"void UITask::syncLiveWifi\(\)\s*\{(.*?)\n\}", map_src_full, re.S)
        self.assertIsNotNone(m_slw, "MapScreen.h:syncLiveWifi not found")
        self.assertIn("stopAllWifiUsers();", m_slw.group(1))
        mpick_src = (ROOT / "examples/companion_radio/ui-new/MessagesPick.h").read_text(encoding="utf-8")
        m_rms = re.search(r"inline int MessagesScreen::renderModeSelect\([^)]*\)\s*\{(.*?)\n\}", mpick_src, re.S)
        self.assertIsNotNone(m_rms, "MessagesPick.h:renderModeSelect not found")
        self.assertIn("drawTextEllipsized(", m_rms.group(1),
                      "MessagesPick.h:renderModeSelect must ellipsize labels so right-aligned 'off' never overlaps")
        self.assertIn("translateUTF8ToBlocks(off_buf", m_rms.group(1))
        self.assertIn("display.print(off_buf);", m_rms.group(1))
        self.assertNotIn("drawTextRightAlign(", m_rms.group(1))
        self.assertNotIn("display.print(opts[i])", m_rms.group(1))
        m_rcp = re.search(r"inline int MessagesScreen::renderChannelPick\([^)]*\)\s*\{(.*?)\n\}", mpick_src, re.S)
        self.assertIsNotNone(m_rcp, "MessagesPick.h:renderChannelPick not found")
        self.assertIn("translateUTF8ToBlocks(off_buf", m_rcp.group(1))
        self.assertIn("display.print(off_buf);", m_rcp.group(1))
        self.assertNotIn("drawTextRightAlign(", m_rcp.group(1))
        # Simpson brightness keys must be a silent no-op during _unlock_kb,
        # and 1-button / 4-button valueRow() edit entry must call kidBlock() + clear _ob_edit on activation.
        ui_new_cpp = (ROOT / "examples/companion_radio/ui-new/UITask.cpp").read_text(encoding="utf-8")
        m_sb = re.search(r"case SIMPSON_KEY_BRIGHTNESS_UP:\s*case SIMPSON_KEY_BRIGHTNESS_DOWN:(.*?)case SIMPSON_KEY_SYMBOLS:", ui_new_cpp, re.S)
        self.assertIsNotNone(m_sb, "SIMPSON_KEY_BRIGHTNESS handler not found")
        self.assertIn("if (_unlock_kb) break;", m_sb.group(1),
                      "Simpson brightness keys must ignore input during _unlock_kb before kidModeActive()")
        self.assertLess(m_sb.group(1).index("_unlock_kb"), m_sb.group(1).index("kidModeActive()"))
        m_act_new = re.search(r"void UITask::onKidModeActivated\(\)\s*\{(.*?)\n\}", ui_new_cpp, re.S)
        self.assertIsNotNone(m_act_new, "ui-new onKidModeActivated() not found")
        self.assertIn("_ob_edit = false;", m_act_new.group(1), "ui-new onKidModeActivated() must clear _ob_edit")
        self.assertIn("if (!kidBlock()) { _ob_edit = true; _next_refresh = 0; }", ui_new_cpp,
                      "OneButton::LONG on valueRow() must gate _ob_edit on kidBlock()")
        self.assertIn("checkDisplayOn(0);\n        if (kidBlock()) return;\n        _ob_edit = true;", ui_new_cpp,
                      "UI_FOUR_BUTTONS OK on valueRow() must gate _ob_edit on kidBlock()")
        # Every BLE PIN display site across both frontends must redact/hide when Kid mode is active.
        self.assertIn("!_task->kidModeActive() && the_mesh.getBLEPin()",
                      (ROOT / "examples/companion_radio/ui-new/HomeScreen.h").read_text(encoding="utf-8"))
        self.assertIn('if (_task->kidModeActive()) textfit::copy(buf, sizeof(buf), "******");',
                      (ROOT / "examples/companion_radio/ui-new/SettingsScreen.h").read_text(encoding="utf-8"))
        self.assertIn("!s_ui->kidModeActive() && the_mesh.getBLEPin()",
                      (ROOT / "examples/companion_radio/ui-lvgl/QuickScreen.h").read_text(encoding="utf-8"))
        # Gallery Screenshots tab must be redacted in Kid mode, cache wiped on activation, and rebuilt on CLI Kid-off;
        # CLI Kid-off must also refresh open Places popup (ui-lvgl) and open Messages/Nearby lists (ui-new).
        gal_src = (ROOT / "examples/companion_radio/ui-lvgl/GalleryScreen.h").read_text(encoding="utf-8")
        self.assertIn('if (kidModeActive()) {\n    clearCache();\n    noteLabel(list, TR("Disabled"), THEME_FONT_BODY);\n    return;\n  }', gal_src)
        self.assertIn("if (kidModeActive() || !s_thumbs", gal_src)
        self.assertIn("if (kidModeActive() || i < 0 || i >= s_n) return;", gal_src)
        self.assertIn("galleryClearCache();", sp_src)
        self.assertIn("if (_screen == SCR_GALLERY) { showGallery(); return true; }", sp_src)
        self.assertIn("if (_screen == SCR_ROUTE) {", sp_src)
        self.assertIn("if (_core->route.open(key)) buildRoute();", sp_src)
        self.assertIn("else if (navmap::s_targets_list) {", sp_src)
        self.assertIn("refreshAfterKidOff()", ui_new_cpp)
        nb_src = (ROOT / "examples/companion_radio/ui-new/NearbyScreen.h").read_text(encoding="utf-8")
        m_nb = re.search(r"void refreshAfterKidOff\(\)\s*\{(.*?)\n  \}", nb_src, re.S)
        self.assertIsNotNone(m_nb, "NearbyScreen.h:refreshAfterKidOff not found")
        self.assertIn("positioned(0, 1)", m_nb.group(1),
                      "NearbyScreen::refreshAfterKidOff() must re-anchor _map selection via positioned(0, 1)")
        self.assertIn("_route.open(_task, _route_key)", m_nb.group(1),
                      "NearbyScreen::refreshAfterKidOff() must reload active _route")
        # Polish translation catalog must remain at 100% coverage (zero active untranslated entries).
        pl_po = (ROOT / "examples/companion_radio/i18n/po/pl.po").read_text(encoding="utf-8")
        untranslated = [
            b for b in pl_po.split("\n\n")
            if 'msgstr ""' in b and 'msgid ""' not in b and not b.lstrip().startswith("#~")
        ]
        self.assertEqual(untranslated, [], f"Untranslated entries found in pl.po: {len(untranslated)}")

    def test_config_apply_steps_hostile_value_matrix(self):
        """Hostile JSON scalars/containers (309+ digit ints, lone UTF-16 surrogates, Unicode digits) must never crash or slip past config.apply_steps/unseal."""
        class SafeHostileCli:
            def __init__(self):
                self.sent = []
            def run(self, cmd):
                companion.cli_frame(cmd)
                if cmd.startswith("keys"):
                    return "display.off units.imperial"
                if cmd.startswith("opts "):
                    return "> on|off"
                if not cmd.startswith("get "):
                    self.sent.append(cmd)
                return "Error"
            def get(self, cmd):
                if cmd == "wpts":
                    return "0/32"
                return ""
            def put(self, cmd):
                companion.cli_frame(cmd)
                self.sent.append(cmd)
        class SafeHostileDev:
            def __init__(self):
                self.asked = 0
            def ask(self, frame, expect):
                self.asked += 1
                raise companion.DeviceError("refused", code=1)

        hostile = [
            10 ** 308, 10 ** 309, -(10 ** 309), 10 ** 400, 10 ** 4000,
            10 ** 4300 - 1, 10 ** 4300,
            float("inf"), float("-inf"), float("nan"),
            None, True, False, "", "a\nb", "a\rb", "a\x00b", "\ud800", "\udfff", [], {},
        ]
        all_parts = {
            "key", "identity", "radio", "channels", "contacts", "scopes", "settings",
            "home", "messages", "melodies", "waypoints", "routes", "trails", "wifi",
            "battery", "rooms",
        }
        for val in hostile:
            doc = {
                "key": val,
                "identity": {"name": val, "pin": val, "tz": val, "ble": val, "lat": val, "lon": val, "adc": val},
                "radio": {"freq": val, "bw": val, "sf": val, "cr": val, "tx": val, "agc_reset": val, "txdelay": val, "direct_txdelay": val},
                "channels": [{"idx": val, "name": val, "secret": val}],
                "contacts": [val],
                "scopes": {"list": [val], "default": val, "channels": {"0": val}},
                "settings": {"units.imperial": val, "display.off": val},
                "home": {"pages": [val]},
                "messages": [val],
                "melodies": {"1": {"bpm": val, "notes": val}},
                "waypoints": [{"lat": val, "lon": val, "name": val}],
                "routes": [{"name": val, "flags": val, "points": [[val, val, val], [val, val, val]]}],
                "trails": [{"secs": val, "points": [[val, val, val, val, val]]}, {"secs": val, "points": []}],
                "wifi": [{"ssid": val, "pass": val}],
                "battery": {"curve": val},
                "rooms": [{"key": val, "pass": val}],
            }
            tally = {"ok": 0, "bad": 0}
            steps = config.apply_steps(
                SafeHostileDev(), SafeHostileCli(), doc, all_parts, tally, types.SimpleNamespace(), "board"
            )
            for lbl, fn in steps:
                lbl.encode("utf-8")
                fn()
            val_lbl = type(val).__name__ if isinstance(val, int) and abs(val) >= 10 ** 308 else repr(val)
            if val != "":
                self.assertEqual(tally["ok"], 0, f"Hostile value {val_lbl} unexpectedly succeeded: {tally}")
            self.assertGreater(tally["bad"], 0, f"Hostile value {val_lbl} produced zero refusals: {tally}")
            # Wrong-type top-level containers too.
            top_doc = {p: val for p in all_parts}
            tally2 = {"ok": 0, "bad": 0}
            steps2 = config.apply_steps(
                SafeHostileDev(), SafeHostileCli(), top_doc, all_parts, tally2, types.SimpleNamespace(), "board"
            )
            for _, fn in steps2:
                fn()
            self.assertEqual(tally2["ok"], 0, f"Hostile container {val_lbl} unexpectedly succeeded: {tally2}")
            # unseal() on hostile envelopes must return None (never raise OverflowError/TypeError).
            self.assertIsNone(config.unseal(
                {"format": "meshcore-solo-config", "sealed": True, "kdf": val, "cipher": val, "data": val}, "pw"
            ))
            self.assertIsNone(config.unseal(
                {"format": "meshcore-solo-config", "sealed": True,
                 "kdf": {"iterations": val, "salt": val}, "cipher": {"iv": val}, "data": val}, "pw"
            ))

        # Targeted parity checks: lone surrogates, Unicode non-ASCII digits in scopes.channels,
        # and out-of-int32 routes[].flags / melodies.bpm / radio ints must be refused locally without touching dev/cli.
        cli_p = SafeHostileCli()
        dev_p = SafeHostileDev()
        ptally = {"ok": 0, "bad": 0}
        pdoc = {
            "channels": [
                {"idx": 1, "name": "\ud800", "secret": "11" * 16},
                {"idx": 2, "name": "WsHex", "secret": "11 " * 16},
            ],
            "contacts": ["aa " * 35],
            "key": "ab\n" * 64,
            "scopes": {"list": ["bad\ud800"], "channels": {"\u00b2": "hills", "\u0661": "hills", "0": "a\ud800b"}},
            "routes": [{"name": "R", "flags": 10 ** 4000, "points": [[50000000, 20000000, 100], [50000100, 20000100, 100]]}],
            "melodies": {"1": {"bpm": 10 ** 4000, "notes": "22"}},
            "radio": {"tx": 10 ** 4000, "agc_reset": 10 ** 4000, "freq": 868.5, "bw": 125, "sf": 10 ** 4000, "cr": 5},
            "waypoints": [{"lat": 50.0, "lon": 20.0, "name": "wp\ud800"}],
        }
        for _, fn in config.apply_steps(dev_p, cli_p, pdoc, set(pdoc.keys()), ptally, types.SimpleNamespace(), "board"):
            fn()
        self.assertEqual(dev_p.asked, 0, "Hostile parity payload reached dev.ask()")
        self.assertEqual(cli_p.sent, [], f"Hostile parity payload reached cli.put(): {cli_p.sent}")
        self.assertEqual(ptally["ok"], 0)
        self.assertGreaterEqual(ptally["bad"], 12, f"Expected all hostile parity entries refused: {ptally}")
        # Unicode digit in legacy marker (#text:\u0661) must NOT be silently skipped as legacy marker.
        mcli = SafeHostileCli()
        mtally = {"ok": 0, "bad": 0}
        for _, fn in config.apply_steps(dev_p, mcli, {"settings": {"display.off": "#text:\u0661"}}, {"settings"}, mtally, types.SimpleNamespace(), "board"):
            fn()
        self.assertEqual(mcli.sent, ["set display.off #text:\u0661"])
        # cmd_import --dry-run must safely print lone UTF-16 surrogates in backup metadata without UnicodeEncodeError.
        import io
        buf = io.BytesIO()
        strict_out = io.TextIOWrapper(buf, encoding="utf-8", errors="strict")
        old_stdout = sys.stdout
        try:
            sys.stdout = strict_out
            config.cmd_import(
                types.SimpleNamespace(file="bad\ud800.json", only=None, identity=False, key=False, dry_run=True, yes=False, port=None),
                d={"format": "meshcore-solo-config", "version": 2,
                   "identity": {"name": "N\ud800"}, "device": {"board": "B\udfff"},
                   "saved": 10 ** 4300, "settings": {"display.off": "30 s"}},
            )
            strict_out.flush()
        finally:
            sys.stdout = old_stdout
        self.assertIn("Putting back: settings", buf.getvalue().decode("utf-8"))
        with self.assertRaises(companion.DeviceError):
            companion.cli_frame("set name bad\ud800")

    def test_lvgl_screen_enum_kid_audit_inventory(self):
        """Every SCR_* enumerator in ui-lvgl/UITask.h must be classified for Kid-mode reachability & CLI-exit refresh."""
        hdr = (ROOT / "examples/companion_radio/ui-lvgl/UITask.h").read_text(encoding="utf-8")
        m_enum = re.search(r"enum\s+Screen\s*:\s*uint8_t\s*\{([^}]+)\}", hdr)
        self.assertIsNotNone(m_enum, "enum Screen not found in ui-lvgl/UITask.h")
        screens = {tok.strip() for tok in m_enum.group(1).split(",") if tok.strip()}
        self.assertGreaterEqual(len(screens), 30)

        kid_off_rebuilt = {
            "SCR_HOME", "SCR_CHATS", "SCR_SETTINGS", "SCR_NEARBY", "SCR_NODE",
            "SCR_MAP", "SCR_SETTINGS_NAV", "SCR_BOT", "SCR_ROUTE", "SCR_GALLERY", "SCR_SOS",
        }
        kid_blocked_unreachable = {
            "SCR_CONTACTS", "SCR_CHANNEL_EDIT", "SCR_ADMIN", "SCR_ADMIN_PICK", "SCR_ROUTE_PICK",
        }
        kid_non_redacted_stateless = {
            "SCR_THREAD", "SCR_WIFI", "SCR_CLOCK", "SCR_RADIO", "SCR_DIAG", "SCR_COMPASS",
            "SCR_SCOPES", "SCR_REPEATER", "SCR_MELODY", "SCR_QUICK", "SCR_OTA", "SCR_STORAGE",
            "SCR_GPS", "SCR_BATT", "SCR_BACKUP",
        }
        self.assertEqual(kid_off_rebuilt & kid_blocked_unreachable, set())
        self.assertEqual(kid_off_rebuilt & kid_non_redacted_stateless, set())
        self.assertEqual(kid_blocked_unreachable & kid_non_redacted_stateless, set())
        self.assertEqual(
            screens,
            kid_off_rebuilt | kid_blocked_unreachable | kid_non_redacted_stateless,
            "Unclassified SCR_* screen added to ui-lvgl/UITask.h; audit its Kid-mode privacy & CLI-exit refresh",
        )
        sp_src = (ROOT / "examples/companion_radio/ui-lvgl/SettingsPages.h").read_text(encoding="utf-8")
        m_kid_off = re.search(r"if \(kid_before && !kidModeActive\(\)\)\s*\{(.*?)\n  \}", sp_src, re.S)
        self.assertIsNotNone(m_kid_off, "SettingsPages.h kid_before && !kidModeActive() block not found")
        for scr in sorted(kid_off_rebuilt):
            self.assertIn(f"_screen == {scr}", m_kid_off.group(1),
                          f"{scr} missing from SettingsPages.h CLI Kid-off refresh block")


if __name__ == "__main__":
    unittest.main()
