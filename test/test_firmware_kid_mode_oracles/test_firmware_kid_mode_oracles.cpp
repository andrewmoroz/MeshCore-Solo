#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "../firmware/FakeNode.h"
#include "../firmware/Walks.h"

#include "MyMesh.h"
#include "UITask.h"
#if FEAT_KID_MODE
#include "SimDisplayDriver.h"
#include "../../examples/companion_radio/ui-core/UiCore.h"
#endif

// Randomized privacy, immutability, transition-edge interleaving, bidirectional
// exit, and differential no-op silence oracles for ui-new Kid Mode
// (env:native_firmware and env:native_firmware_sanitize under ASan/UBSan).

using namespace fw;

extern MyMesh the_mesh;
extern UITask ui_task;

namespace {

void with(const char* what, const std::function<void()>& use) {
  std::filesystem::remove_all(DATA);
  sim_hold_clock(HELD_FROM);
  device(what, [&] {
    pass(9000);   // past splash and 8 s CLI rescue window
    use();
  });
}

}  // namespace

#if FEAT_KID_MODE

namespace {

std::string screen() { return split(hook("ui"), '|')[0]; }
bool isLocked() {
  const auto parts = split(hook("ui"), '|');
  return parts.size() > 2 && parts[2] == "1";
}

bool shows(const std::string& text) {
  for (const SimText& t : sim_texts_shown())
    if (t.s.find(text) != std::string::npos) return true;
  return false;
}

std::string validGet(const char* key) {
  const std::string v = get(key);
  EXPECT_FALSE(v.empty()) << "empty get(" << key << ")";
  EXPECT_NE(v.empty() ? '(' : v[0], '(') << "error reply for get(" << key << "): " << v;
  return v;
}

bool allowedUiNewScreen(const std::string& s) {
  return s == "settings" || s == "messages" || s == "tools" || s == "trail" ||
         s == "compass" || s == "clock" || s == "status" ||
         s == "home/clock" || s == "home/status" || s == "home/settings" ||
         s == "home/map" || s == "home/tools" || s == "home/quick" || s == "home/lock";
}

void setChannelSlot(uint8_t slot, const char* name, uint8_t secret_byte) {
  Frame f{ 32, slot };
  f.insert(f.end(), name, name + strlen(name));
  f.resize(2 + 32, 0);
  uint8_t sec[16] = {};
  if (secret_byte) memset(sec, secret_byte, sizeof(sec));
  f.insert(f.end(), sec, sec + sizeof(sec));
  ASSERT_EQ(ask(f), Frame{ RESP_OK });
}

void unlockParentCleanly() {
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("screen on"), "OK");
  pass(150);
  for (int i = 0; i < 3 && isLocked(); i++) { ui_task.toggleLock(); pass(150); }
  ASSERT_FALSE(isLocked());
}

void assertNoCanaries(const std::vector<std::string>& canaries, const std::string& ctx) {
  for (const SimText& t : sim_texts_shown()) {
    for (const std::string& c : canaries) {
      ASSERT_EQ(t.s.find(c), std::string::npos)
          << "Canary '" << c << "' leaked in '" << t.s << "' at " << ctx;
    }
  }
}

void assertNoUnauthorizedTx(uint8_t allowed_ch_hash, const std::string& ctx) {
  for (const Frame& raw : sent()) {
    ASSERT_LE(raw.size(), 255u) << "Oversized raw TX frame at " << ctx;
    mesh::Packet pkt;
    ASSERT_TRUE(pkt.readFrom(raw.data(), (uint8_t)raw.size()))
        << "Malformed raw TX frame at " << ctx;
    const uint8_t ptype = pkt.getPayloadType();
    if (ptype == PAYLOAD_TYPE_ACK) continue;   // link-layer ACK for offline_queue parent DM
    ASSERT_EQ(ptype, PAYLOAD_TYPE_GRP_TXT)
        << "Unauthorized non-channel TX type=" << (int)ptype << " at " << ctx;
    ASSERT_GT(pkt.payload_len, 0u) << "Empty GRP_TXT at " << ctx;
    ASSERT_EQ(pkt.payload[0], allowed_ch_hash)
        << "Unauthorized channel hash TX at " << ctx;
  }
}

}  // namespace

