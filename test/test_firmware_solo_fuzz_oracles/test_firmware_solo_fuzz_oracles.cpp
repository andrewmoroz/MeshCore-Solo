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
#include "../../examples/companion_radio/ui-core/BackupFile.h"
#include "../../examples/companion_radio/ui-core/ScreenLock.h"
#if FEAT_KID_MODE
#include "SimDisplayDriver.h"
#include "../../examples/companion_radio/ui-core/UiCore.h"
#include "../../examples/companion_radio/ui-core/OwnWords.h"
#endif

// General-class fuzzers and stateful property oracles covering Solo MeshCore
// bug classes across PRs #102-#107 (32-bit numeric CLI parsing, sparse contact
// stopConnection teardown, Remote LoRa CLI ownerOnly/prefix isolation, backup
// JSON/downgrade resilience, in-place channel slot-reuse privacy, bistable &
// paced e-ink glass scrubbing, and exhaustive PIN/credential RAM scrubbing).

using namespace fw;

extern MyMesh the_mesh;
extern UITask ui_task;
#if FEAT_KID_MODE
extern DISPLAY_CLASS display;
#endif

namespace {

void with(const char* what, const std::function<void()>& use) {
  std::filesystem::remove_all(DATA);
  sim_hold_clock(HELD_FROM);
  device(what, [&] {
    pass(9000);   // past splash and 8 s CLI rescue window
    use();
  });
}

void sendRemoteCli(FakeNode& peer, const std::string& cmd) {
  static uint32_t seq = 1;
  std::vector<uint8_t> d(5);
  const uint32_t ts = deviceTime() + (++seq);
  memcpy(d.data(), &ts, 4);
  d[4] = TXT_TYPE_CLI_COMMAND << 2;
  d.insert(d.end(), cmd.begin(), cmd.end());
  peer.payload(PAYLOAD_TYPE_TXT_MSG, d);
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

void runNumericParserFuzz() {
  // PR #102 + #105: 32-bit/64-bit numeric boundary, negative, trailing-garbage,
  // and overlong CLI tokens must be rejected cleanly without wrapping or mutating prefs.
  static const char* const KEYS[] = {
    "display.off", "tz.offset", "txdelay", "direct.txdelay",
    "lat", "lon", "pin", "advert.interval"
  };
  static const char* const BAD_TOKENS[] = {
    "-1", "-2147483648", "4294967296",
    "18446744073709551615", "99999999999999999999999999999",
    "123abc", "NaN", "Inf"
  };

  // Snapshot original values (positive control: all keys exist on native_firmware).
  std::vector<std::string> snap;
  for (const char* k : KEYS) {
    const std::string v = get(k);
    ASSERT_FALSE(v.empty()) << k;
    ASSERT_NE(v[0], '(') << "Key missing or errored: " << k << " -> " << v;
    snap.push_back(v);
  }

  for (size_t ki = 0; ki < sizeof(KEYS) / sizeof(KEYS[0]); ki++) {
    const char* k = KEYS[ki];
    for (const char* tok : BAD_TOKENS) {
      // Negative numbers are valid for tz.offset/lat/lon; skip -1 for those three.
      if (tok[0] == '-' && (!strcmp(k, "tz.offset") || !strcmp(k, "lat") || !strcmp(k, "lon"))) {
        if (!strcmp(tok, "-1")) continue;
      }
      const std::string cmd = std::string("set ") + k + " " + tok;
      const std::string r = cli(cmd);
      EXPECT_NE(r, "(none)") << cmd;
      EXPECT_NE(r, "(longer than a frame)") << cmd;
      EXPECT_NE(r, "OK") << "Invalid token accepted: " << cmd << " -> " << r;
      EXPECT_TRUE(startsWith(r, "Error") || startsWith(r, "ERROR") || startsWith(r, "Invalid"))
          << "Unexpected reply for invalid token '" << cmd << "': " << r;
      EXPECT_EQ(get(k), snap[ki]) << "Pref mutated by rejected command: " << cmd;
    }
  }

  // Overlong CLI command delivered directly past the 160-byte console cap (within MAX_FRAME=176).
  char overlong_reply[160] = {};
  const std::string long_cmd = "set display.off " + std::string(165, '9');
  ASSERT_GT(long_cmd.size(), 160u);
  the_mesh.handleCliCommand(long_cmd.c_str(), overlong_reply, sizeof(overlong_reply));
  EXPECT_NE(std::string(overlong_reply), "OK");
  EXPECT_EQ(get("display.off"), snap[0]);
}

void runRemoteCliHostileFuzz(bool kid_active) {
  // PR #104 + #107: Remote LoRa 0x10 CLI with bare commands and xx| routing
  // prefixes must refuse every owner-only command with exact error text, and
  // space-padded prefixes must never bypass ownerOnly().
  FakeNode peer(941, "RemotePeer");
  peer.answer = false;
  ASSERT_EQ(peer.add(ADV_CHAT), RESP_OK);
  ContactInfo* ci = the_mesh.lookupContactByPubKey(peer.key(), PUB_KEY_SIZE);
  ASSERT_NE(ci, nullptr);
  ci->flags |= 0x10;   // remote CLI permission

  // Positive control: normal remote read works.
  peer.commands.clear();
  sent();
  sendRemoteCli(peer, "get name");
  peer.serve(1200);
  ASSERT_FALSE(peer.commands.empty());
  EXPECT_TRUE(startsWith(peer.commands.back(), "> ")) << peer.commands.back();

  // Commands guaranteed to hit ownerOnly() / blockRemoteLock() on native_firmware.
  static const char* const OWNER_ONLY[] = {
    "set lock.pin ", "set lock.pin 9999",
    "set pin 111111", "get pin", "set room.pw deadbeef secret", "get room.pw.0",
    "input", "key enter", "key down", "btn click",
    "set display.off 30 s",
#if FEAT_KID_MODE
    "get lock.pin", "opts lock.pin",
    "get lock.kid", "set lock.kid off", "set lock.kid on", "opts lock.kid",
    "get lock.kid.channel", "set lock.kid.channel none", "opts lock.kid.channel",
#endif
  };
  static const char* const VALID_PREFIXES[] = { "", "ab|", "00|", "ff|" };
  const uint32_t seed = env("ORACLES_SEED", 1);
  std::mt19937 rng(seed + (kid_active ? 500u : 0u));

  for (const char* cmd : OWNER_ONLY) {
    const char* pfx = VALID_PREFIXES[rng() % (sizeof(VALID_PREFIXES) / sizeof(VALID_PREFIXES[0]))];
    const std::string full = std::string(pfx) + cmd;
    peer.commands.clear();
    sent();
    sendRemoteCli(peer, full);
    peer.serve(1200);
    ASSERT_FALSE(peer.commands.empty()) << "No reply for remote '" << full << "'";
    std::string rep = peer.commands.back();
    if (rep.size() >= 3 && rep[2] == '|') rep = rep.substr(3);
    EXPECT_EQ(rep, "Error, only over USB or Bluetooth") << "Remote cmd '" << full << "'";
  }

  // Deterministic bypass probes: unspaced xx| AND space-padded xx| + leading-space variants.
  for (const char* probe : {
    "ab|set lock.pin ", "00|set lock.pin ", "ff|key enter",
    "ab| set lock.pin ", "  set lock.pin ",
#if FEAT_KID_MODE
    "ab|set lock.kid off", "ab| set lock.kid off",
#endif
    "open settings", "screen off", "hist #family", "send #family hijack"
  }) {
    peer.commands.clear();
    sent();
    sendRemoteCli(peer, probe);
    peer.serve(1200);
    ASSERT_FALSE(peer.commands.empty()) << probe;
    std::string rep = peer.commands.back();
    if (rep.size() >= 3 && rep[2] == '|') rep = rep.substr(3);
    EXPECT_NE(rep, "OK") << "Remote bypass on '" << probe << "'";
    EXPECT_TRUE(rep == "Error, only over USB or Bluetooth" ||
                startsWith(rep, "Unknown") ||
                startsWith(rep, "Error,")) << probe << " -> " << rep;
  }

  // Exhaustive optsat 0..N enumeration over Remote LoRa must never expose blocked lock keys.
  for (int i = 0; i < 160; i++) {
    peer.commands.clear();
    sent();
    sendRemoteCli(peer, "optsat " + std::to_string(i));
    peer.serve(600);
    ASSERT_FALSE(peer.commands.empty()) << "optsat " << i;
    const std::string& rep = peer.commands.back();
    if (rep == "No more keys") break;
#if FEAT_KID_MODE
    EXPECT_EQ(rep.find("@lock.pin "), std::string::npos) << rep;
    EXPECT_EQ(rep.find("@lock.kid "), std::string::npos) << rep;
    EXPECT_EQ(rep.find("@lock.kid.channel "), std::string::npos) << rep;
#endif
  }

#if FEAT_KID_MODE
  EXPECT_EQ(the_mesh.kidModeActive(), kid_active);
#endif
  peer.remove();
}

void runBackupJsonFuzz(bool kid_active) {
  // PR #105 + #107: Exported backup never contains lock.kid; hostile,
  // malformed, truncated, wrong-typed, and downgrade JSON restores never crash,
  // report errors on malformed sections, and never violate Kid Mode or PIN invariants.
  bkfile::Buf inner;
  jsonw::Writer w(bkfile::Buf::put, &inner);
  bkfile::Report wrep;
  ASSERT_TRUE(the_mesh.backupWrite(w, false, wrep));
  const std::string base_json(inner.p, inner.n);
  EXPECT_EQ(base_json.find("\"lock.kid\""), std::string::npos);

  const bool pin_before = screenlock::isSet(*the_mesh.getNodePrefs());
  const uint32_t parts = bkfile::partBit(bkfile::P_SETTINGS) | bkfile::partBit(bkfile::P_CHANNELS);

  // Payloads that MUST report bad > 0 (malformed types/values) under both KM=1 and KM=0.
  static const char* const INVALID_SCHEMA_PAYLOADS[] = {
    R"({"format":"meshcore-solo-config","version":2,"channels":[{"idx":1,"name":"Bad","secret":"zzzz"},{"idx":99,"name":"OOB","secret":"11111111111111111111111111111111"}]})",
    R"({"format":"meshcore-solo-config","version":2,"channels":"not-an-array","contacts":12345,"settings":[]})",
    R"({"format":"meshcore-solo-config","version":2,"settings":{"display.off":true,"tz.offset":-999999999999,"lat":1e308}})",
  };
  for (const char* raw : INVALID_SCHEMA_PAYLOADS) {
    std::string buf(raw);
    bkfile::Report rrep;
    the_mesh.backupRestore(jsonr::parse(&buf[0], buf.size()), parts, rrep);
    EXPECT_GT(rrep.bad, 0) << "Malformed backup accepted with bad==0: " << raw;
#if FEAT_KID_MODE
    EXPECT_EQ(the_mesh.kidModeActive(), kid_active) << raw;
#endif
  }

  // Adversarial Kid Mode / downgrade / empty payloads.
  static const char* const HOSTILE_PAYLOADS[] = {
    "", "{", "{}", "[]",
    R"({"format":"meshcore-solo-config","version":2,"settings":{"lock.kid":"on","lock.kid.channel":"#other"}})",
    R"({"format":"meshcore-solo-config","version":2,"settings":{"lock.kid":"off","lock.kid.channel":"none","lock.pin":""}})",
    R"({"format":"meshcore-solo-config","version":2,"settings":{"lock.kid":123,"lock.kid.channel":null,"display.off":"99999999999999999999999"}})",
    R"({"format":"meshcore-solo-config","version":2,"settings":{"lock.kid":"bogus","lock.kid.channel":"#doesnotexist"}})",
  };
  for (const char* raw : HOSTILE_PAYLOADS) {
    std::string buf(raw);
    bkfile::Report rrep;
    the_mesh.backupRestore(jsonr::parse(buf.empty() ? nullptr : &buf[0], buf.size()), parts, rrep);
#if FEAT_KID_MODE
    EXPECT_EQ(the_mesh.kidModeActive(), kid_active) << "Payload flipped kidModeActive: " << raw;
#endif
    if (pin_before) EXPECT_TRUE(screenlock::isSet(*the_mesh.getNodePrefs())) << "Restore cleared screen PIN: " << raw;
  }

  // Random truncations of valid exported JSON must fail safely without UB/OOB.
  const uint32_t seed = env("ORACLES_SEED", 1);
  std::mt19937 rng(seed + 777u);
  for (int i = 0; i < 16; i++) {
    const size_t cut = base_json.empty() ? 0 : (rng() % base_json.size());
    std::string trunc = base_json.substr(0, cut);
    bkfile::Report rrep;
    the_mesh.backupRestore(jsonr::parse(trunc.empty() ? nullptr : &trunc[0], trunc.size()), parts, rrep);
#if FEAT_KID_MODE
    EXPECT_EQ(the_mesh.kidModeActive(), kid_active) << "Truncated JSON flipped kidModeActive at cut=" << cut;
#endif
    if (pin_before) EXPECT_TRUE(screenlock::isSet(*the_mesh.getNodePrefs()));
  }
}

}  // namespace

#if FEAT_KID_MODE

namespace {

std::string screen() { return split(hook("ui"), '|')[0]; }
bool isLocked() {
  const auto parts = split(hook("ui"), '|');
  return parts.size() > 2 && parts[2] == "1";
}
bool displayReportedOn() {
  const auto parts = split(hook("ui"), '|');
  return parts.size() > 3 && parts[3] == "on";
}
bool shows(const std::string& text) {
  for (const SimText& t : sim_texts_shown())
    if (t.s.find(text) != std::string::npos) return true;
  return false;
}

}  // namespace

// #1 (Round 2, 7, 40 High): Randomized multi-slot channel lifecycle fuzzer.
TEST(SoloFuzzOracles, ChannelLifecycleSlotReuseFuzzer) {
  with("solo-fuzz-ch-slot-reuse", [] {
    const uint32_t seed = env("ORACLES_SEED", 1);
    std::mt19937 rng(seed);
    UiCore& core = ui_task.core();

    ASSERT_EQ(cli("set lock.pin 4321"), "OK");

    uint8_t cur_sec[5] = { 0, 0x11, 0x22, 0x33, 0x44 };
    std::string cur_name[5] = { "", "#slot1", "#slot2", "#slot3", "#slot4" };

    for (uint8_t s = 1; s <= 4; s++) setChannelSlot(s, cur_name[s].c_str(), cur_sec[s]);
    pass(200);

    for (int step = 0; step < 24; step++) {
      const uint8_t slot = (uint8_t)(1 + (rng() % 4));
      const std::string canary = "CanaryS" + std::to_string(slot) + "T" + std::to_string(step);
      const std::string own_word =
          std::string("OwnWord") + char('a' + slot) + char('a' + (step % 26)) + "zz";

      ASSERT_EQ(cli("set lock.kid off"), "OK");
      if (cur_sec[slot] == 0) {
        cur_sec[slot] = (uint8_t)(0x50 + ((step + slot) & 0x3F));
        cur_name[slot] = "#s" + std::to_string(slot) + "_" + std::to_string(step);
        setChannelSlot(slot, cur_name[slot].c_str(), cur_sec[slot]);
      }
      FakeChannel ch(slot, cur_name[slot].c_str(), cur_sec[slot]);
      ch.say("AdultSender", canary.c_str());
      pass(200);
      ASSERT_GE(core.addOwnChannelMsg(slot, own_word.c_str()), 0);
      ui_task.getNodePrefs()->ch_fav_bitmask |= (1ULL << slot);
      const int cnt_before = core.history.histCountForChannel(slot);
      const int unr_before = core.history.chUnread(slot);
      ASSERT_GE(cnt_before, 2);
      ASSERT_GE(unr_before, 1);

      const int op = rng() % 4;
      if (op == 0) {
        // Pure rename (identical secret): MUST preserve history, unread, prefs, and Kid binding.
        ASSERT_EQ(cli(std::string("set lock.kid.channel ") + cur_name[slot]), "OK");
        ASSERT_EQ(cli("set lock.kid on"), "OK");
        cur_name[slot] = "#ren" + std::to_string(slot) + "_" + std::to_string(step);
        setChannelSlot(slot, cur_name[slot].c_str(), cur_sec[slot]);
        pass(150);
        EXPECT_EQ(core.history.histCountForChannel(slot), cnt_before);
        EXPECT_EQ(core.history.chUnread(slot), unr_before);
        EXPECT_NE(ui_task.getNodePrefs()->ch_fav_bitmask & (1ULL << slot), 0ULL);
        EXPECT_EQ(the_mesh.kidAllowedChannel(), slot);
      } else if (op == 1) {
        // Positive control: OwnWords indexes own_word BEFORE secret overwrite.
        {
          suggest::Own::Entry buf[32];
          suggest::Own own(buf, 32);
          suggest::gather(own, core.history);
          suggest::Offer pre;
          suggest::Finder::find(own_word.substr(0, 9).c_str(), suggest::Dict{}, &own, pre);
          ASSERT_GT(pre.n, 0) << "OwnWords precondition missing before overwrite at step=" << step;
        }
        // In-place secret overwrite (different non-zero secret): wipes RAM history, unread, OwnWords.
        uint8_t next_sec = (uint8_t)(cur_sec[slot] ^ 0x5A);
        if (next_sec == 0 || next_sec == cur_sec[slot]) next_sec = 0xA5;
        cur_sec[slot] = next_sec;
        cur_name[slot] = "#kid" + std::to_string(slot) + "_" + std::to_string(step);
        setChannelSlot(slot, cur_name[slot].c_str(), cur_sec[slot]);
        pass(150);
        EXPECT_EQ(core.history.histCountForChannel(slot), 0) << "step=" << step;
        EXPECT_EQ(core.history.chUnread(slot), 0) << "step=" << step;
        EXPECT_FALSE(core.history.chUnreadOverflow(slot));

        ASSERT_EQ(cli(std::string("set lock.kid.channel ") + cur_name[slot]), "OK");
        ASSERT_EQ(cli("set lock.kid on"), "OK");
        ASSERT_EQ(cli("open messages"), "OK");
        pass(200);
        ASSERT_EQ(screen(), "messages");
        EXPECT_FALSE(shows(canary)) << "Prior slot message leaked at step=" << step;
        EXPECT_FALSE(shows(own_word)) << "Prior slot own message leaked at step=" << step;
        EXPECT_EQ(core.kidUnreadTotal(), 0);
        {
          suggest::Own::Entry buf[32];
          suggest::Own own(buf, 32);
          suggest::gather(own, core.history);
          suggest::Offer off;
          suggest::Finder::find(own_word.substr(0, 9).c_str(), suggest::Dict{}, &own, off);
          EXPECT_EQ(off.n, 0) << "Prior slot OwnWord leaked at step=" << step;
        }

        // Overwrite while active in Kid Mode -> must clear binding & evict UI.
        ASSERT_GE(core.addOwnChannelMsg(slot, "KidMsgTemp"), 0);
        next_sec = (uint8_t)(cur_sec[slot] ^ 0x33);
        if (next_sec == 0 || next_sec == cur_sec[slot]) next_sec = 0xC3;
        cur_sec[slot] = next_sec;
        cur_name[slot] = "#rot" + std::to_string(slot) + "_" + std::to_string(step);
        setChannelSlot(slot, cur_name[slot].c_str(), cur_sec[slot]);
        pass(200);
        EXPECT_EQ(core.history.histCountForChannel(slot), 0);
        EXPECT_EQ(get("lock.kid.channel"), "none");
        EXPECT_TRUE(startsWith(screen(), "home/")) << screen();
      } else if (op == 2) {
        // Delete (all-zero secret) while active as Kid channel: wipes history, prefs, binding, evicts UI.
        ASSERT_EQ(cli(std::string("set lock.kid.channel ") + cur_name[slot]), "OK");
        ASSERT_EQ(cli("set lock.kid on"), "OK");
        ASSERT_EQ(cli("open messages"), "OK");
        pass(150);
        ASSERT_EQ(screen(), "messages");
        cur_sec[slot] = 0;
        setChannelSlot(slot, "", 0);
        pass(200);
        EXPECT_EQ(core.history.histCountForChannel(slot), 0);
        EXPECT_EQ(core.history.chUnread(slot), 0);
        EXPECT_EQ(ui_task.getNodePrefs()->ch_fav_bitmask & (1ULL << slot), 0ULL);
        EXPECT_EQ(get("lock.kid.channel"), "none");
        EXPECT_TRUE(startsWith(screen(), "home/")) << screen();
      } else {
        // Empty-name overwrite with identical secret on active Kid channel: fails closed & evicts UI.
        ASSERT_EQ(cli(std::string("set lock.kid.channel ") + cur_name[slot]), "OK");
        ASSERT_EQ(cli("set lock.kid on"), "OK");
        ASSERT_EQ(cli("open messages"), "OK");
        pass(150);
        ASSERT_EQ(screen(), "messages");
        setChannelSlot(slot, "", cur_sec[slot]);
        pass(200);
        EXPECT_EQ(get("lock.kid.channel"), "none");
        EXPECT_TRUE(startsWith(screen(), "home/")) << screen();
        setChannelSlot(slot, cur_name[slot].c_str(), cur_sec[slot]);
      }
    }
  });
}

// #2 (PR #102 + #104 + #105 + #107): Remote LoRa CLI & 32/64-bit numeric parser fuzzer.
TEST(SoloFuzzOracles, RemoteCliAndNumericParserFuzzer) {
  with("solo-fuzz-remote-cli", [] {
    FakeChannel fam(1, "#family", 0x42);
    fam.setUp();
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    runNumericParserFuzz();
    runRemoteCliHostileFuzz(false);

    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(200);
    runRemoteCliHostileFuzz(true);
    runNumericParserFuzz();
    EXPECT_TRUE(the_mesh.kidModeActive());
  });
}

// #3 (PR #105 + #107): Backup/restore cross-version & hostile JSON fuzzer.
TEST(SoloFuzzOracles, BackupRestoreCrossVersionFuzzer) {
  with("solo-fuzz-backup-json", [] {
    FakeChannel fam(1, "#family", 0x42);
    FakeChannel oth(2, "#other", 0x77);
    fam.setUp();
    oth.setUp();
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    runBackupJsonFuzz(false);

    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(200);
    runBackupJsonFuzz(true);
    EXPECT_EQ(get("lock.kid.channel"), "#family");
    EXPECT_TRUE(the_mesh.kidModeActive());
  });
}

// #4 (PR #103 + #107): Sparse freed contact slots + real keep-alive connection & session teardown.
TEST(SoloFuzzOracles, ContactFreedSlotStopConnectionFuzzer) {
  with("solo-fuzz-freed-contacts", [] {
    const uint32_t seed = env("ORACLES_SEED", 1);
    std::mt19937 rng(seed);
    UiCore& core = ui_task.core();

    FakeChannel fam(1, "#family", 0x42);
    fam.setUp();
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    std::vector<FakeNode> peers;
    for (int i = 0; i < 6; i++) {
      peers.emplace_back(950 + i, ("Peer" + std::to_string(i)).c_str());
      peers.back().keep_alive = 1;   // 16 s keep-alive so real BaseChatMesh connection starts on login
      const uint8_t adv = (i % 3 == 0) ? ADV_CHAT : (i % 3 == 1) ? ADV_REPEATER : ADV_ROOM;
      ASSERT_EQ(peers.back().add(adv), RESP_OK);
    }

    for (int round = 0; round < 6; round++) {
      // Toggle removable contacts (0, 3, 4, 5) to create sparse tombstones while keeping
      // repeater 1 and room 2 alive for deterministic session + keep-alive preconditions.
      static const int CHURN[] = { 0, 3, 4, 5 };
      const int idx = CHURN[rng() % 4];
      if (the_mesh.lookupContactByPubKey(peers[idx].key(), PUB_KEY_SIZE)) {
        peers[idx].remove();
      } else {
        const uint8_t adv = (idx % 3 == 0) ? ADV_CHAT : (idx % 3 == 1) ? ADV_REPEATER : ADV_ROOM;
        ASSERT_EQ(peers[idx].add(adv), RESP_OK);
      }

      ContactInfo* rep_ci = the_mesh.lookupContactByPubKey(peers[1].key(), PUB_KEY_SIZE);
      ContactInfo* room_ci = the_mesh.lookupContactByPubKey(peers[2].key(), PUB_KEY_SIZE);
      ASSERT_NE(rep_ci, nullptr);
      ASSERT_NE(room_ci, nullptr);

      // Establish a real keep-alive BaseChatMesh connection to room 2 (keep_alive=1 -> 16 s).
      core.rooms.login(*room_ci, "password");
      peers[2].serve(1200);
      ASSERT_TRUE(core.rooms.isLoggedIn(room_ci->id.pub_key)) << "Room login failed at round=" << round;

      // Also start an in-flight admin login to repeater 1 (no answer -> stays LOGGING_IN).
      peers[1].answer = false;
      core.admin.start(*rep_ci);
      core.admin.login("AdminSecretPw");
      ASSERT_EQ(core.admin.state(), AdminSession::LOGGING_IN);

      // Enable Kid Mode: kidTeardown() must stop all connections (past tombstone slots) & scrub sessions.
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(200);
      EXPECT_EQ(core.admin.state(), AdminSession::IDLE);
      EXPECT_FALSE(core.rooms.loggingIn());
      EXPECT_FALSE(core.rooms.isLoggedIn(room_ci->id.pub_key));

      // Drain TX, then advance 20 s (> 16 s keep_alive): zero keep-alive packets may transmit.
      sent();
      pass(20000, 1000);
      EXPECT_TRUE(sent().empty()) << "Keep-alive connection survived kidTeardown at round=" << round;

      ASSERT_EQ(cli("set lock.kid off"), "OK");
      pass(100);
    }
  });
}

// #5 (Round 40 / Round 48): Randomized bistable e-ink wake-and-overwrite fuzzer.
TEST(SoloFuzzOracles, EinkBistableGlassPrivacyFuzzer) {
  with("solo-fuzz-eink-glass", [] {
    const uint32_t seed = env("ORACLES_SEED", 1);
    std::mt19937 rng(seed);
    const bool eink = display.isEink();

    FakeChannel fam(1, "#family", 0x42);
    FakeChannel oth(2, "#other", 0x77);
    FakeNode alice(961, "Alice");
    fam.setUp();
    oth.setUp();
    ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
    oth.say("Bob", "GlassSecretCanary");
    alice.dm("LockedSecretDm", deviceTime() + 1);
    pass(250);

    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    for (int round = 0; round < 10; round++) {
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      ASSERT_EQ(cli("set lock.pin "), "OK");
      ASSERT_EQ(cli("screen on"), "OK");
      pass(120);
      for (int i = 0; i < 3 && isLocked(); i++) { ui_task.toggleLock(); pass(120); }
      ASSERT_FALSE(isLocked());
      ASSERT_EQ(cli("set lock.pin 4321"), "OK");
      ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
      ui_task.getNodePrefs()->home_pages_mask = 0;
      ui_task.getNodePrefs()->page_order_set = 0;
      ui_task.getNodePrefs()->lock_compact = 1;

      const bool start_locked = (rng() % 2 == 1);
      if (start_locked) {
        ui_task.toggleLock();
        pass(200);
        ASSERT_TRUE(isLocked());
        ASSERT_TRUE(shows("1 new") || shows("Msgs"));
      } else {
        ASSERT_EQ(cli("chat 2"), "OK");
        pass(200);
        ASSERT_TRUE(shows("GlassSecretCanary"));
      }

      ASSERT_EQ(cli("screen off"), "OK");
      pass(120);
      ASSERT_FALSE(display.isOn());

      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(250);

      if (!eink) {
        EXPECT_FALSE(display.isOn()) << "OLED spuriously woke at round=" << round;
        EXPECT_FALSE(displayReportedOn());
      } else {
        EXPECT_TRUE(display.isOn()) << "E-ink failed to wake and overwrite glass at round=" << round;
        EXPECT_FALSE(shows("GlassSecretCanary")) << "Bistable glass leaked secret at round=" << round;
        if (start_locked) {
          EXPECT_FALSE(shows("1 new"));
          EXPECT_FALSE(shows("Msgs"));
          pass(2500, 250);
          EXPECT_FALSE(display.isOn()) << "Locked e-ink failed to sleep after glance at round=" << round;
          ASSERT_TRUE(startsWith(cli("get pages"), "> "));
          pass(100);
          EXPECT_FALSE(display.isOn()) << "get pages woke off e-ink at round=" << round;
        }
      }
    }
  });
}

// #6 (PR #106 + Rounds 2-40): Exhaustive PIN & credential RAM-scrub exit-edge fuzzer.
TEST(SoloFuzzOracles, PinAndCredentialScrubExitEdgeFuzzer) {
  with("solo-fuzz-pin-scrub", [] {
    FakeChannel fam(1, "#family", 0x42);
    fam.setUp();
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(200);

    // 0. If built as a one-button board, prove real OneButton strip digit entry
    // and scrub cleanly before switching to key-mode exit edges.
    if (ui_task.oneButtonUi()) {
      ui_task.beginKidUnlock();
      pass(120);
      ASSERT_EQ(cli("btn long"), "OK");   // pick digit '0' on PIN strip
      pass(120);
      ASSERT_FALSE(ui_task.pinBuffersClean());
      ui_task.toggleLock();
      pass(150);
      EXPECT_TRUE(ui_task.pinBuffersClean());
      ui_task.toggleLock();
      pass(150);
    }

    // 1. Kid unlock prompt across exit edges: cancel, wrong submit, 15s idle timeout,
    // real display auto-off timeout, toggleLock, and CLI disable.
    cli("key left");   // enable key-mode input on one-button builds too
    pass(120);
    for (int edge = 0; edge < 6; edge++) {
      ASSERT_EQ(cli("set lock.pin 4321"), "OK");
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      ui_task.getNodePrefs()->auto_off_secs = (edge == 3) ? 5 : 0;
      ASSERT_EQ(cli("screen on"), "OK");
      pass(150);
      if (isLocked()) { ui_task.toggleLock(); pass(150); }
      ui_task.beginKidUnlock();
      pass(120);
      cli("type 98");
      pass(120);
      ASSERT_FALSE(ui_task.pinBuffersClean()) << "Precondition dirty failed at edge=" << edge;

      switch (edge) {
        case 0: cli("key cancel"); pass(150); break;
        case 1: cli("type"); pass(150); break;               // wrong PIN submit
        case 2: pass(16000, 1000); break;                    // 15 s idle timeout
        case 3:
          pass(7000, 500);
          EXPECT_FALSE(display.isOn()) << "Auto-off timeout did not turn display off";
          ui_task.getNodePrefs()->auto_off_secs = 0;
          break;
        case 4: ui_task.toggleLock(); pass(150); break;
        case 5: cli("set lock.kid off"); pass(150); break;
      }
      EXPECT_TRUE(ui_task.pinBuffersClean()) << "Dirty PIN buffer after exit edge=" << edge;
    }

    // 2. CardKB Compact mode: Tab & non-canceling arrows (Left + Up) are no-ops on PIN prompts, Enter submits.
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    ASSERT_EQ(cli("screen on"), "OK");
    pass(150);
    if (isLocked()) { ui_task.toggleLock(); pass(150); }
    ui_task.getNodePrefs()->keyboard_cardkb_compact = 1;
    ui_task.beginKidUnlock();
    pass(120);
    ASSERT_EQ(cli("cardkb 343309b4b532310d"), "OK");   // "43" + Tab + Left + Up + "21" + Enter
    pass(250);
    ui_task.getNodePrefs()->keyboard_cardkb_compact = 0;
    EXPECT_FALSE(the_mesh.kidModeActive());
    EXPECT_TRUE(ui_task.pinBuffersClean());
  });
}

#else

// PR #102-#106 oracles STILL run even when FEAT_KID_MODE=0.
TEST(SoloFuzzOraclesDisabled, CoreNumericRemoteCliAndDowngradeBackupFuzz) {
  with("solo-fuzz-disabled", [] {
    EXPECT_FALSE(the_mesh.kidModeActive());
    runNumericParserFuzz();
    runRemoteCliHostileFuzz(false);
    runBackupJsonFuzz(false);
  });
}

#endif

FIRMWARE_TEST_MAIN_NO_DEVICE()