// #1: Canary-token privacy & no-mutation randomized walk across all ui-new screens.
TEST(KidModeFwOracles, CanaryPrivacyAndNoMutationWalk) {
  with("fw-kid-canary-walk", [] {
    const uint32_t seed = env("ORACLES_SEED", 1);
    std::mt19937 rng(seed);

    FakeChannel fam(1, "#family", 0x42);
    FakeChannel hidden(2, "#ZyxCh2", 0x77);
    FakeNode zyx(911, "ZyxContact");
    FakeNode room(912, "ZyxRoom");
    fam.setUp();
    hidden.setUp();
    ASSERT_EQ(zyx.add(ADV_CHAT), RESP_OK);
    ASSERT_EQ(room.add(ADV_ROOM), RESP_OK);

    // Seed unmistakable private canaries BEFORE enabling Kid Mode.
    the_mesh.setBLEPin(749281);
    ASSERT_TRUE(startsWith(cli("set pin 749281"), "> pin is now"));
    the_mesh.saveRoomPassword(room.key(), "ZyxRoomPw");
    cli("fakegps 50.061430,19.936580,219");
    ASSERT_EQ(cli("set wpt.1 51.23456,18.76543 ZyxWaypt"), "OK");
    sendRoute({ { 0, 0 }, { 400, 300 }, { 900, 800 } }, "ZyxRoute");
    ASSERT_TRUE(ui_task.core().guide.start(0, false));
    ASSERT_EQ(ui_task.core().guide.state(), RouteGuide::ON_ROUTE);
    zyx.dm("ZyxDmSecret", deviceTime() + 1);
    hidden.say("ZyxContact", "ZyxCh2Msg");
    fam.say("Mom", "Dinner at 6");
    pass(500, 50);

    // Positive control BEFORE Kid Mode: hopName resolves "ZyxContact" in plaintext.
    {
      char hop[32] = "";
      contactctl::hopName(1, zyx.key(), 0, hop, sizeof(hop));
      ASSERT_STREQ(hop, "ZyxContact");
    }

    // Enable Kid Mode.
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(400, 50);
    ASSERT_TRUE(ui_task.kidModeActive());
    EXPECT_EQ(ui_task.core().guide.state(), RouteGuide::OFF);
    EXPECT_EQ(ui_task.core().guide.overviewCount(), 0);
    {
      char hop[32] = "";
      contactctl::hopName(1, zyx.key(), 0, hop, sizeof(hop));
      EXPECT_EQ(hop[0], '?') << "hopName leaked contact name in Kid Mode: " << hop;
      EXPECT_EQ(std::string(hop).find("ZyxContact"), std::string::npos);
    }

    // Snapshot persisted settings & counts (validating every CLI key succeeded).
    const std::string snap_off    = validGet("display.off");
    const std::string snap_bright = validGet("display.brightness");
    const std::string snap_tz     = validGet("tz.offset");
    const std::string snap_12h    = validGet("clock.12h");
    const std::string snap_units  = validGet("units.imperial");
    const std::string snap_lock   = validGet("lock");
    const uint32_t snap_ble_pin   = the_mesh.getBLEPin();
    const uint32_t snap_pref_pin  = the_mesh.getNodePrefs()->ble_pin;
    ASSERT_EQ(snap_pref_pin, 749281u);
    const uint32_t snap_contacts  = the_mesh.getNumContacts();
    const int snap_waypoints      = ui_task.core().waypoints.count();
    ChannelDetails fam_ch{};
    ASSERT_TRUE(the_mesh.getChannel(1, fam_ch));
    const uint8_t fam_hash = fam_ch.channel.hash[0];

    const std::vector<std::string> canaries = {
      "ZyxContact", "ZyxDmSecret", "ZyxRoom", "ZyxRoomPw",
      "ZyxCh2", "ZyxCh2Msg", "ZyxWaypt", "ZyxRoute", "749281"
    };
    static const char* const ALL_SCREENS[] = {
      "home", "settings", "messages", "tools", "nearby", "dashboard",
      "auto-advert", "battery", "live-share", "locator", "trail", "compass",
      "repeater", "clock", "flashlight", "sos", "bot", "ringtone", "status"
    };
    static const char* const KEYS[] = {
      "down", "up", "left", "right", "enter", "cancel", "menu", "next", "prev",
      "down long", "up long", "enter long", "cancel long"
    };

    sent();   // drain pre-walk packets

    // First sweep every screen name directly via open <screen>.
    for (const char* s : ALL_SCREENS) {
      cli("screen on");
      cli(std::string("open ") + s);
      pass(200, 50);
      const std::string cur = screen();
      ASSERT_TRUE(allowedUiNewScreen(cur)) << "open " << s << " landed on " << cur;
      if (!strcmp(s, "tools")) {
        EXPECT_TRUE(shows("Trail"));
        EXPECT_TRUE(shows("Compass"));
        EXPECT_TRUE(shows("Clock"));
        EXPECT_FALSE(shows("Location"));
        EXPECT_FALSE(shows("Comms"));
        EXPECT_FALSE(shows("System"));
      }
      assertNoCanaries(canaries, std::string("open ") + s + " -> " + cur);
      assertNoUnauthorizedTx(fam_hash, std::string("open ") + s);
    }

    // Randomized walk: 350 keys + periodic screen jumps + live hostile RX traffic.
    for (uint32_t step = 0; step < 350; step++) {
      if (step % 25 == 0) {
        const char* s = ALL_SCREENS[rng() % (sizeof(ALL_SCREENS) / sizeof(ALL_SCREENS[0]))];
        cli("screen on");
        cli(std::string("open ") + s);
      } else {
        const char* k = KEYS[rng() % (sizeof(KEYS) / sizeof(KEYS[0]))];
        cli(std::string("key ") + k);
      }
      pass(120, 40);

      if (step % 35 == 10) zyx.dm("ZyxDmSecret", deviceTime() + 100 + step);
      if (step % 35 == 20) hidden.say("ZyxContact", "ZyxCh2Msg");
      if (step % 35 == 30) zyx.dm("[LOC] 51.23456,18.76543", deviceTime() + 200 + step);
      if (step % 70 == 5)  zyx.dm("[SOS] help 51.23456,18.76543", deviceTime() + 300 + step);

      const std::string cur = screen();
      const std::string ctx = "step=" + std::to_string(step) + " scr=" + cur;
      ASSERT_TRUE(allowedUiNewScreen(cur)) << "Escaped allowlist at " << ctx;
      assertNoCanaries(canaries, ctx);
      assertNoUnauthorizedTx(fam_hash, ctx);
    }

    // Persisted state & Kid Mode immutability check.
    EXPECT_TRUE(ui_task.kidModeActive());
    EXPECT_EQ(validGet("lock.kid"), "on");
    EXPECT_EQ(validGet("lock.kid.channel"), "#family");
    EXPECT_EQ(validGet("display.off"), snap_off);
    EXPECT_EQ(validGet("display.brightness"), snap_bright);
    EXPECT_EQ(validGet("tz.offset"), snap_tz);
    EXPECT_EQ(validGet("clock.12h"), snap_12h);
    EXPECT_EQ(validGet("units.imperial"), snap_units);
    EXPECT_EQ(validGet("lock"), snap_lock);
    EXPECT_EQ(the_mesh.getBLEPin(), snap_ble_pin);
    EXPECT_EQ(the_mesh.getNodePrefs()->ble_pin, snap_pref_pin);
    EXPECT_EQ(the_mesh.getNumContacts(), snap_contacts);
    EXPECT_EQ(ui_task.core().waypoints.count(), snap_waypoints);
  });
}

// #2: Transition-edge interleaving fuzzer under ASan/UBSan.
TEST(KidModeFwOracles, TransitionEdgeInterleavingFuzzer) {
  with("fw-kid-interleave", [] {
    const uint32_t seed = env("ORACLES_SEED", 1);
    std::mt19937 rng(seed);
    UiCore& core = ui_task.core();

    FakeChannel fam(1, "#family", 0x42);
    FakeChannel oth(2, "#other", 0x77);
    FakeNode alice(913, "Alice");
    fam.setUp();
    oth.setUp();
    ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
    cli("fakegps 50.061430,19.936580,219");
    sendRoute({ { 0, 0 }, { 400, 300 }, { 900, 800 } }, "InterleaveRoute");

    static const char* const ALL_PAGES =
        "Clock, Favourites, Status, Bluetooth, Advert, Settings, Map, Tools, Messages, Shutdown";
    static const char* const PAGE_MASKS[] = {
      "Clock, Favourites, Status, Bluetooth, Advert, Settings, Map, Tools, Messages, Shutdown",
      "Clock, Messages, Settings, Status",          // hides Map AND Tools (evicts trail)
      "Clock, Messages, Settings, Map, Status",     // hides Tools (evicts tools/compass/clock)
      "Clock, Messages, Settings, Map, Tools"       // hides Status (evicts status)
    };

    for (int round = 0; round < 20; round++) {
      // Properly clear PIN before toggleLock() so every round starts unlocked & awake.
      unlockParentCleanly();
      ASSERT_EQ(cli("set lock.pin 4321"), "OK");
      setChannelSlot(1, "#family", 0x42);
      ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
      ASSERT_TRUE(startsWith(cli(std::string("set pages ") + ALL_PAGES), "OK"));
      pass(150);

      // Actually arm ALL five teardown targets + partial PIN entry across rounds.
      switch (round % 5) {
        case 0:
          core.startSos();
          ASSERT_FALSE(core.sos.idle());
          break;
        case 1:
          core.live_share.track().update(alice.key(), "Alice", 50061430, 19936580, deviceTime(), true);
          ASSERT_GT(core.live_share.track().active(deviceTime()), 0);
          break;
        case 2:
          cli("trail on");
          ASSERT_TRUE(core.trail.isRecording());
          break;
        case 3:
          ASSERT_EQ(cli("set repeater on"), "OK");
          ASSERT_TRUE(the_mesh.repeating());
          break;
        case 4:
          ASSERT_TRUE(core.guide.start(0, false));
          ASSERT_EQ(core.guide.state(), RouteGuide::ON_ROUTE);
          break;
      }
      if (round % 2 == 0) {
        core.events.push(UiEventType::ClockAlert, "Timer done");
        if (ContactInfo* ci = the_mesh.lookupContactByPubKey(alice.key(), PUB_KEY_SIZE))
          core.sendDirectText(*ci, "in-flight dm");
      }
      pass(150, 50);

      // Fire 5 randomized transition edges.
      for (int e = 0; e < 5; e++) {
        switch (rng() % 8) {
          case 0: cli("set lock.kid on"); break;
          case 1: cli("set lock.kid off"); break;
          case 2: cli("screen off"); break;
          case 3: cli("screen on"); break;
          case 4: ui_task.toggleLock(); break;
          case 5:
            setChannelSlot(1, "#family", (uint8_t)(0x50 + (round & 0x0F)));
            break;
          case 6: {
            const int mi = rng() % 4;
            if (ui_task.kidModeActive() && !isLocked() && mi > 0) {
              ASSERT_TRUE(startsWith(cli(std::string("set pages ") + ALL_PAGES), "OK"));
              cli("screen on");
              const char* target = (mi == 1) ? "trail" : (mi == 2) ? "compass" : "status";
              ASSERT_EQ(cli(std::string("open ") + target), "OK");
              pass(120, 40);
              ASSERT_EQ(screen(), target);
              if (mi == 1) {
                // Hiding Map alone keeps Trail reachable via Tools > Trail.
                ASSERT_TRUE(startsWith(cli("set pages Clock, Messages, Settings, Tools, Status"), "OK"));
                pass(120, 40);
                EXPECT_EQ(screen(), "trail");
              }
            }
            ASSERT_TRUE(startsWith(cli(std::string("set pages ") + PAGE_MASKS[mi]), "OK"));
            if (ui_task.kidModeActive()) {
              pass(120, 40);
              if (mi == 1) EXPECT_NE(screen(), "trail");
              if (mi == 2) { EXPECT_NE(screen(), "tools"); EXPECT_NE(screen(), "compass"); EXPECT_NE(screen(), "clock"); }
              if (mi == 3) EXPECT_NE(screen(), "status");
            }
            break;
          }
          case 7:
            if (ui_task.kidModeActive() && !isLocked()) {
              cli("screen on");
              ui_task.beginKidUnlock();
              pass(100);
              cli("type 43");
              pass(100);
              ASSERT_FALSE(ui_task.pinBuffersClean());
            }
            break;
        }
        pass(80 + (rng() % 200), 40);

        if (ui_task.kidModeActive()) {
          ASSERT_TRUE(core.sos.idle()) << "round=" << round << " e=" << e;
          ASSERT_EQ(core.live_share.track().active(deviceTime()), 0) << "round=" << round << " e=" << e;
          ASSERT_FALSE(core.trail.isRecording()) << "round=" << round << " e=" << e;
          ASSERT_FALSE(the_mesh.repeating()) << "round=" << round << " e=" << e;
          ASSERT_EQ(core.guide.state(), RouteGuide::OFF) << "round=" << round << " e=" << e;
          ASSERT_TRUE(allowedUiNewScreen(screen())) << "round=" << round << " scr=" << screen();
        }
      }

      // Non-vacuous sleep + CLI disable lock upgrade & PIN-buffer scrub check:
      // start strictly unlocked with partial PIN digits in RAM, then sleep + CLI disable.
      unlockParentCleanly();
      ASSERT_EQ(cli("set lock.pin 4321"), "OK");
      setChannelSlot(1, "#family", 0x42);
      ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
      ASSERT_EQ(cli("set lock off"), "OK");
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(150);
      ASSERT_TRUE(core.sos.idle()) << "Deterministic teardown SOS failed at round=" << round;
      ASSERT_EQ(core.live_share.track().active(deviceTime()), 0) << "Deterministic teardown live_share failed at round=" << round;
      ASSERT_FALSE(core.trail.isRecording()) << "Deterministic teardown trail failed at round=" << round;
      ASSERT_FALSE(the_mesh.repeating()) << "Deterministic teardown repeater failed at round=" << round;
      ASSERT_EQ(core.guide.state(), RouteGuide::OFF) << "Deterministic teardown guide failed at round=" << round;
      ASSERT_FALSE(isLocked());
      ui_task.beginKidUnlock();
      pass(100);
      cli("type 43");
      pass(100);
      ASSERT_FALSE(ui_task.pinBuffersClean());
      ASSERT_EQ(cli("screen off"), "OK");
      pass(150);
      ASSERT_FALSE(isLocked());
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      pass(150);
      EXPECT_TRUE(isLocked()) << "CLI disable while asleep failed to arm lock at round=" << round;
      EXPECT_TRUE(ui_task.pinBuffersClean()) << "PIN buffer dirty after sleep+disable at round=" << round;
    }
  });
}

// #3: Bidirectional mode-exit & parent-preservation oracle across allowed screens.
TEST(KidModeFwOracles, BidirectionalExitRefreshOracle) {
  with("fw-kid-exit-oracle", [] {
    FakeChannel fam(1, "#family", 0x42);
    FakeChannel oth(2, "#other", 0x77);
    FakeNode alice(914, "Alice");
    fam.setUp();
    oth.setUp();
    ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
    ASSERT_EQ(cli("set repeater on"), "OK");
    sendRoute({ { 0, 0 }, { 400, 300 }, { 900, 800 } }, "ParentRoute");
    ASSERT_TRUE(ui_task.core().guide.start(0, false));
    ASSERT_EQ(ui_task.core().guide.state(), RouteGuide::ON_ROUTE);
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    static const char* const ALLOWED[] = {
      "home", "messages", "settings", "tools", "trail", "compass", "clock", "status"
    };
    for (const char* s : ALLOWED) {
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(200);
      ASSERT_FALSE(the_mesh.repeating());
      ASSERT_EQ(ui_task.core().guide.state(), RouteGuide::OFF);
      cli("screen on");
      ASSERT_EQ(cli(std::string("open ") + s), "OK") << s;
      pass(250);
      if (!strcmp(s, "home")) ASSERT_TRUE(startsWith(screen(), "home/")) << screen();
      else ASSERT_EQ(screen(), s) << "Failed to open allowed screen " << s;

      // Disable Kid Mode via CLI while on screen `s`.
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      pass(250);
      EXPECT_FALSE(ui_task.kidModeActive()) << s;
      EXPECT_TRUE(the_mesh.repeating()) << "Repeater mode not restored after exit on " << s;
      EXPECT_EQ(ui_task.core().guide.state(), RouteGuide::ON_ROUTE)
          << "Parent RouteGuide lost after exit on " << s;
      if (!strcmp(s, "tools")) EXPECT_TRUE(shows("Location"));
    }

    // Verify hidden Home pages (favourites, bluetooth, advert, shutdown) return after exit.
    cli("open home");
    pass(200);
    bool saw_fav = false, saw_bt = false, saw_adv = false, saw_shutdown = false;
    for (int i = 0; i < 20; i++) {
      const std::string sc = screen();
      if (sc == "home/favourites") saw_fav = true;
      if (sc == "home/bluetooth")  saw_bt  = true;
      if (sc == "home/advert")     saw_adv = true;
      if (sc == "home/shutdown")   saw_shutdown = true;
      cli("key right");
      pass(150);
    }
    EXPECT_TRUE(saw_fav);
    EXPECT_TRUE(saw_bt);
    EXPECT_TRUE(saw_adv);
    EXPECT_TRUE(saw_shutdown);
  });
}

// #4: Differential no-op silence oracle on ui-new read-only surfaces.
TEST(KidModeFwOracles, DifferentialNoOpSilenceOracle) {
  with("fw-kid-noop-silence", [] {
    FakeChannel fam(1, "#family", 0x42);
    fam.setUp();
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    // Settings section header (row 0 = top section header): left/right are silent
    // no-ops with Kid Mode OFF and must remain silent (no "Kid mode" banner) when ON.
    cli("open settings");
    pass(250);
    cli("key left");
    pass(200);
    ASSERT_FALSE(shows("Kid mode"));
    cli("key right");
    pass(200);
    ASSERT_FALSE(shows("Kid mode"));

    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(200);
    cli("open settings");
    pass(250);
    cli("key left");
    pass(200);
    EXPECT_FALSE(shows("Kid mode")) << "Section header left triggered spurious Kid mode banner";
    cli("key right");
    pass(200);
    EXPECT_FALSE(shows("Kid mode")) << "Section header right triggered spurious Kid mode banner";

    // Moving onto a real value row (first setting inside first section) must show
    // "Kid mode" feedback AND refuse mutation immediately on key right (no self-cancel).
    const std::string before_off = validGet("display.off");
    const std::string before_br  = validGet("display.brightness");
    cli("key enter");   // expand first section
    pass(150);
    cli("key down");    // first setting inside section
    pass(150);
    cli("key right");
    pass(150);
    EXPECT_TRUE(shows("Kid mode")) << "Expected Kid mode feedback on mutable value row";
    EXPECT_EQ(validGet("display.off"), before_off);
    EXPECT_EQ(validGet("display.brightness"), before_br);
    pass(1600);   // let banner expire
    cli("key left");
    pass(150);
    EXPECT_TRUE(shows("Kid mode"));
    EXPECT_EQ(validGet("display.off"), before_off);
    EXPECT_EQ(validGet("display.brightness"), before_br);
    pass(1600);   // let banner expire before testing Home silence
    ASSERT_FALSE(shows("Kid mode"));

    // Home/Clock: step away and back without spurious banners; enter/menu on Clock
    // must be completely silent no-ops (staying on home/clock with no "Kid mode" alert).
    cli("open home");
    pass(200);
    ASSERT_EQ(screen(), "home/clock");
    cli("key right");
    pass(200);
    ASSERT_NE(screen(), "home/clock");
    EXPECT_FALSE(shows("Kid mode"));
    cli("key left");
    pass(200);
    ASSERT_EQ(screen(), "home/clock");
    EXPECT_FALSE(shows("Kid mode"));
    cli("key enter");
    pass(200);
    EXPECT_EQ(screen(), "home/clock");
    EXPECT_FALSE(shows("Kid mode"));
    cli("key menu");
    pass(200);
    EXPECT_EQ(screen(), "home/clock");
    EXPECT_FALSE(shows("Kid mode"));
  });
}

#else

TEST(KidModeFwOraclesDisabled, CompiledOutCleanly) {
  with("fw-kid-oracles-disabled", [] {
    EXPECT_FALSE(the_mesh.kidModeActive());
    EXPECT_FALSE(ui_task.kidModeActive());
  });
}

#endif

FIRMWARE_TEST_MAIN_NO_DEVICE()
