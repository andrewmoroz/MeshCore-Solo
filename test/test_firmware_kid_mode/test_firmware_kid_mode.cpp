#include "../firmware/FakeNode.h"

#include <random>
#include <sstream>

#include "SimDisplayDriver.h"
#include "MyMesh.h"
#include "UITask.h"
#include "../../examples/companion_radio/ui-core/BotConfig.h"
#include "../../examples/companion_radio/ui-core/UiCore.h"
#include "../../examples/companion_radio/ui-core/NearbyModel.h"
#include "../../examples/companion_radio/ui-core/SettingsSchema.h"

// End-to-end ui-new Kid Mode tests on the full firmware:
// - CLI config (lock.kid, lock.kid.channel) + fail-open without PIN
// - Single family channel send & receive; Public, other channels, DMs, Rooms blocked
// - Fail-closed when the chosen family channel is removed
// - Read-only Settings & tools (no /prefs.json drift)
// - Pocket lock wakes without PIN while Kid Mode is active
// - PIN unlock with 5-try / 30 s lockout

using namespace fw;

extern UITask ui_task;
extern "C" uint8_t sim_bot_ch_slot();
extern "C" void sim_bot_set_slot(uint8_t s);

namespace {

void key(const char* name, int times = 1) {
  while (times--) {
    ASSERT_EQ(cli(std::string("key ") + name), "OK");
    pass(150);
  }
}

std::string screen() { return split(hook("ui"), '|')[0]; }

bool shows(const char* text) {
  for (const SimText& t : sim_texts_shown())
    if (t.s.find(text) != std::string::npos) return true;
  return false;
}

void typeText(const char* text) {
  for (const char* p = text; *p; p++) {
    ASSERT_EQ(cli(std::string("type ") + *p), "OK");
    pass(120);
  }
}

void submitText() {
  ASSERT_EQ(cli("type"), "OK");
  pass(200);
}

void clearKidMode() {
  cli("set lock.kid off");
  cli("set lock.kid.channel none");
  cli("set lock.pin ");
  ui_task.pinTries().ok();
  pass(200);
}

class KidModeFirmware : public ::testing::Test {
protected:
  struct BootSnap {
    uint8_t bot_ch = 0xFF, bot_ch2 = 0xFF, loc_ch = 0xFF, kid_ch = 0;
    uint32_t kid_hash = 0xFFFFFFFFu;
  };
  static BootSnap s_boot;
  static bool s_boot_captured;
  static void SetUpTestSuite() {
    sim_hold_clock(1790000000);
    if (!s_boot_captured) {
      if (const NodePrefs* p = ui_task.getNodePrefs()) {
        s_boot = { p->bot_channel_idx, p->bot_ch2_idx, p->loc_share_channel_idx,
                   p->kid_channel_idx, p->kid_channel_hash };
        s_boot_captured = true;
      }
    }
  }
  void SetUp() override {
    ASSERT_EQ(cli("screen on"), "OK");
    clearKidMode();
    if (ui_task.isLocked()) ui_task.toggleLock();
    ui_task.core().markAllRead();
    pass(300);
  }
  void TearDown() override {
    clearKidMode();
    if (ui_task.isLocked()) ui_task.toggleLock();
    cli("open home");
    pass(200);
  }
};
KidModeFirmware::BootSnap KidModeFirmware::s_boot = {};
bool KidModeFirmware::s_boot_captured = false;

}  // namespace

TEST_F(KidModeFirmware, FreshBootPreservesFactoryChannelDefaults) {
  // Captured in SetUpTestSuite() right after MyMesh::begin() on a fresh empty
  // filesystem (order-independent under --gtest_shuffle): factory slot-0
  // defaults for Bot and Live Share stay 0 (matching seeded Public), while Kid
  // channel starts unset (NO_CHANNEL / 0).
  ASSERT_TRUE(s_boot_captured);
  EXPECT_EQ(s_boot.bot_ch, 0);
  EXPECT_EQ(s_boot.bot_ch2, 0);
  EXPECT_EQ(s_boot.loc_ch, 0);
  EXPECT_EQ(s_boot.kid_ch, (uint8_t)NodePrefs::NO_CHANNEL);
  EXPECT_EQ(s_boot.kid_hash, 0u);
}

TEST_F(KidModeFirmware, SingleChannelAllowedAndOthersDisabled) {
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();

  FakeNode alice(501, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode lounge(502, "Lounge");
  ASSERT_EQ(lounge.add(ADV_ROOM), RESP_OK);
  pass(200);

  // Without a PIN, CLI refuses set lock.kid on; even if kid_mode is forced in
  // memory without a PIN, kidModeActive() fails open so the owner isn't locked out,
  // and setting a fresh PIN clears any stale kid_mode flag.
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  EXPECT_EQ(cli("set lock.kid on"), "Error, set Screen PIN first");
  EXPECT_EQ(get("lock.kid"), "off");
  EXPECT_EQ(get("lock.kid.channel"), "Family");
  ui_task.getNodePrefs()->kid_mode = 1;
  EXPECT_FALSE(ui_task.kidModeActive());

  // Setting a fresh PIN via CLI clears stale kid_mode; explicit set lock.kid on activates Kid Mode.
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  EXPECT_FALSE(ui_task.kidModeActive());
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_FALSE(ui_task.screenUnlockNeedsPin());
  EXPECT_EQ(ui_task.kidAllowedChannel(), 1);
  EXPECT_TRUE(ui_task.kidChannelAllowed(1));
  EXPECT_FALSE(ui_task.kidChannelAllowed(0));
  EXPECT_FALSE(ui_task.kidChannelAllowed(2));
  EXPECT_FALSE(ui_task.kidDmAllowed());

  // Drain any boot packets first.
  sent();

  // Outgoing on disabled channels & DM must fail closed and transmit nothing.
  EXPECT_FALSE(ui_task.core().sendChannelText(0, "should not go to public"));
  EXPECT_FALSE(ui_task.core().sendChannelText(2, "should not go to other"));
  ContactInfo alice_ci;
  ASSERT_TRUE(MessageHistory::contactByPrefix(alice.key(), alice_ci));
  EXPECT_FALSE(ui_task.core().sendDirectText(alice_ci, "should not go to dm"));
  pass(500);
  EXPECT_TRUE(sent().empty());

  // Outgoing on the allowed Family channel succeeds over the air.
  EXPECT_TRUE(ui_task.core().sendChannelText(1, "hi mom"));
  family.listen(2000);
  ASSERT_FALSE(family.heard.empty());
  EXPECT_NE(family.heard.back().find("hi mom"), std::string::npos);

  // Incoming on Other channel, DM, and Room are ignored (no unread, no filing).
  const int hist_other_before = ui_task.core().history.histCountForChannel(2);
  const int hist_dm_before = ui_task.core().history.dmHistCountForContact(alice.key());
  other.say("Bob", "ignored channel msg");
  alice.dm("ignored dm");
  lounge.post(alice.key(), "ignored room post");
  pass(500);
  EXPECT_EQ(ui_task.core().history.histCountForChannel(2), hist_other_before);
  EXPECT_EQ(ui_task.core().history.dmHistCountForContact(alice.key()), hist_dm_before);
  EXPECT_EQ(ui_task.core().visibleChannelUnread(), 0);
  EXPECT_EQ(ui_task.core().dmUnreadTotal(), 0);
  EXPECT_EQ(ui_task.core().roomUnread(), 0);

  // Incoming on the allowed Family channel arrives and increments unread.
  const int hist_fam_before = ui_task.core().history.histCountForChannel(1);
  family.say("Mom", "dinner is ready");
  pass(500);
  EXPECT_EQ(ui_task.core().history.histCountForChannel(1), hist_fam_before + 1);
  EXPECT_EQ(ui_task.core().visibleChannelUnread(), 1);

  // UI entrypoints: disabled channels / DM / Room stay on Home; Family opens Messages.
  ASSERT_EQ(cli("open home"), "OK");
  pass(200);
  ui_task.openChannelHistory(0);
  pass(150);
  EXPECT_NE(screen(), "messages");
  ui_task.openChannelHistory(2);
  pass(150);
  EXPECT_NE(screen(), "messages");
  ui_task.openContactDM(alice_ci);
  pass(150);
  EXPECT_NE(screen(), "messages");
  ContactInfo lounge_ci;
  ASSERT_TRUE(MessageHistory::contactByPrefix(lounge.key(), lounge_ci));
  ui_task.openRoomServer(lounge_ci);
  pass(150);
  EXPECT_NE(screen(), "messages");

  ui_task.openChannelHistory(1);
  pass(200);
  EXPECT_EQ(screen(), "messages");

  // Clean up test channels & contacts.
  family.remove();
  other.remove();
  alice.remove();
  lounge.remove();
}

TEST_F(KidModeFirmware, SettingsAndToolsAreReadOnlyAndLockWakesWithoutPin) {
  FakeChannel family(1, "Family", 0x55);
  family.setUp();
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ASSERT_TRUE(ui_task.kidModeActive());

  // Snapshot /prefs.json before trying edits across Settings and Tools.
  the_mesh.savePrefs();
  pass(200);
  const std::string prefs_before = readFile("/prefs.json");
  const bool bt_before = ui_task.isBluetoothEnabled();

  // Browse Settings (unfold Display, try mutating Brightness/Auto-off/Lock/etc.).
  ASSERT_EQ(cli("open settings"), "OK");
  key("enter");   // unfold Display
  for (int i = 0; i < 6; i++) {
    key("down");
    key("right");
    key("left");
  }
  key("cancel");   // return to Home (triggers savePrefsIfDirty if anything dirtied)

  // Try mutating actions in Tools & UITask shortcuts.
  ui_task.pickAdminTarget();
  ui_task.quickShareMyLocation();
  ui_task.startSos();
  ui_task.onBackHeld();
  pass(200);

  EXPECT_EQ(ui_task.isBluetoothEnabled(), bt_before);
  EXPECT_EQ(readFile("/prefs.json"), prefs_before);

  // Pocket lock works, locked Kid-mode alerts redraw cleanly after expiry before
  // sleeping (never sticking on e-ink panels), and pocket unlock needs no PIN.
  ui_task.lockScreen();
  pass(2300, 200);   // 2 s lockscreen preview blanks display
  EXPECT_TRUE(ui_task.isLocked());
  ASSERT_FALSE(ui_task.getDisplay()->isOn());
  key("enter");      // wakes locked screen for 5 s (_lock_wake_until)
  ASSERT_TRUE(ui_task.isLocked());
  ASSERT_TRUE(ui_task.getDisplay()->isOn());
  pass(3800, 200);
  ASSERT_TRUE(ui_task.getDisplay()->isOn());
  ui_task.onBackHeld();   // triggers showKidLocked() (1500 ms) near end of 5 s wake window
  pass(100);
  EXPECT_TRUE(shows("Kid mode"));
  EXPECT_TRUE(ui_task.getDisplay()->isOn());
  pass(1700, 100);        // past original 5 s wake AND past 1500 ms alert expiry
  EXPECT_TRUE(ui_task.getDisplay()->isOn());
  EXPECT_FALSE(shows("Kid mode"));
  pass(2000, 100);        // settles and sleeps cleanly after post-expiry redraw
  EXPECT_FALSE(ui_task.getDisplay()->isOn());
  ui_task.toggleLock();
  pass(150);
  EXPECT_FALSE(ui_task.isLocked());

  // Deleting the assigned kid channel fails closed (never falls back to channel 0).
  EXPECT_TRUE(chanctl::remove(1));
  pass(150);
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_EQ(ui_task.kidAllowedChannel(), (uint8_t)NodePrefs::NO_CHANNEL);
  EXPECT_FALSE(ui_task.kidChannelAllowed(0));
  EXPECT_FALSE(ui_task.kidChannelAllowed(1));
  EXPECT_FALSE(ui_task.core().sendChannelText(0, "must stay blocked"));

  family.remove();
}

TEST_F(KidModeFirmware, PinTriesLockoutProtectsKidMode) {
  FakeChannel family(1, "Family", 0x66);
  family.setUp();
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ASSERT_TRUE(ui_task.kidModeActive());

  // Verify shared PinTries enforces 5-try / 30 s lockout.
  for (int i = 0; i < 4; i++) {
    EXPECT_FALSE(ui_task.pinTries().miss());
    EXPECT_FALSE(ui_task.pinTries().blocked());
  }
  EXPECT_TRUE(ui_task.pinTries().miss());
  EXPECT_TRUE(ui_task.pinTries().blocked());
  EXPECT_TRUE(ui_task.kidModeActive());

  pass(31000, 1000);
  EXPECT_FALSE(ui_task.pinTries().blocked());
  EXPECT_TRUE(screenlock::check(*ui_task.getNodePrefs(), "4321"));
  EXPECT_FALSE(screenlock::check(*ui_task.getNodePrefs(), "1111"));

  // Clearing the PIN via CLI automatically disables Kid Mode (and sets lock.kid=off),
  // so setting a regular PIN afterwards does not silently re-activate Kid Mode.
  ASSERT_EQ(cli("set lock.pin "), "OK");
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_EQ(get("lock.kid"), "off");
  ASSERT_EQ(cli("set lock.pin 5678"), "OK");
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_TRUE(ui_task.screenUnlockNeedsPin());

  family.remove();
}

TEST_F(KidModeFirmware, FuzzWalkEveryScreenPreservesPrefsAndBlocksLeaks) {
  pass(9000);   // past the 8 s boot window where held Enter enters CLI rescue
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();

  FakeNode alice(511, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode lounge(512, "Lounge");
  ASSERT_EQ(lounge.add(ADV_ROOM), RESP_OK);
  FakeNode hill(513, "Hill");
  ASSERT_EQ(hill.add(ADV_REPEATER), RESP_OK);
  cli("fakegps 50.0614,19.9372");
  pass(200);
  ui_task.addWaypoint(50061400, 19937200, "HomeWP");

  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.pin 839274"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ASSERT_TRUE(ui_task.kidModeActive());

  the_mesh.savePrefs();
  pass(300);
  sent();

  uint8_t fam_secret[16], fam_hash[32];
  memset(fam_secret, 0x33, sizeof(fam_secret));
  mesh::Utils::sha256(fam_hash, sizeof(fam_hash), fam_secret, sizeof(fam_secret));
  const uint8_t fam_h0 = fam_hash[0];

  const std::string prefs_before = readFile("/prefs.json");
  const int contacts_before = the_mesh.getNumContacts();
  const int wp_before = ui_task.waypoints().count();
  const bool bt_before = ui_task.isBluetoothEnabled();
  const bool gps_before = ui_task.getGPSState();
  const int pub_hist_before = ui_task.core().history.histCountForChannel(0);
  const int other_hist_before = ui_task.core().history.histCountForChannel(2);
  const int dm_hist_before = ui_task.core().history.dmHistCountForContact(alice.key());

  static const char* const SCREENS[] = {
    "home", "settings", "messages", "tools", "nearby", "dashboard", "auto-advert",
    "battery", "live-share", "locator", "trail", "compass", "repeater", "clock",
    "flashlight", "sos", "bot", "ringtone", "status"
  };
  static const char* const KEYS[] = {
    "down", "down", "up", "right", "right", "left", "enter", "enter", "cancel", "menu", "next", "prev", "select"
  };

  std::mt19937 rng(0x4B1D0001u);
  int msg_seq = 0;
  for (const char* scr : SCREENS) {
    ASSERT_EQ(cli("screen on"), "OK");
    ASSERT_EQ(cli(std::string("open ") + scr), "OK") << scr;
    pass(150);
    std::string trace = std::string(scr) + ":";
    for (int step = 0; step < 40; step++) {
      std::string k = KEYS[rng() % (sizeof(KEYS) / sizeof(KEYS[0]))];
      if (rng() % 8 == 0) k += " long";
      trace += " " + k;
      ASSERT_EQ(cli("key " + k), "OK") << trace;
      pass(120, 40);
      if (step == 10) other.say("Bob", "blocked " + std::to_string(++msg_seq));
      if (step == 20) alice.dm("blocked dm " + std::to_string(++msg_seq));
      if (step == 30) lounge.post(alice.key(), "blocked room " + std::to_string(++msg_seq));
      if (step == 35) family.say("Mom", "allowed " + std::to_string(++msg_seq));
    }
    // Leave screen cleanly so any accidental _dirty flag would also flush.
    cli("key cancel");
    cli("key cancel");
    pass(200);
    the_mesh.savePrefs();
    pass(50);

    EXPECT_TRUE(ui_task.kidModeActive()) << trace;
    EXPECT_EQ(readFile("/prefs.json"), prefs_before) << trace;
    EXPECT_EQ(the_mesh.getNumContacts(), contacts_before) << trace;
    EXPECT_EQ(ui_task.waypoints().count(), wp_before) << trace;
    EXPECT_EQ(ui_task.isBluetoothEnabled(), bt_before) << trace;
    EXPECT_EQ(ui_task.getGPSState(), gps_before) << trace;
    EXPECT_TRUE(chanctl::exists(0) && chanctl::exists(1) && chanctl::exists(2)) << trace;
    EXPECT_FALSE(chanctl::exists(3)) << trace;
    EXPECT_TRUE(ui_task.core().sos.idle()) << trace;
    EXPECT_FALSE(ui_task.trail().isActive()) << trace;
    EXPECT_EQ(ui_task.core().history.histCountForChannel(0), pub_hist_before) << trace;
    EXPECT_EQ(ui_task.core().history.histCountForChannel(2), other_hist_before) << trace;
    EXPECT_EQ(ui_task.core().history.dmHistCountForContact(alice.key()), dm_hist_before) << trace;
    EXPECT_EQ(ui_task.core().dmUnreadTotal(), 0) << trace;
    EXPECT_EQ(ui_task.core().roomUnread(), 0) << trace;

    for (const Frame& raw : sent()) {
      mesh::Packet p;
      ASSERT_TRUE(p.readFrom(raw.data(), (uint8_t)raw.size())) << trace;
      // Low-level BaseChatMesh link ACKs for injected DMs are unaffected by UI Kid Mode.
      if (p.getPayloadType() == PAYLOAD_TYPE_ACK) continue;
      EXPECT_EQ(p.getPayloadType(), PAYLOAD_TYPE_GRP_TXT) << "non-group packet sent on " << trace;
      EXPECT_EQ(p.payload[0], fam_h0) << "packet sent to non-family channel on " << trace;
    }
  }

  cli("fakegps off");
  while (ui_task.waypoints().count() > 0) ui_task.waypoints().remove(0);
  ui_task.saveWaypoints();
  family.remove();
  other.remove();
  alice.remove();
  lounge.remove();
  hill.remove();
}

TEST_F(KidModeFirmware, SettingsUiChannelPickOneStepPinSetupAndPinUnlock) {
  FakeChannel family(1, "Family", 0x33);
  family.setUp();

  // Compute exact 1-based row index of auto_lock in Settings > Display
  // (LOCK_PIN is +1, KID_MODE is +2, KID_CHANNEL is +3).
  int lock_row = 0;
  for (int k = 0; k < settings::COUNT; k++) {
    const uint8_t sec = settings::ALL[k].section;
    if ((sec != settings::SEC_DISPLAY && sec != settings::SEC_TIME) || !settings::shown(settings::ALL[k])) continue;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, tz_offset_min)) lock_row++;
    lock_row++;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, auto_lock)) break;
  }
  ASSERT_GT(lock_row, 0);

  // Open Settings > Display, unfold it, move to KID_MODE (+2).
  ASSERT_EQ(cli("open settings"), "OK");
  pass(200);
  key("enter");               // unfold Display
  key("down", lock_row + 2);  // KID_MODE

  // No PIN and no Kid channel -> refuses cleanly without opening PIN pad.
  key("enter");
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_FALSE(ui_task.keyboard().isVisible());

  // Step down to KID_CHANNEL (+3) and cycle None -> Public (0) -> Family (1).
  key("down");
  key("right");
  EXPECT_EQ(ui_task.getNodePrefs()->kid_channel_idx, 0);
  key("right");
  EXPECT_EQ(ui_task.getNodePrefs()->kid_channel_idx, 1);
  // Step left and back right to test both directions of stepKidChannel().
  key("left");
  EXPECT_EQ(ui_task.getNodePrefs()->kid_channel_idx, 0);
  key("right");
  EXPECT_EQ(ui_task.getNodePrefs()->kid_channel_idx, 1);

  // Back up to KID_MODE: no PIN yet + Family selected -> one-step PIN setup!
  key("up");
  key("enter");
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  // Too short (< 4 digits) stays open.
  typeText("12");
  submitText();
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  // Mismatch resets and stays open.
  typeText("34");   // now "1234"
  submitText();
  typeText("9999");
  submitText();
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  // Matching 4-digit PIN sets PIN and enables Kid mode immediately.
  typeText("4321");
  submitText();
  typeText("4321");
  submitText();
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_EQ(get("lock.kid"), "on");
  EXPECT_EQ(get("lock.kid.channel"), "Family");

  // While active, trying to change KID_CHANNEL is blocked.
  key("down");
  key("right");
  EXPECT_EQ(ui_task.getNodePrefs()->kid_channel_idx, 1);

  // Up to KID_MODE: Enter opens masked PIN verify; wrong PIN updates prompt and clears buf.
  key("up");
  key("enter");
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  EXPECT_TRUE(ui_task.keyboard().pin_kb_mask_enabled);
  typeText("1111");
  submitText();
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  EXPECT_TRUE(ui_task.keyboard().pin_kb_mask_enabled);
  ASSERT_NE(ui_task.keyboard().prompt, nullptr);
  EXPECT_NE(std::string(ui_task.keyboard().prompt).find("4"), std::string::npos);
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');
  for (int i = 1; i < 5; i++) {
    typeText("1111");
    submitText();
  }
  EXPECT_TRUE(ui_task.pinTries().blocked());
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_TRUE(ui_task.kidModeActive());

  // Pressing Enter while blocked refuses to open PIN pad.
  key("enter");
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_TRUE(ui_task.kidModeActive());

  // After 30 s pause, wake display (auto-off blanked it) and unlock with right PIN.
  pass(31000, 1000);
  ASSERT_EQ(cli("screen on"), "OK");
  key("enter");
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  typeText("4321");
  submitText();
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_EQ(get("lock.kid"), "off");

  // Step up to LOCK_PIN: Enter clears PIN, verify CLI refuses set lock.kid on
  // without a PIN, then force stale kid_mode=1 in memory and verify regular
  // LOCK_PIN UI setup clears kid_mode.
  key("up");
  key("enter");
  EXPECT_FALSE(ui_task.passwordLockEnabled());
  EXPECT_EQ(cli("set lock.kid on"), "Error, set Screen PIN first");
  ui_task.getNodePrefs()->kid_mode = 1;
  EXPECT_FALSE(ui_task.kidModeActive());
  key("enter");
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  typeText("5678");
  submitText();
  typeText("5678");
  submitText();
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_EQ(get("lock.kid"), "off");
  EXPECT_TRUE(ui_task.screenUnlockNeedsPin());

  family.remove();
}

TEST_F(KidModeFirmware, SecurityAndUxRegressions) {
  pass(9000);
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();

  FakeNode alice(521, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode lounge(522, "Lounge");
  ASSERT_EQ(lounge.add(ADV_ROOM), RESP_OK);
  cli("fakegps 50.0614,19.9372");
  pass(200);

  // Enable DM + channel bot on Public (slot 0) and track_shared_loc + SOS RX before Kid Mode.
  ASSERT_EQ(cli("set bot.dm on"), "OK");
  ASSERT_EQ(cli("set bot.dm.trigger *"), "OK");
  ASSERT_EQ(cli("set bot.dm.reply botdm"), "OK");
  ASSERT_EQ(cli("set bot.dm.commands on"), "OK");
  ASSERT_EQ(cli("set bot.ch1 on"), "OK");
  ASSERT_EQ(cli("set bot.ch1.channel Public"), "OK");
  ASSERT_EQ(cli("set bot.ch1.trigger *"), "OK");
  ASSERT_EQ(cli("set bot.ch1.reply botpub"), "OK");
  ASSERT_EQ(cli("set share.others on"), "OK");
  ASSERT_EQ(cli("set sos.receive Everyone"), "OK");

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ASSERT_TRUE(ui_task.kidModeActive());
  sent();

  // 1. Incoming [SOS] and [LOC] on blocked DM, Room, and non-allowed channel must
  //    NOT ring SOS alarm, populate LiveTrack, pulse status LED, or fire bot replies.
  alice.dm("[SOS] help me");
  alice.dm("[LOC]50.100000,19.900000");
  alice.dm("!ping");
  lounge.post(alice.key(), "[SOS] room sos");
  other.say("Bob", "[SOS] 50.200000,19.800000");
  other.say("Bob", "[LOC]50.200000,19.800000");
  pass(600, 100);
  EXPECT_FALSE(ui_task.core().clock.isRinging());
  EXPECT_EQ(ui_task.liveTrack().active((uint32_t)deviceTime()), 0);
  EXPECT_EQ(ui_task.core().msgCount(), 0);
  for (const Frame& raw : sent()) {
    mesh::Packet p;
    ASSERT_TRUE(p.readFrom(raw.data(), (uint8_t)raw.size()));
    EXPECT_EQ(p.getPayloadType(), PAYLOAD_TYPE_ACK) << "unexpected bot/background TX in Kid mode";
  }

  // 2. LiveShareEngine::send() refuses blocked DM and non-allowed channel targets.
  ASSERT_EQ(cli("set share.to Public"), "OK");
  EXPECT_FALSE(ui_task.sendLocationShare(50061400, 19937200));
  ASSERT_EQ(cli("set share.to Alice"), "OK");
  EXPECT_FALSE(ui_task.sendLocationShare(50061400, 19937200));

  // 3. ch_fav_only still includes the non-favourited Kid channel in chanctl::order().
  ASSERT_EQ(cli("set chats.channels Favourites"), "OK");
  uint8_t ordered[MAX_GROUP_CHANNELS];
  const int n_ord = chanctl::order(ui_task.getNodePrefs(), ui_task.core().history, ordered, true);
  bool found_kid = false;
  for (int i = 0; i < n_ord; i++) if (ordered[i] == 1) found_kid = true;
  EXPECT_TRUE(found_kid);
  ASSERT_EQ(cli("set chats.channels All"), "OK");

  // 4. ClockTools Timer & Stopwatch stay blocked in Kid mode.
  ASSERT_EQ(cli("open clock"), "OK");
  pass(100);
  key("down");   // Timer
  key("enter");
  key("up");
  key("enter");
  EXPECT_FALSE(ui_task.isTimerRunning());

  // 5. CLI channel reassignment while viewing Family evicts back to Home, and
  //    overwriting the active Kid channel slot with a different secret fails closed & evicts.
  ui_task.openChannelHistory(1);
  pass(100);
  EXPECT_TRUE(ui_task.isViewingChannel(1));
  ASSERT_EQ(cli("set lock.kid.channel Other"), "OK");
  pass(100);
  EXPECT_FALSE(ui_task.isViewingChannel(1));
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  pass(100);
  ui_task.openChannelHistory(1);
  pass(100);
  EXPECT_TRUE(ui_task.isViewingChannel(1));

  ChannelDetails swapped;
  memset(&swapped, 0, sizeof(swapped));
  strcpy(swapped.name, "Swapped");
  memset(swapped.channel.secret, 0x99, 16);
  ASSERT_TRUE(the_mesh.setChannelLocal(1, swapped));
  EXPECT_FALSE(ui_task.isViewingChannel(1));
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_EQ(ui_task.kidAllowedChannel(), (uint8_t)NodePrefs::NO_CHANNEL);
  EXPECT_FALSE(ui_task.kidChannelAllowed(1));

  // Named zero-secret channel is cleared to empty and rejected by chanctl::exists().
  ChannelDetails ghost;
  memset(&ghost, 0, sizeof(ghost));
  strcpy(ghost.name, "Ghost");
  ASSERT_TRUE(the_mesh.setChannelLocal(2, ghost));
  EXPECT_FALSE(chanctl::exists(2));

  // Clean up.
  ASSERT_EQ(cli("set bot.dm off"), "OK");
  ASSERT_EQ(cli("set bot.dm.commands off"), "OK");
  ASSERT_EQ(cli("set bot.ch1 off"), "OK");
  ASSERT_EQ(cli("set share.others off"), "OK");
  ASSERT_EQ(cli("set sos.receive Known"), "OK");
  cli("fakegps off");
  family.remove();
  other.remove();
  alice.remove();
  lounge.remove();
}

TEST_F(KidModeFirmware, SecurityAndLifecycleRegressions) {
  pass(9000);
  FakeChannel family(1, "Family", 0x33);
  family.setUp();
  FakeNode alice(531, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  cli("fakegps 50.0614,19.9372");
  pass(200);

  // 1. Active SOS & LiveTrack pins are aborted/cleared immediately on entering Kid mode,
  //    with zero SOS beacons or texts transmitted afterwards.
  ui_task.liveTrack().update(alice.key(), "Alice", 50100000, 19900000, deviceTime(), true, true);
  EXPECT_GT(ui_task.liveTrack().active((uint32_t)deviceTime()), 0);
  ui_task.core().startSos();
  EXPECT_FALSE(ui_task.core().sos.idle());

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  sent();
  pass(6000, 200);
  EXPECT_TRUE(ui_task.core().sos.idle());
  EXPECT_EQ(ui_task.liveTrack().active((uint32_t)deviceTime()), 0);
  EXPECT_TRUE(sent().empty());

  // 2. Idle auto_lock while entering Kid-mode unlock PIN cleanly aborts PIN entry
  //    and clears buffers (no plaintext PIN leak or corrupted keyboard on wake),
  //    while idle auto_lock while composing in the allowed Family channel preserves draft.
  int lock_row = 0;
  for (int k = 0; k < settings::COUNT; k++) {
    const uint8_t sec = settings::ALL[k].section;
    if ((sec != settings::SEC_DISPLAY && sec != settings::SEC_TIME) || !settings::shown(settings::ALL[k])) continue;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, tz_offset_min)) lock_row++;
    lock_row++;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, auto_lock)) break;
  }
  ASSERT_GT(lock_row, 0);
  ASSERT_EQ(cli("set display.off 5 s"), "OK");
  ASSERT_EQ(cli("set lock on"), "OK");
  ASSERT_EQ(cli("screen on"), "OK");
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");   // unfold Display
  key("down", lock_row + 2);   // KID_MODE
  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  EXPECT_TRUE(ui_task.keyboard().isPin());
  typeText("43");
  // Trigger idle auto_lock (5s + margin).
  pass(7000, 500);
  EXPECT_TRUE(ui_task.isLocked());
  // Wake from pocket lock (no parent PIN needed in Kid mode): PIN entry was aborted & zeroed.
  ui_task.toggleLock();
  pass(150);
  EXPECT_FALSE(ui_task.isLocked());
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');

  // Now open Family channel composer, type a draft, idle-lock, wake -> draft is preserved!
  ui_task.openChannelHistory(1);
  pass(150);
  key("enter");   // open MSG_PICK ("Type message" at row 0)
  key("enter");   // open composer keyboard
  pass(100);
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  typeText("hello");
  pass(7000, 500);
  EXPECT_TRUE(ui_task.isLocked());
  ui_task.toggleLock();
  pass(150);
  EXPECT_FALSE(ui_task.isLocked());
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  EXPECT_STREQ(ui_task.keyboard().buf, "hello");
  key("cancel");
  pass(100);

  // 3. Corrupted secret hash fails closed even if slot 1 still exists.
  const uint32_t saved_hash = ui_task.getNodePrefs()->kid_channel_hash;
  ui_task.getNodePrefs()->kid_channel_hash ^= 0x12345678u;
  EXPECT_EQ(ui_task.kidAllowedChannel(), (uint8_t)NodePrefs::NO_CHANNEL);
  EXPECT_FALSE(ui_task.kidChannelAllowed(1));
  ui_task.getNodePrefs()->kid_channel_hash = saved_hash;
  EXPECT_EQ(ui_task.kidAllowedChannel(), 1);

  // 4. Removing the Kid channel while _verify_kid_pin is open cleanly aborts prompt and zeroes buffer.
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");
  key("down", lock_row + 2);
  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  typeText("43");
  family.remove();
  pass(150);
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');

  // Re-create Family, re-select as Kid channel, and verify CardKB Compact Enter submits PIN.
  family.setUp();
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
#if UI_EXT_KEYBOARD
  ui_task.getNodePrefs()->keyboard_cardkb_compact = 1;
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");
  key("down", lock_row + 2);
  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  EXPECT_TRUE(ui_task.keyboard().isPin());
  ASSERT_EQ(cli("cardkb 343332310d"), "OK");   // "4321\r" submits PIN instead of typing '1'
  pass(200);
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  ui_task.getNodePrefs()->keyboard_cardkb_compact = 0;
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
#endif

  // 5. CLI turning Kid mode off while _verify_kid_pin is open cleanly aborts prompt.
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");
  key("down", lock_row + 2);
  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_FALSE(ui_task.keyboard().isVisible());

  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set display.off 15 s"), "OK");
  cli("fakegps off");
  family.remove();
  alice.remove();
}

TEST_F(KidModeFirmware, StructuralTeardownAndPinRegressions) {
  pass(9000);
  FakeChannel family(1, "Family", 0x33);
  family.setUp();
  FakeNode hill(541, "HillRep");
  ASSERT_EQ(hill.add(ADV_REPEATER), RESP_OK);

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");

  // 1. Synchronous teardown on Kid mode activation: invoke handleCliCommand()
  //    directly so assertions run strictly BEFORE ui_task.loop() ticks.
  ASSERT_TRUE(ui_task.core().route.open(hill.key()));
  ASSERT_TRUE(ui_task.core().route.discover(3));
  ui_task.core().neighbours.ask(hill.key());
  ui_task.core().clock.ringSos("SOS: Alice");
  UiEvent& blocked_ev = ui_task.core().events.push(UiEventType::MessageArrived, "Blocked");
  blocked_ev.kind = UIEventType::channelMessage;
  blocked_ev.idx = 0;

  char rep[96] = "";
  ASSERT_TRUE(the_mesh.handleCliCommand("set lock.kid on", rep, sizeof(rep)));
  EXPECT_STREQ(rep, "OK");
  // Strictly pre-loop synchronous assertions:
  EXPECT_FALSE(ui_task.core().route.discovering());
  EXPECT_EQ(ui_task.core().neighbours.state(), Neighbours::IDLE);
  EXPECT_FALSE(ui_task.core().clock.isSosRinging());
  EXPECT_FALSE(ui_task.core().route.trace());
  EXPECT_FALSE(ui_task.core().route.discover(1));
  EXPECT_FALSE(ui_task.core().route.save());
  EXPECT_EQ(ui_task.core().ping.start(hill.key()), PingEngine::SEND_FAILED);
  pass(200);
  EXPECT_FALSE(ui_task.core().clock.isSosRinging());
  EXPECT_FALSE(ui_task.alertShowing());

  // Compute exact auto_lock row index in Settings > Display.
  int lock_row = 0;
  for (int k = 0; k < settings::COUNT; k++) {
    const uint8_t sec = settings::ALL[k].section;
    if ((sec != settings::SEC_DISPLAY && sec != settings::SEC_TIME) || !settings::shown(settings::ALL[k])) continue;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, tz_offset_min)) lock_row++;
    lock_row++;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, auto_lock)) break;
  }
  ASSERT_GT(lock_row, 0);

  // 2. Display auto-off with auto_lock == 0 cancels & zeroes active Settings PIN entry.
  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set display.off 5 s"), "OK");
  ASSERT_EQ(cli("screen on"), "OK");
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");
  key("down", lock_row + 2);   // KID_MODE
  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  typeText("43");
  pass(7000, 500);
  ASSERT_EQ(cli("screen on"), "OK");
  pass(100);
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');

  // 3. Leaving SettingsScreen via setCurrScreen cancels & zeroes PIN entry centrally.
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");
  key("down", lock_row + 2);
  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  typeText("43");
  ASSERT_EQ(cli("open home"), "OK");
  pass(100);
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');

  // 4. CardKB Compact PIN pad dequeue-time disambiguation:
  //    (a) double Enter at (0,0) on empty prompt enters "11" without submitting;
  //    (b) physical digit '4' followed by burst DOWN, UP, ENTER appends '1' ("41")
  //        rather than submitting "4".
#if UI_EXT_KEYBOARD
  ui_task.getNodePrefs()->keyboard_cardkb_compact = 1;
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");
  key("down", lock_row + 2);
  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  char cmd[32];
  snprintf(cmd, sizeof(cmd), "cardkb %02x%02x",
           (unsigned)(uint8_t)KEY_ENTER, (unsigned)(uint8_t)KEY_ENTER);
  ASSERT_EQ(cli(cmd), "OK");
  pass(150);
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  EXPECT_STREQ(ui_task.keyboard().buf, "11");
  key("cancel");
  pass(100);

  key("enter");
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  ASSERT_EQ(cli("cardkb 34"), "OK");   // physical '4' -> pin_typed = true
  pass(100);
  snprintf(cmd, sizeof(cmd), "cardkb %02x%02x%02x",
           (unsigned)(uint8_t)KEY_DOWN, (unsigned)(uint8_t)KEY_UP, (unsigned)(uint8_t)KEY_ENTER);
  ASSERT_EQ(cli(cmd), "OK");           // burst arrows clear pin_typed before Enter
  pass(150);
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_TRUE(ui_task.keyboard().isVisible());
  EXPECT_STREQ(ui_task.keyboard().buf, "41");
  key("cancel");
  pass(100);
  ui_task.getNodePrefs()->keyboard_cardkb_compact = 0;
#endif

  ASSERT_EQ(cli("set display.off 15 s"), "OK");
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  hill.remove();
  family.remove();
}

TEST_F(KidModeFirmware, TransitionEdgeStateMachineFuzz) {
  pass(9000);
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(551, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode hill(552, "HillRep");
  ASSERT_EQ(hill.add(ADV_REPEATER), RESP_OK);
  cli("fakegps 50.0614,19.9372");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  pass(150);

  uint8_t fam_secret[16], fam_hash[32], oth_secret[16], oth_hash[32];
  memset(fam_secret, 0x33, sizeof(fam_secret));
  memset(oth_secret, 0x44, sizeof(oth_secret));
  mesh::Utils::sha256(fam_hash, sizeof(fam_hash), fam_secret, sizeof(fam_secret));
  mesh::Utils::sha256(oth_hash, sizeof(oth_hash), oth_secret, sizeof(oth_secret));

  std::mt19937 rng(0x4B1D0004u);
  for (int iter = 0; iter < 30; iter++) {
    // Interleave mid-flight engines/overlays with Kid mode ON/OFF, channel swaps, and removals.
    const uint32_t act = rng() % 9;
    if (act == 0 && !ui_task.kidModeActive()) {
      ui_task.core().startSos();
    } else if (act == 1) {
      ui_task.core().clock.ringSos("SOS: Alice");
    } else if (act == 2 && !ui_task.kidModeActive()) {
      ui_task.core().route.open(hill.key());
      ui_task.core().route.discover(2);
      ui_task.core().neighbours.ask(hill.key());
    } else if (act == 3) {
      ui_task.liveTrack().update(alice.key(), "Alice", 50100000, 19900000, deviceTime(), true, true);
    } else if (act == 4) {
      ui_task.toggleLock();
    } else if (act == 5) {
      if (ui_task.kidModeActive()) {
        ASSERT_EQ(cli("set lock.kid off"), "OK");
      } else {
        if (!chanctl::exists(1)) family.setUp();
        if (!ui_task.core().kidChannelExists()) ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
        ASSERT_EQ(cli("set lock.kid on"), "OK");
      }
    } else if (act == 6) {
      if (!chanctl::exists(1)) family.setUp();
      if (!chanctl::exists(2)) other.setUp();
      const char* target = ui_task.getNodePrefs()->kid_channel_idx == 1 ? "Other" : "Family";
      ASSERT_EQ(cli(std::string("set lock.kid.channel ") + target), "OK");
      if (ui_task.kidModeActive()) {
        // Reassigning Kid channel while active must synchronously clear SOS ring and LiveTrack.
        EXPECT_FALSE(ui_task.core().clock.isSosRinging()) << "iter=" << iter;
        EXPECT_EQ(ui_task.liveTrack().active((uint32_t)deviceTime()), 0) << "iter=" << iter;
      }
    } else if (act == 7) {
      const bool removed_kid_ch = ui_task.kidModeActive() && ui_task.getNodePrefs()->kid_channel_idx == 1;
      family.remove();
      pass(50);
      if (ui_task.kidModeActive() && ui_task.getNodePrefs()->kid_channel_idx == NodePrefs::NO_CHANNEL) {
        EXPECT_EQ(ui_task.kidAllowedChannel(), (uint8_t)NodePrefs::NO_CHANNEL) << "iter=" << iter;
      }
      if (removed_kid_ch) {
        EXPECT_FALSE(ui_task.core().clock.isSosRinging()) << "iter=" << iter;
        EXPECT_EQ(ui_task.liveTrack().active((uint32_t)deviceTime()), 0) << "iter=" << iter;
      }
      family.setUp();
      if (!ui_task.kidModeActive()) ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
    } else {
      const bool was_kid = ui_task.kidModeActive();
      char rep[96] = "";
      if (!chanctl::exists(1)) family.setUp();
      if (!ui_task.core().kidChannelExists()) ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
      ASSERT_TRUE(the_mesh.handleCliCommand("set lock.kid on", rep, sizeof(rep)));
      EXPECT_STREQ(rep, "OK") << "iter=" << iter;
      if (!was_kid) {
        EXPECT_TRUE(ui_task.core().sos.idle()) << "iter=" << iter;
        EXPECT_FALSE(ui_task.core().route.discovering()) << "iter=" << iter;
        EXPECT_EQ(ui_task.core().neighbours.state(), Neighbours::IDLE) << "iter=" << iter;
        EXPECT_FALSE(ui_task.core().clock.isSosRinging()) << "iter=" << iter;
        EXPECT_EQ(ui_task.liveTrack().active((uint32_t)deviceTime()), 0) << "iter=" << iter;
      }
    }

    sent();
    pass(120, 40);
    if (ui_task.kidModeActive()) {
      const uint8_t allowed = ui_task.kidAllowedChannel();
      const uint8_t allow_h0 = allowed == 1 ? fam_hash[0] : (allowed == 2 ? oth_hash[0] : 0xFF);
      for (const Frame& raw : sent()) {
        mesh::Packet p;
        ASSERT_TRUE(p.readFrom(raw.data(), (uint8_t)raw.size())) << "iter=" << iter;
        if (p.getPayloadType() == PAYLOAD_TYPE_ACK) continue;
        EXPECT_EQ(p.getPayloadType(), PAYLOAD_TYPE_GRP_TXT) << "iter=" << iter;
        EXPECT_EQ(p.payload[0], allow_h0) << "iter=" << iter;
      }
    }
  }

  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  if (ui_task.isLocked()) ui_task.toggleLock();
  EXPECT_FALSE(ui_task.isLocked());
  if (!ui_task.core().sos.idle()) ui_task.core().stopSos();
  ui_task.core().clock.endRing();
  pass(150);
  cli("fakegps off");
  hill.remove();
  alice.remove();
  other.remove();
  family.remove();
}

TEST_F(KidModeFirmware, CoreAndHardwareInvariants) {
  pass(9000);
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(561, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  pass(150);

  // 1. Enabling Kid mode cancels DM resends without prematurely writing ACK_FAIL,
  //    so a genuine LoRa ACK for an already-transmitted DM still marks ACK_OK;
  //    and an un-ACKed DM transitions to ACK_FAIL at deadline with zero TX.
  ContactInfo alice_ci;
  ASSERT_TRUE(MessageHistory::contactByPrefix(alice.key(), alice_ci));
  ASSERT_TRUE(ui_task.core().sendDirectText(alice_ci, "in flight before kid"));
  int pos = ui_task.core().history.dmHistEntryForContact(alice.key(), 0);
  ASSERT_GE(pos, 0);
  const uint32_t tag = ui_task.core().history.dmAtPos(pos).ack_tag;
  ASSERT_NE(tag, 0u);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_EQ(ui_task.core().history.dmAtPos(pos).resends_left, 0);
  EXPECT_EQ(ui_task.core().history.dmAtPos(pos).ack_status, ACK_PENDING);
  ui_task.core().onACKRecv(tag);
  EXPECT_EQ(ui_task.core().history.dmAtPos(pos).ack_status, ACK_OK);
  ASSERT_EQ(cli("set lock.kid off"), "OK");

  ASSERT_TRUE(ui_task.core().sendDirectText(alice_ci, "unacked before kid"));
  int pos2 = ui_task.core().history.dmHistEntryForContact(alice.key(), 0);
  ASSERT_GE(pos2, 0);
  pass(1500, 50);   // let the initial pre-Kid-mode attempt transmit before draining sent()
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  sent();
  // Advance past ack_deadline_ms: tickDmResends(false) finalizes ACK_FAIL with 0 TX.
  const uint32_t dl = ui_task.core().history.dmAtPos(pos2).ack_deadline_ms;
  const uint32_t wait_ms = (int32_t)(dl - millis()) > 0 ? (uint32_t)(dl - millis()) + 200 : 200;
  pass(wait_ms, 100);
  EXPECT_EQ(ui_task.core().history.dmAtPos(pos2).ack_status, ACK_FAIL);
  EXPECT_TRUE(sent().empty());
  ASSERT_EQ(cli("set lock.kid off"), "OK");

  // 2. SosAlarm quiet-suppression slots are cleared on Kid mode activation so a
  //    pre-Kid-mode silenced sender still rings on the allowed channel.
  ASSERT_EQ(cli("set sos.receive Everyone"), "OK");
  ui_task.core().sos_alarm.rang("Alice");
  ui_task.core().sos_alarm.answered(millis());
  EXPECT_FALSE(ui_task.core().sos_alarm.shouldRing("Alice", millis()));
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_TRUE(ui_task.core().sos_alarm.shouldRing("Alice", millis()));

  // 3. PacketFlow is cleared on Kid mode activation and ignores blocked DM /
  //    blocked-channel packets while still recording allowed-channel traffic.
  cli("fakegps 50.0614,19.9372");
  ASSERT_EQ(cli("set map.flow on"), "OK");
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  alice.dm("pre-kid flow");
  pass(200);
  EXPECT_GT(ui_task.core().flow.count(), 0);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_EQ(ui_task.core().flow.count(), 0);
  alice.dm("blocked dm flow");
  other.say("Alice", "blocked ch flow");
  pass(250);
  EXPECT_EQ(ui_task.core().flow.count(), 0);
  family.say("Alice", "allowed ch flow");
  pass(250);
  EXPECT_GT(ui_task.core().flow.count(), 0);
  cli("fakegps off");

  // 4. Read-only Settings > Home Pages browsing expands and renders all rows
  //    without mutating page_order_set; when Kid mode turns off, toggling row 10
  //    (Shutdown in DEFAULT_ORDER) toggles HPB_SHUTDOWN consistently.
  ui_task.getNodePrefs()->page_order_set = 0;
  const uint16_t mask_before = ui_task.getNodePrefs()->home_pages_mask;
  ui_task.gotoSettingsScreen();
  pass(150);
  key("down"); pass(50);   // Sound
  key("down"); pass(50);   // Home Pages
  key("enter"); pass(100); // expand Home Pages
  for (int i = 0; i < 10; i++) {
    key("down");
    pass(50);
  }
  EXPECT_EQ(ui_task.getNodePrefs()->page_order_set, 0);
  EXPECT_EQ(ui_task.getNodePrefs()->home_pages_mask, mask_before);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  key("enter"); pass(100); // toggle row 10 (Shutdown)
  const uint16_t eff_before = mask_before ? mask_before : NodePrefs::HP_ALL;
  EXPECT_EQ(ui_task.getNodePrefs()->home_pages_mask, (uint16_t)(eff_before ^ (1u << NodePrefs::HPB_SHUTDOWN)));
  ui_task.getNodePrefs()->home_pages_mask = mask_before;
  ui_task.getNodePrefs()->page_order_set = 0;
  the_mesh.savePrefs();

  ASSERT_EQ(cli("set map.flow off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(150);
  alice.remove();
  other.remove();
  family.remove();
}

TEST_F(KidModeFirmware, FreshBootCardKbAndFavOrderInvariants) {
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(571, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  pass(150);

  // 1. LiveShareEngine::isActive() and remainingSecs() return false / 0 while
  //    Kid mode blocks the configured Live Share target, and true / >0 otherwise.
  ASSERT_EQ(cli("set share.to Other"), "OK");
  ASSERT_EQ(cli("set share on"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.core().live_share.isActive());
  EXPECT_GT(ui_task.core().live_share.remainingSecs(), 0u);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_FALSE(ui_task.core().live_share.isActive());
  EXPECT_EQ(ui_task.core().live_share.remainingSecs(), 0u);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_TRUE(ui_task.core().live_share.isActive());
  EXPECT_GT(ui_task.core().live_share.remainingSecs(), 0u);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share off"), "OK");
  ASSERT_EQ(cli("set share.to Public"), "OK");

  // 2. chanctl::order() neutralizes blocked-channel favourite & recency sorting
  //    while Kid mode is active.
  ASSERT_EQ(cli("set contacts.fav.first on"), "OK");
  ASSERT_EQ(cli("set contacts.channel.order Newest"), "OK");
  chanctl::setFavourite(ui_task.getNodePrefs(), 2, true);
  other.say("Alice", "recent blocked");
  pass(200);
  uint8_t ord_off[MAX_GROUP_CHANNELS];
  int n_off = chanctl::order(ui_task.getNodePrefs(), ui_task.core().history, ord_off, false);
  ASSERT_GE(n_off, 3);
  EXPECT_EQ(ord_off[0], 2);   // Kid OFF: favourited/recent Other floats first
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  uint8_t ord_on[MAX_GROUP_CHANNELS];
  int n_on = chanctl::order(ui_task.getNodePrefs(), ui_task.core().history, ord_on, false);
  ASSERT_GE(n_on, 3);
  EXPECT_EQ(ord_on[0], 0);    // Kid ON: Public (0), Family (1), Other (2) in neutral slot order
  EXPECT_EQ(ord_on[1], 1);
  EXPECT_EQ(ord_on[2], 2);
  // fav_only in Kid mode must NOT leak favourited blocked channels (shows only allowed Kid channel).
  uint8_t ord_fav[MAX_GROUP_CHANNELS];
  int n_fav = chanctl::order(ui_task.getNodePrefs(), ui_task.core().history, ord_fav, true);
  ASSERT_EQ(n_fav, 1);
  EXPECT_EQ(ord_fav[0], 1);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  chanctl::setFavourite(ui_task.getNodePrefs(), 2, false);
  ASSERT_EQ(cli("set contacts.channel.order Slots"), "OK");

  // 3. KeyboardWidget optional-empty PIN (BT PIN) submits empty on KEY_KB_PIN_ENTER
  //    before arrow navigation, and types grid digits after arrow navigation.
  KeyboardWidget& kb = ui_task.keyboard();
  kb.beginPin("", 6, false, "6 digits, or none", true);
  EXPECT_EQ(kb.handleInput(KEY_KB_PIN_ENTER), KeyboardWidget::DONE);
  EXPECT_STREQ(kb.buf, "");
  kb.beginPin("", 6, false, "6 digits, or none", true);
  EXPECT_EQ(kb.handleInput(KEY_DOWN), KeyboardWidget::NONE);
  EXPECT_EQ(kb.handleInput(KEY_KB_PIN_ENTER), KeyboardWidget::NONE);
  EXPECT_STREQ(kb.buf, "4");
  kb.beginPin("", 6, false, "6 digits, or none", true);
  EXPECT_EQ(kb.handleInput(KEY_DOWN), KeyboardWidget::NONE);
  EXPECT_EQ(kb.handleInput('1'), KeyboardWidget::NONE);
  EXPECT_EQ(kb.handleInput(0x08), KeyboardWidget::NONE);
  EXPECT_EQ(kb.handleInput(KEY_KB_PIN_ENTER), KeyboardWidget::DONE);
  EXPECT_STREQ(kb.buf, "");
#if defined(CARDKB_I2C)
  // Tab in Compact mode on a real 0-placeholder non-PIN screen (Settings > System > Name)
  // must not pop up the hidden (0,0) accent menu or an empty placeholder picker.
  ui_task.getNodePrefs()->keyboard_cardkb_compact = 1;
  ui_task.gotoSettingsScreen();
  pass(100);
  for (int i = 0; i < 4; i++) { key("down"); pass(40); }   // Display -> Sound -> Home Pages -> Radio -> System
  key("enter"); pass(80);   // expand System
  key("down"); pass(40);    // Device name
  key("enter"); pass(100);  // open 0-placeholder name keyboard
  ASSERT_TRUE(kb.isVisible());
  ASSERT_FALSE(kb.isPin());
  ASSERT_EQ(kb._ph_count, 0);
  ASSERT_EQ(cli("cardkb 09"), "OK");
  pass(150);
  EXPECT_FALSE(kb.accent_active);
  EXPECT_FALSE(kb._ph_menu.active);
  key("cancel"); pass(80);
  ui_task.gotoHomeScreen(); pass(80);
  ui_task.getNodePrefs()->keyboard_cardkb_compact = 0;
#endif
  kb.beginFrame();

  // 4. UiCore::onKidModeActivated() closes hop_route.
  ASSERT_TRUE(ui_task.core().hop_route.show("3f:a1", false, 0, 0, nullptr, nullptr));
  ASSERT_TRUE(ui_task.core().hop_route.active());
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_FALSE(ui_task.core().hop_route.active());

  // 5. visibleChannelUnreadOverflow() returns false once ring eviction drops
  //    the allowed channel's unread count back to 0 (no "0+" badge/pill).
  ui_task.core().history.setChUnread(1, 0);
  family.say("Bob", "evict me");
  pass(200);
  ASSERT_EQ(ui_task.core().history.chUnread(1), 1);
  for (int k = 0; k < MessageHistory::CH_HIST_MAX; k++) {
    char msg[24];
    snprintf(msg, sizeof(msg), "Flood: fill %d", k);
    ui_task.core().history.addChannelMsg(2, msg, true, (uint32_t)(1700001000 + k));
  }
  ASSERT_EQ(ui_task.core().history.chUnread(1), 0);
  ASSERT_TRUE(ui_task.core().history.chUnreadOverflow(1));
  EXPECT_EQ(ui_task.core().visibleChannelUnread(), 0);
  EXPECT_FALSE(ui_task.core().visibleChannelUnreadOverflow());
  EXPECT_FALSE(ui_task.core().visibleChannelUnreadOverflow(1));
  EXPECT_FALSE(ui_task.getAnyChannelUnreadOverflow());
  EXPECT_FALSE(ui_task.getChannelUnreadOverflow(1));
  ui_task.core().history.deleteChannelMsgs(2);
  ui_task.core().history.deleteChannelMsgs(1);

  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(150);
  alice.remove();
  other.remove();
  family.remove();
}

TEST_F(KidModeFirmware, PrivacyModelAndLiveShareRegressions) {
  pass(9000);
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(561, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode bob(562, "Bob");
  ASSERT_EQ(bob.add(ADV_CHAT), RESP_OK);
  FakeNode club(563, "ClubRoom");
  ASSERT_EQ(club.add(ADV_ROOM), RESP_OK);
  pass(150);

  // Give Alice an older advert timestamp than Bob, and star Alice + ClubRoom.
  ContactInfo* ci_alice = the_mesh.lookupContactByPubKey(alice.key(), PUB_KEY_SIZE);
  ContactInfo* ci_bob   = the_mesh.lookupContactByPubKey(bob.key(), PUB_KEY_SIZE);
  ASSERT_NE(ci_alice, nullptr);
  ASSERT_NE(ci_bob, nullptr);
  const uint32_t now_ts = rtc_clock.getCurrentTime();
  ci_alice->last_advert_timestamp = ci_alice->lastmod = now_ts > 200 ? now_ts - 200 : 100;
  ci_bob->last_advert_timestamp   = ci_bob->lastmod   = now_ts > 20  ? now_ts - 20  : 180;
  contactctl::setFavourite(alice.key(), true);
  contactctl::setFavourite(club.key(), true);

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set contacts.fav.first on"), "OK");

  NearbyModel m;
  m.bindModel(&ui_task.core(), ui_task.getNodePrefs());
  m.setSortMode(NearbyModel::SORT_TIME);

  // 1. Kid OFF baseline: F_FAV returns starred contacts; F_ALL sorts Alice (fav) above newer Bob.
  m.setFilter(NearbyModel::F_FAV);
  m.refreshStored();
  EXPECT_GE(m.count(), 2);
  m.setFilter(NearbyModel::F_ALL);
  m.refreshStored();
  int alice_off = -1, bob_off = -1;
  for (int i = 0; i < m.count(); i++) {
    if (strcmp(m.at(i).name, "Alice") == 0) { alice_off = i; EXPECT_TRUE(m.at(i).fav); }
    if (strcmp(m.at(i).name, "Bob") == 0)   { bob_off = i;   EXPECT_FALSE(m.at(i).fav); }
  }
  ASSERT_GE(alice_off, 0);
  ASSERT_GE(bob_off, 0);
  EXPECT_LT(alice_off, bob_off);

  // 2. Kid ON: F_FAV yields 0, e.fav is false on all entries, and Bob (newer) sorts above Alice.
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  m.setFilter(NearbyModel::F_FAV);
  m.refreshStored();
  EXPECT_EQ(m.count(), 0);
  m.setFilter(NearbyModel::F_ALL);
  m.refreshStored();
  int alice_on = -1, bob_on = -1;
  for (int i = 0; i < m.count(); i++) {
    EXPECT_FALSE(m.at(i).fav);
    if (strcmp(m.at(i).name, "Alice") == 0) alice_on = i;
    if (strcmp(m.at(i).name, "Bob") == 0)   bob_on = i;
  }
  ASSERT_GE(alice_on, 0);
  ASSERT_GE(bob_on, 0);
  EXPECT_LT(bob_on, alice_on);

  // 3. LiveShareScreen redacts blocked DM/channel target to "Disabled" while Kid mode is active.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Alice"), "OK");
  ui_task.gotoLiveShareScreen();
  pass(200);
  EXPECT_TRUE(shows("Alice"));

  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.gotoLiveShareScreen();
  pass(200);
  EXPECT_FALSE(shows("Alice"));
  EXPECT_TRUE(shows("Disabled"));

  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Other"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.gotoLiveShareScreen();
  pass(200);
  EXPECT_FALSE(shows("Other"));
  EXPECT_TRUE(shows("Disabled"));

  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.gotoLiveShareScreen();
  pass(200);
  EXPECT_TRUE(shows("Family"));

  // Clean up test state.
  ui_task.gotoHomeScreen();
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Public"), "OK");
  contactctl::setFavourite(alice.key(), false);
  contactctl::setFavourite(club.key(), false);
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(150);
  club.remove();
  bob.remove();
  alice.remove();
  other.remove();
  family.remove();
}

TEST_F(KidModeFirmware, UnlockLockoutAndFourButtonRegressions) {
  pass(9000);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);

  // 1. Lock-screen PIN submitted during _pin_tries lockout MUST zero _kb.buf
  //    immediately so waiting out lockout and pressing OK cannot auto-unlock.
  ASSERT_FALSE(ui_task.isLocked());
  ui_task.toggleLock();   // lock screen
  pass(150);
  ASSERT_TRUE(ui_task.isLocked());
  ui_task.toggleLock();   // open unlock PIN prompt
  pass(150);
  ASSERT_TRUE(ui_task.keyboard().isVisible());

  for (int i = 0; i < 5; i++) {
    typeText("9999");
    submitText();
    pass(100);
  }
  ASSERT_TRUE(ui_task.pinTries().blocked());
  ASSERT_TRUE(ui_task.isLocked());
  ASSERT_TRUE(ui_task.keyboard().isVisible());

  // Type real PIN while blocked and submit: buffer must be zeroed immediately.
  typeText("4321");
  submitText();
  pass(100);
  EXPECT_TRUE(ui_task.isLocked());
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');
  EXPECT_EQ(ui_task.keyboard().len, 0);

  // Wait past 30 s lockout while keeping the SAME unlock prompt & display alive;
  // submitting without re-typing must NOT unlock.
  for (int i = 0; i < 8; i++) {
    pass(4000, 500);
    ASSERT_EQ(cli("key select"), "OK");
    pass(50);
  }
  ASSERT_FALSE(ui_task.pinTries().blocked());
  ASSERT_TRUE(ui_task.isLocked());
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  submitText();
  pass(150);
  EXPECT_TRUE(ui_task.isLocked());

  // Clean unlock and restore.
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(150);
  if (ui_task.isLocked()) ui_task.toggleLock();
  pass(150);
  EXPECT_FALSE(ui_task.isLocked());

  // 2. KeyboardWidget strip renders four-button vs one-button hints accurately.
  KeyboardWidget& kb = ui_task.keyboard();
  const bool was_ob = kb.one_button, was_fb = kb.four_button;
  kb.one_button = true;
  kb.four_button = true;
  kb.beginPin("", 6, true, "PIN");
  display.startFrame();
  kb.render(display);
  display.endFrame();
  EXPECT_TRUE(shows("OK:pick Back:cancel"));
  EXPECT_FALSE(shows("Hold:pick 2s:cancel"));
  kb.four_button = false;
  display.startFrame();
  kb.render(display);
  display.endFrame();
  EXPECT_TRUE(shows("Hold:pick 2s:cancel"));
  EXPECT_FALSE(shows("OK:pick Back:cancel"));
  kb.clearPinBuffer();
  kb.prompt = nullptr;
  kb.pin_mode = false;
  kb.pin_kb_mask_enabled = false;
  kb.one_button = was_ob;
  kb.four_button = was_fb;
  kb.beginFrame();

  // 3. Stale kid_channel_hash on slot 0 (Kid mode OFF) starts stepping from None (-1)
  //    so the first Right press selects slot 0 (Public) instead of skipping it.
  NodePrefs* p = ui_task.getNodePrefs();
  p->kid_channel_idx = 0;
  p->kid_channel_hash = 0x12345678u;   // bogus hash != Public's hash
  ASSERT_FALSE(chanctl::kidChannelMatches(p));
  int lock_row = 0;
  for (int k = 0; k < settings::COUNT; k++) {
    const uint8_t sec = settings::ALL[k].section;
    if ((sec != settings::SEC_DISPLAY && sec != settings::SEC_TIME) || !settings::shown(settings::ALL[k])) continue;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, tz_offset_min)) lock_row++;
    lock_row++;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, auto_lock)) break;
  }
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  key("enter");
  key("down", lock_row + 3);   // KID_CHANNEL
  key("right");
  pass(100);
  EXPECT_EQ(p->kid_channel_idx, 0);
  EXPECT_TRUE(chanctl::kidChannelMatches(p));
  key("cancel");
  ASSERT_EQ(cli("open home"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
  pass(100);
}

TEST_F(KidModeFirmware, ProtocolFlowCardKbAndBotPrivacy) {
  FakeChannel family(1, "Family", 0xA5);
  FakeNode alice(920, "Alice");
  FakeNode room(921, "ClubRoom");
  family.setUp();
  ASSERT_EQ(alice.add(ADV_CHAT, 50061400, 19937200), RESP_OK);
  ASSERT_EQ(room.add(ADV_ROOM), RESP_OK);
  room.password = "roompw";

  // 1. MyMesh::onContactRequest() refuses LoRa telemetry/location requests in Kid mode.
  ASSERT_EQ(cli("set telemetry.base Everyone"), "OK");
  ASSERT_EQ(cli("set telemetry.loc Everyone"), "OK");
  ASSERT_EQ(cli("set telemetry.env Everyone"), "OK");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  sent();
  alice.responses.clear();
  alice.request({ REQ_TYPE_GET_TELEMETRY_DATA, 0 });
  pass(400, 50);
  alice.serve();
  EXPECT_FALSE(alice.responses.empty());   // answered when Kid mode is OFF

  ASSERT_EQ(cli("set lock.kid on"), "OK");
  sent();
  alice.responses.clear();
  alice.request({ REQ_TYPE_GET_TELEMETRY_DATA, 0 });
  pass(400, 50);
  alice.serve();
  EXPECT_TRUE(alice.responses.empty());    // refused when Kid mode is ON

  // 2. Activating Kid mode drops companion-app-initiated BaseChatMesh::connections[]
  //    so no periodic REQ_TYPE_KEEP_ALIVE packets leak over LoRa.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  room.keep_alive_16 = 2;   // 32 s keep-alive so startConnection() actually registers a slot
  room.advert(ADV_ROOM);    // teach direct zero-hop out_path so keep-alive can transmit
  pass(200);
  Frame login_f{ 26 /* CMD_SEND_LOGIN */ };
  login_f.insert(login_f.end(), room.key(), room.key() + PUB_KEY_SIZE);
  login_f.insert(login_f.end(), room.password.begin(), room.password.end());
  ASSERT_EQ(ask(login_f)[0], 6 /* RESP_CODE_SENT */);
  pass(300, 50);
  room.serve();   // replies RESP_SERVER_LOGIN_OK with keep_alive_secs = 32
  pass(300, 50);
  Frame has_conn_f{ 28 /* CMD_HAS_CONNECTION */ };
  has_conn_f.insert(has_conn_f.end(), room.key(), room.key() + PUB_KEY_SIZE);
  auto hasConn = [&]() -> Frame {
    auto got = roundTrip(has_conn_f, [](const Frame& r) { return !r.empty() && (r[0] == RESP_OK || r[0] == RESP_ERR); });
    return got.empty() ? Frame{} : got.back();
  };
  ASSERT_EQ(hasConn(), Frame{ RESP_OK });
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_EQ(hasConn(), (Frame{ RESP_ERR, 2 /* ERR_CODE_NOT_FOUND */ }));
  sent();
  // Advance past room keep-alive window: zero REQ_TYPE_KEEP_ALIVE packets may be sent.
  pass(60000, 1000);
  int req_tx = 0;
  for (const Frame& raw : sent()) {
    mesh::Packet p;
    if (p.readFrom(raw.data(), (uint8_t)raw.size()) && p.getPayloadType() == PAYLOAD_TYPE_REQ) req_tx++;
  }
  EXPECT_EQ(req_tx, 0);

  // 3. PacketFlow in Kid mode does NOT admit blocked-channel packets whose 1-byte
  //    hash[0] collides with the allowed channel's hash[0].
  ChannelDetails fam_ch;
  ASSERT_TRUE(the_mesh.getChannel(1, fam_ch));
  uint8_t col_sec[32] = { 0 };
  uint8_t col_hash[32] = { 0 };
  bool found_collision = false;
  for (uint32_t v = 1; v < 65536; v++) {
    col_sec[0] = (uint8_t)(v & 0xFF);
    col_sec[1] = (uint8_t)((v >> 8) & 0xFF);
    col_sec[15] = 0x7E;
    if (memcmp(col_sec, fam_ch.channel.secret, 16) == 0) continue;
    mesh::Utils::sha256(col_hash, sizeof(col_hash), col_sec, 16);
    if (col_hash[0] == fam_ch.channel.hash[0]) { found_collision = true; break; }
  }
  ASSERT_TRUE(found_collision);
  {
    Frame set_col{ 32, 2 };   // CMD_SET_CHANNEL slot 2
    const char* cname = "Collider";
    set_col.insert(set_col.end(), cname, cname + strlen(cname));
    set_col.resize(2 + 32, 0);
    set_col.insert(set_col.end(), col_sec, col_sec + 16);
    ASSERT_EQ(ask(set_col), Frame{ RESP_OK });
  }
  cli("fakegps 50.0614,19.9372");
  ASSERT_EQ(cli("set map.flow on"), "OK");
  ui_task.core().flow.clear();
  {
    std::vector<uint8_t> d(5);
    const uint32_t ts = deviceTime() + 50;
    memcpy(d.data(), &ts, 4);
    d[4] = 0;
    const std::string body = "Alice: colliding secret";
    d.insert(d.end(), body.begin(), body.end());
    mesh::Packet pkt;
    pkt.header = (PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT) | ROUTE_TYPE_FLOOD;
    pkt.path_len = 0;
    pkt.payload[0] = col_hash[0];
    pkt.payload_len = 1 + mesh::Utils::encryptThenMAC(col_sec, &pkt.payload[1], d.data(), (int)d.size());
    uint8_t raw[MAX_TRANS_UNIT + 8];
    hear(Frame(raw, raw + pkt.writeTo(raw)));
  }
  pass(250);
  EXPECT_EQ(ui_task.core().flow.count(), 0);   // blocked collider rejected post-decryption
  family.say("Alice", "allowed flow after collider");
  pass(250);
  EXPECT_GT(ui_task.core().flow.count(), 0);   // genuine allowed channel recorded
  cli("fakegps off");
  ASSERT_EQ(cli("set map.flow off"), "OK");
  {
    Frame clr_col(2 + 32 + 16, 0);
    clr_col[0] = 32; clr_col[1] = 2;
    ASSERT_EQ(ask(clr_col), Frame{ RESP_OK });
  }

  // 4. Compact PIN pad row height is not crushed (cell_h >= lh on 128x64),
  //    showKidLocked() duration is >= 1500 ms (above 4-color e-ink SETTLE_MS),
  //    and ui-new BotScreen hides botReplyCount() in Kid mode.
  KeyboardWidget& kb = ui_task.keyboard();
  NodePrefs* p = ui_task.getNodePrefs();
  const uint8_t was_compact = p->keyboard_cardkb_compact;
  p->keyboard_cardkb_compact = 1;
  kb.beginPin("", KeyboardWidget::PIN_MAX_LEN, true, "PIN");
  display.startFrame();
  kb.render(display);
  display.endFrame();
  int y1 = -1, y4 = -1, y7 = -1, y0 = -1;
  for (const SimText& t : sim_texts_shown()) {
    if (t.s == "1" && y1 < 0) y1 = t.y;
    else if (t.s == "4" && y4 < 0) y4 = t.y;
    else if (t.s == "7" && y7 < 0) y7 = t.y;
    else if (t.s == "0" && y0 < 0) y0 = t.y;
  }
  EXPECT_GE(y1, 0);
  EXPECT_GE(y4 - y1, display.getLineHeight());
  EXPECT_GE(y7 - y4, display.getLineHeight());
  EXPECT_GE(y0 - y7, display.getLineHeight());
  kb.clearPinBuffer();
  kb.pin_mode = false;
  kb.pin_kb_mask_enabled = false;
  kb.beginFrame();
  p->keyboard_cardkb_compact = was_compact;

  // showKidLocked() alert stays active past 1100 ms (above 1000 ms e-ink settle).
  ui_task.showKidLocked();
  pass(1100, 100);
  EXPECT_TRUE(ui_task.alertShowing());
  pass(600, 100);
  EXPECT_FALSE(ui_task.alertShowing());

  // BotScreen hides botReplyCount() in Kid mode.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set bot.dm on"), "OK");
  ASSERT_EQ(cli("set bot.dm.trigger ping"), "OK");
  ASSERT_EQ(cli("set bot.dm.reply pong"), "OK");
  alice.dm("ping");
  pass(1000, 100);
  ASSERT_GT(the_mesh.botReplyCount(), 0u);
  char cnt_str[16];
  snprintf(cnt_str, sizeof(cnt_str), "%u", (unsigned)the_mesh.botReplyCount());
  auto showsHeaderCount = [&]() {
    for (const SimText& t : sim_texts_shown())
      if (t.y == 0 && t.s == cnt_str) return true;
    return false;
  };
  ui_task.gotoBotScreen();
  pass(150);
  EXPECT_TRUE(showsHeaderCount());
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.gotoBotScreen();
  pass(150);
  EXPECT_FALSE(showsHeaderCount());

  // Clean up for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set bot.dm off"), "OK");
  ASSERT_EQ(cli("set telemetry.base Nobody"), "OK");
  ASSERT_EQ(cli("set telemetry.loc Nobody"), "OK");
  ASSERT_EQ(cli("set telemetry.env Nobody"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
  ASSERT_EQ(cli("open home"), "OK");
  pass(150);
  ui_task.core().deleteMessages(alice.key());
  room.remove();
  alice.remove();
  family.remove();
}

TEST_F(KidModeFirmware, LocatorFlowTxConnectionsAndUiNewInvariants) {
  FakeChannel family(1, "Family", 0xB1);
  FakeNode alice(930, "Alice");
  FakeNode room(931, "ClubRoom");
  family.setUp();
  ASSERT_EQ(alice.add(ADV_CHAT, 50061400, 19937200), RESP_OK);
  ASSERT_EQ(room.add(ADV_ROOM), RESP_OK);
  room.password = "roompw";
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");

  // 1. Locator hides DM person (kind=1) and [LOC] share (kind=2) targets in Kid mode
  //    while permitting saved waypoints (kind=0).
  ui_task.core().locator.setTarget(1, alice.key(), 50061400, 19937200, "Alice");
  ASSERT_EQ(cli("set alert on"), "OK");
  int32_t lat = 0, lon = 0;
  ASSERT_TRUE(ui_task.activeTargetPos(lat, lon));
  ASSERT_TRUE(ui_task.core().locator.isActive());

  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_FALSE(ui_task.core().locator.kidTargetAllowed());
  EXPECT_FALSE(ui_task.core().locator.hasVisibleTarget());
  EXPECT_FALSE(ui_task.core().locator.isActive());
  EXPECT_FALSE(ui_task.activeTargetPos(lat, lon));
  ui_task.gotoLocatorScreen();
  pass(150);
  EXPECT_TRUE(shows("Disabled"));
  EXPECT_FALSE(shows("Alice"));
  EXPECT_FALSE(shows("Navigate"));

  // kind == 2 (persisted blocked-channel [LOC] share) is also hidden in Kid mode.
  ui_task.core().locator.setTarget(2, nullptr, 50070000, 19940000, "SecretBob");
  EXPECT_FALSE(ui_task.core().locator.kidTargetAllowed());
  EXPECT_FALSE(ui_task.activeTargetPos(lat, lon));
  ui_task.gotoLocatorScreen();
  pass(150);
  EXPECT_TRUE(shows("Disabled"));
  EXPECT_FALSE(shows("SecretBob"));

  // Saved waypoint (kind == 0) remains visible and navigable in Kid mode.
  ui_task.core().locator.setTarget(0, nullptr, 50060000, 19930000, "Camp");
  EXPECT_TRUE(ui_task.core().locator.kidTargetAllowed());
  EXPECT_TRUE(ui_task.core().locator.hasVisibleTarget());
  EXPECT_TRUE(ui_task.core().locator.isActive());
  EXPECT_TRUE(ui_task.activeTargetPos(lat, lon));
  EXPECT_EQ(lat, 50060000);
  ui_task.core().locator.clearTarget();
  ASSERT_EQ(cli("set alert off"), "OK");

  // 2. LiveShareScreen shows Auto share OFF (on its exact row) and To: Disabled
  //    when paused by Kid mode on a blocked target.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Public"), "OK");
  ASSERT_EQ(cli("set share on"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.gotoLiveShareScreen();
  pass(150);
  int auto_y = -1;
  for (const SimText& t : sim_texts_shown())
    if (t.s.find("Auto share") != std::string::npos) auto_y = t.y;
  ASSERT_GE(auto_y, 0);
  bool auto_off = false, auto_on = false;
  for (const SimText& t : sim_texts_shown()) {
    if (t.y == auto_y && t.s == "Off") auto_off = true;
    if (t.y == auto_y && t.s == "On")  auto_on  = true;
  }
  EXPECT_TRUE(auto_off);
  EXPECT_FALSE(auto_on);
  key("down", 3);   // scroll to "To" row
  EXPECT_TRUE(shows("Disabled"));
  EXPECT_FALSE(shows("Public"));
  ASSERT_EQ(cli("set share off"), "OK");

  // 3. PacketFlow TX rejects both colliding-hash[0] blocked-channel TX and
  //    repeater-relayed (path_len > 0) flood group TX in Kid mode.
  ChannelDetails fam_ch;
  ASSERT_TRUE(the_mesh.getChannel(1, fam_ch));
  uint8_t col_sec[32] = { 0 };
  uint8_t col_hash[32] = { 0 };
  bool found_col = false;
  for (uint32_t v = 1; v < 65536; v++) {
    col_sec[0] = (uint8_t)(v & 0xFF);
    col_sec[1] = (uint8_t)((v >> 8) & 0xFF);
    col_sec[15] = 0x5A;
    if (memcmp(col_sec, fam_ch.channel.secret, 16) == 0) continue;
    mesh::Utils::sha256(col_hash, sizeof(col_hash), col_sec, 16);
    if (col_hash[0] == fam_ch.channel.hash[0]) { found_col = true; break; }
  }
  ASSERT_TRUE(found_col);
  cli("fakegps 50.0614,19.9372");
  ASSERT_EQ(cli("set map.flow on"), "OK");
  ui_task.core().flow.clear();
  {
    const char msg[] = "blocked tx";
    mesh::Packet pkt;
    pkt.header = (PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT) | ROUTE_TYPE_FLOOD;
    pkt.path_len = 0;
    pkt.payload[0] = col_hash[0];
    pkt.payload_len = 1 + mesh::Utils::encryptThenMAC(col_sec, &pkt.payload[1], (const uint8_t*)msg, (int)sizeof(msg));
    EXPECT_FALSE(ui_task.core().flowPacketAllowed(&pkt, true));
    // Repeater-relayed allowed-channel flood (path_len > 0) is also rejected for TX flow.
    pkt.path_len = 1;
    pkt.path[0] = 0xAB;
    pkt.payload[0] = fam_ch.channel.hash[0];
    pkt.payload_len = 1 + mesh::Utils::encryptThenMAC(fam_ch.channel.secret, &pkt.payload[1], (const uint8_t*)msg, (int)sizeof(msg));
    EXPECT_FALSE(ui_task.core().flowPacketAllowed(&pkt, true));
    // Originated allowed-channel TX (flood, path_len == 0, valid MAC) IS allowed;
    // direct-routed GRP_TXT relay (path_len == 0, !isRouteFlood) is blocked.
    pkt.path_len = 0;
    EXPECT_TRUE(ui_task.core().flowPacketAllowed(&pkt, true));
    pkt.header = (PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT) | ROUTE_TYPE_DIRECT;
    EXPECT_FALSE(ui_task.core().flowPacketAllowed(&pkt, true));

    // Relayed flood ADVERT (path_len > 0) and peer direct ADVERT (path_len == 0, peer key)
    // are blocked on TX; self-originated ADVERT (path_len == 0, self pubkey) IS allowed.
    mesh::Packet adv;
    memset(&adv, 0, sizeof(adv));
    adv.header = (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT) | ROUTE_TYPE_FLOOD;
    adv.payload_len = PUB_KEY_SIZE;
    memcpy(adv.payload, the_mesh.self_id.pub_key, PUB_KEY_SIZE);
    adv.path_len = 1;
    adv.path[0] = 0xAA;
    EXPECT_FALSE(ui_task.core().flowPacketAllowed(&adv, true));
    adv.path_len = 0;
    EXPECT_TRUE(ui_task.core().flowPacketAllowed(&adv, true));
    adv.header = (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT) | ROUTE_TYPE_DIRECT;
    memcpy(adv.payload, alice.key(), PUB_KEY_SIZE);
    EXPECT_FALSE(ui_task.core().flowPacketAllowed(&adv, true));
  }
  cli("fakegps off");
  ASSERT_EQ(cli("set map.flow off"), "OK");

  // 4. Core UI-TX and session entry points fail closed directly in Kid mode.
  ContactInfo ci;
  ASSERT_TRUE(MessageHistory::contactByPrefix(room.key(), ci));
  uint32_t est = 0;
  EXPECT_FALSE(the_mesh.sendRoomLogin(ci, "roompw", est));
  EXPECT_FALSE(the_mesh.sendAdminCommand(ci, "ver", est));
  EXPECT_FALSE(the_mesh.sendUiRequest(room.key(), (uint8_t)3, nullptr, &est));
  EXPECT_EQ(the_mesh.sendPathDiscovery(room.key(), nullptr, &est), 0u);
  EXPECT_EQ(the_mesh.sendPing(room.key(), 1, &est), 0u);
  EXPECT_EQ(ui_task.core().rooms.open(ci), RoomSessions::SEND_FAILED);
  ui_task.core().admin.start(ci);
  EXPECT_EQ(ui_task.core().admin.state(), AdminSession::IDLE);

  // 5. Deleting a logged-in contact clears its BaseChatMesh::connections[] slot.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  room.keep_alive_16 = 2;
  room.advert(ADV_ROOM);
  pass(200);
  Frame login_f{ 26 /* CMD_SEND_LOGIN */ };
  login_f.insert(login_f.end(), room.key(), room.key() + PUB_KEY_SIZE);
  login_f.insert(login_f.end(), room.password.begin(), room.password.end());
  ASSERT_EQ(ask(login_f)[0], 6 /* RESP_CODE_SENT */);
  pass(300, 50);
  room.serve();
  pass(300, 50);
  Frame has_conn_f{ 28 /* CMD_HAS_CONNECTION */ };
  has_conn_f.insert(has_conn_f.end(), room.key(), room.key() + PUB_KEY_SIZE);
  auto hasConn = [&]() -> Frame {
    auto got = roundTrip(has_conn_f, [](const Frame& r) { return !r.empty() && (r[0] == RESP_OK || r[0] == RESP_ERR); });
    return got.empty() ? Frame{} : got.back();
  };
  ASSERT_EQ(hasConn(), Frame{ RESP_OK });
  room.remove();
  EXPECT_EQ(hasConn(), (Frame{ RESP_ERR, 2 /* ERR_CODE_NOT_FOUND */ }));

  // 6. CLI set lock.pin with Kid mode OFF cancels an active SettingsScreen PIN setup
  //    and zeroes _kb.buf; KeyboardWidget::clearPinBuffer resets T9/alt/sub-modes.
  ASSERT_EQ(cli("open settings"), "OK");
  pass(100);
  int lock_row = 0;
  for (int k = 0; k < settings::COUNT; k++) {
    const uint8_t sec = settings::ALL[k].section;
    if ((sec != settings::SEC_DISPLAY && sec != settings::SEC_TIME) || !settings::shown(settings::ALL[k])) continue;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, tz_offset_min)) lock_row++;
    lock_row++;
    if (settings::ALL[k].offset == offsetof(NodePrefsFields, auto_lock)) break;
  }
  key("enter");
  key("down", lock_row + 2);   // Kid mode (with no PIN set -> opens New PIN setup flow)
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(100);
  key("enter");                // opens New PIN prompt
  typeText("9876");
  submitText();                // advances to "Again" prompt with _lock_pass_first="9876"
  typeText("98");
  ASSERT_NE(ui_task.keyboard().buf[0], '\0');
  ASSERT_EQ(cli("set lock.pin 5678"), "OK");
  pass(100);
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');
  EXPECT_FALSE(ui_task.keyboard().isVisible());

  KeyboardWidget& kb = ui_task.keyboard();
  kb.t9_cell = 2; kb.alt_code = 3; kb.cursor_mode = true; kb.accent_active = true;
  kb.clearPinBuffer();
  EXPECT_EQ(kb.t9_cell, -1);
  EXPECT_EQ(kb.alt_code, -1);
  EXPECT_FALSE(kb.cursor_mode);
  EXPECT_FALSE(kb.accent_active);

  // CLI PIN rotation (set lock.pin <newpin>) while locked with partial
  // _unlock_kb digits cancels & zeroes the prompt so the new PIN unlocks on the first try.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin 1234"), "OK");
  ui_task.lockScreen();
  pass(100);
  ASSERT_TRUE(ui_task.isLocked());
  ui_task.toggleLock();        // opens _unlock_kb prompt
  pass(100);
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  typeText("12");
  ASSERT_STREQ(ui_task.keyboard().buf, "12");
  ASSERT_EQ(cli("set lock.pin 5678"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.isLocked());
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  ui_task.toggleLock();        // reopen cleanly and unlock with new PIN
  pass(100);
  typeText("5678");
  submitText();
  pass(100);
  EXPECT_FALSE(ui_task.isLocked());

  // Clean up for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
  ASSERT_EQ(cli("open home"), "OK");
  pass(150);
  alice.remove();
  family.remove();
}

TEST_F(KidModeFirmware, LastmodCoverageBuzzerGpsBlePinAndSingleLinePinPrompt) {
  FakeChannel family(1, "Family", 0x91);
  family.setUp();
  FakeNode alice(590, "Alice");
  FakeNode bob(591, "Bob");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  ASSERT_EQ(bob.add(ADV_CHAT), RESP_OK);
  pass(150);

  // Give Bob a newer advert than Alice, then arrive a blocked DM from Alice while Kid mode is ON.
  const uint32_t now_ts = rtc_clock.getCurrentTime();
  ContactInfo* c_alice = the_mesh.lookupContactByPubKey(alice.key(), PUB_KEY_SIZE);
  ContactInfo* c_bob = the_mesh.lookupContactByPubKey(bob.key(), PUB_KEY_SIZE);
  ASSERT_NE(c_alice, nullptr);
  ASSERT_NE(c_bob, nullptr);
  c_alice->last_advert_timestamp = now_ts - 7200;
  c_alice->lastmod = now_ts - 7200;
  c_bob->last_advert_timestamp = now_ts - 1800;
  c_bob->lastmod = now_ts - 1800;

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");

  // Blocked DM from Alice bumps raw c_alice->lastmod in BaseChatMesh, but NearbyModel
  // (SORT_TIME) and StatusScreen::heardLastHour() must NOT expose that DM timestamp.
  alice.dm("secret dm");
  pass(300);
  NearbyModel nm;
  nm.bindModel(&ui_task.core(), ui_task.getNodePrefs());
  nm.setSortMode(NearbyModel::SORT_TIME);
  nm.refreshStored();
  int ai = nm.findContact(alice.key());
  int bi = nm.findContact(bob.key());
  ASSERT_GE(ai, 0);
  ASSERT_GE(bi, 0);
  EXPECT_LT(bi, ai);   // Bob (advert 30m ago) stays ahead of Alice (advert 2h ago, DM 0s ago)
  EXPECT_EQ(nm.at(ai).lastmod, now_ts - 7200);
  EXPECT_EQ(the_mesh.contactLastModForUi(*c_alice), now_ts - 7200);
  EXPECT_EQ(the_mesh.contactLastModForUi(*c_bob), now_ts - 1800);

  // Active buzzer melody (!buzz / SOS / until-read) stops immediately on Kid mode activation,
  // while an unrelated active clock ring is preserved.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ui_task.playMelody(soundctl::MEL_SOS);
  ASSERT_TRUE(ui_task.isMelodyPlaying());
  ui_task._gps_search = true;
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_FALSE(ui_task.isMelodyPlaying());
  EXPECT_FALSE(ui_task._gps_search);

  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ui_task.startTimer(150);
  pass(450, 50);
  ASSERT_TRUE(ui_task.core().clock.isRinging());
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_TRUE(ui_task.core().clock.isRinging());
  ui_task.dismissRing();
  pass(150);

  // SettingsScreen::_edit_ble_pin cancels cleanly and zeroes _kb.buf on CLI Kid activation
  // (exercised unconditionally, independent of board-level BLE_PIN_CODE define).
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ui_task.simBeginBlePinEntry();
  pass(100);
  ASSERT_TRUE(ui_task.simEditingBlePin());
  ASSERT_TRUE(ui_task.keyboard().isVisible());
  ASSERT_TRUE(ui_task.keyboard().pin_mode);
  typeText("654321");
  ASSERT_STREQ(ui_task.keyboard().buf, "654321");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  EXPECT_EQ(ui_task.keyboard().buf[0], '\0');
  EXPECT_FALSE(ui_task.keyboard().isVisible());
  EXPECT_FALSE(ui_task.simEditingBlePin());

  // Single-line PIN preview (e.g. 250x122 e-ink at 2x scale where prev_lines == 1)
  // still draws the PIN prompt alongside the digit slots instead of silently dropping it,
  // and Simpson FN input_mode_hint stays visible during PIN entry on both 1-line & 2-line previews.
  class SingleLinePinDisplay : public SimDisplayDriver {
  public:
    int getLineHeight() const override { return 18; }
  };
  SingleLinePinDisplay disp;
  disp.startFrame();
  KeyboardWidget pin_kb;
  pin_kb.begin("", 8);
  pin_kb.pin_mode = true;
  pin_kb.pin_kb_mask_enabled = true;
  pin_kb.prompt = "Wrong PIN, 4 left";
  pin_kb.input_mode_hint = "123";
  pin_kb.render(disp);
  disp.endFrame();
  EXPECT_TRUE(shows("Wrong PIN"));
  EXPECT_TRUE(shows("123"));

  SimDisplayDriver disp2;
  disp2.startFrame();
  pin_kb.input_mode_hint = "Ctl";
  pin_kb.render(disp2);
  disp2.endFrame();
  EXPECT_TRUE(shows("Wrong PIN"));
  EXPECT_TRUE(shows("Ctl"));

  // Contact route (out_path_len), per-contact TELEM_PERM_*, pinned Home
  // favourite dial slots, and PathEditor are redacted in Kid mode.
  {
    ContactInfo* ac = the_mesh.lookupContactByPubKey(alice.key(), PUB_KEY_SIZE);
    ASSERT_NE(ac, nullptr);
    ac->out_path_len = 1;
    ac->out_path[0] = 0xAB;
    contactctl::setTelemetry(alice.key(), TELEM_PERM_BASE | TELEM_PERM_LOCATION);
    ui_task.setFavouriteSlot(0, alice.key());
    favslots::setChannel(ui_task.getNodePrefs(), 1, 1);   // Family (allowed)
    favslots::setChannel(ui_task.getNodePrefs(), 2, 0);   // Public (blocked in Kid mode)
    const std::string saved_telem = get("telemetry.base");
    ASSERT_EQ(cli("set telemetry.base Allowed"), "OK");

    ASSERT_EQ(cli("set lock.kid off"), "OK");
    EXPECT_EQ(the_mesh.contactOutPathForUi(*ac), 1u);
    EXPECT_EQ(ui_task.findFavouriteSlot(alice.key()), 0);
    EXPECT_EQ(ui_task.findFavouriteChannelSlot(1), 1);
    EXPECT_EQ(ui_task.findFavouriteChannelSlot(0), 2);
    ASSERT_TRUE(ui_task.core().route.open(alice.key()));
    EXPECT_TRUE(ui_task.core().route.hasStoredPath());
    EXPECT_EQ(ui_task.core().route.count(), 1);

    ASSERT_EQ(cli("set lock.kid on"), "OK");
    EXPECT_EQ(the_mesh.contactOutPathForUi(*ac), OUT_PATH_UNKNOWN);
    EXPECT_EQ(ui_task.findFavouriteSlot(alice.key()), -1);
    EXPECT_EQ(ui_task.findFavouriteChannelSlot(0), -1);   // Public blocked
    EXPECT_EQ(ui_task.findFavouriteChannelSlot(1), 1);    // Family allowed
    ASSERT_TRUE(ui_task.core().route.open(alice.key()));
    EXPECT_FALSE(ui_task.core().route.hasStoredPath());
    EXPECT_EQ(ui_task.core().route.count(), 0);

    // Home > Favourites redacts pinned DM Alice to "Disabled" while showing Family.
    ASSERT_EQ(cli("open home"), "OK");
    pass(150);
    for (int step = 0; step < 6; step++) {
      if (shows("Family") && shows("Disabled")) break;
      key("right");
    }
    EXPECT_TRUE(shows("Family"));
    EXPECT_TRUE(shows("Disabled"));
    EXPECT_FALSE(shows("Alice"));

    // Clean up test mutations.
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    ui_task.clearFavouriteSlot(0);
    ui_task.clearFavouriteSlot(1);
    ui_task.clearFavouriteSlot(2);
    contactctl::setTelemetry(alice.key(), 0);
    ac->out_path_len = OUT_PATH_UNKNOWN;
    ASSERT_EQ(cli(("set telemetry.base " + saved_telem).c_str()), "OK");
  }

  // Clean up for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
  ASSERT_EQ(cli("open home"), "OK");
  pass(150);
  bob.remove();
  alice.remove();
  family.remove();
}

// Seed unmistakable secret/blocked-target canaries across Home favs,
// Bot (Bot 1/Bot 2/Room/DM), SOS (channels/DM/msg/ack), Live Share, Locator,
// and unread DMs, then walk every ui-new screen under Kid mode asserting zero
// rendered frames leak any forbidden canary.
TEST_F(KidModeFirmware, CanaryPrivacyLeakScreenWalkOracle) {
  const NodePrefsFields saved_prefs = *the_mesh.getNodePrefs();
  const uint8_t saved_bot_slot = sim_bot_ch_slot();

  FakeChannel family(1, "Family", 0x94);
  FakeChannel blocked_ch(2, "CNRY_CH2", 0x95);
  family.setUp();
  blocked_ch.setUp();

  FakeNode blocked_dm(940, "CNRY_DM");
  FakeNode blocked_rm(941, "CNRY_RM");
  ASSERT_EQ(blocked_dm.add(ADV_CHAT), RESP_OK);
  ASSERT_EQ(blocked_rm.add(ADV_ROOM), RESP_OK);
  pass(150);

  NodePrefs* p = the_mesh.getNodePrefs();
  ASSERT_NE(p, nullptr);
  sim_bot_set_slot(0);
  p->bot_channel_enabled = 1;
  p->bot_channel_idx = 2;
  p->bot_commands_ch = 1;
  p->bot_actions_ch = 1;
  snprintf(p->bot_trigger_ch, sizeof(p->bot_trigger_ch), "%s", "CNRY_BTRG");
  snprintf(p->bot_reply_ch, sizeof(p->bot_reply_ch), "%s", "CNRY_BRPL");
  p->bot_ch2_enabled = 1;
  p->bot_ch2_idx = 2;
  snprintf(p->bot_trigger_ch2, sizeof(p->bot_trigger_ch2), "%s", "CNRY_B2TRG");
  snprintf(p->bot_reply_ch2, sizeof(p->bot_reply_ch2), "%s", "CNRY_B2RPL");
  p->bot_room_enabled = 1;
  botcfg::setRoom(p, blocked_rm.key());
  p->bot_commands_room = 1;
  snprintf(p->bot_trigger_room, sizeof(p->bot_trigger_room), "%s", "CNRY_RTRG");
  snprintf(p->bot_reply_room, sizeof(p->bot_reply_room), "%s", "CNRY_RRPL");
  p->bot_enabled = 1;
  p->bot_dm_scope = 1;
  p->bot_pos_scope = 1;
  snprintf(p->bot_trigger, sizeof(p->bot_trigger), "%s", "CNRY_DTRG");
  snprintf(p->bot_reply_dm, sizeof(p->bot_reply_dm), "%s", "CNRY_DRPL");

  p->sos_enabled = 1;
  p->sos_ch_mask = (1ULL << 2);
  memcpy(p->sos_dm[0], blocked_dm.key(), NodePrefs::FAVOURITE_PREFIX_LEN);
  snprintf(p->sos_msg, sizeof(p->sos_msg), "%s", "CNRY_SOSM");
  snprintf(p->sos_ack, sizeof(p->sos_ack), "%s", "CNRY_SOSA");
  const uint32_t saved_ble_pin = the_mesh.getBLEPin();
  const bool saved_bt = ui_task.isBluetoothEnabled();
  p->ble_pin = 654321;
  the_mesh.setBLEPin(654321);
  ui_task.enableBluetooth();

  p->loc_share_enabled = 1;
  p->loc_share_target_type = 1;
  memcpy(p->loc_share_dm_prefix, blocked_dm.key(), sizeof(p->loc_share_dm_prefix));
  ui_task.setTarget(1, blocked_dm.key(), 40000000, -111000000, "CNRY_DM");

  ui_task.setFavouriteSlot(0, blocked_dm.key());
  favslots::setChannel(p, 1, 1);
  favslots::setChannel(p, 2, 2);

  blocked_dm.dm("CNRY_DMMSG", deviceTime() + 1);
  pass(250);

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(200);

  const char* const SECRET_CANARIES[] = {
    "CNRY_BTRG", "CNRY_BRPL", "CNRY_B2TRG", "CNRY_B2RPL",
    "CNRY_RTRG", "CNRY_RRPL", "CNRY_DTRG", "CNRY_DRPL",
    "CNRY_SOSM", "CNRY_SOSA", "CNRY_DMMSG", "654321",
  };
  const char* const TARGET_CANARIES[] = { "CNRY_CH2", "CNRY_RM", "CNRY_DM" };

  auto checkFrame = [&](const char* where, bool check_targets) {
    for (const char* c : SECRET_CANARIES) {
      EXPECT_FALSE(shows(c)) << "Leaked secret canary '" << c << "' on " << where;
    }
    if (check_targets) {
      for (const char* c : TARGET_CANARIES) {
        EXPECT_FALSE(shows(c)) << "Leaked blocked target '" << c << "' on " << where;
      }
    }
  };

  // Walk all Home pages + verify BLE PIN entry is blocked while Kid mode is ON.
  ASSERT_EQ(cli("open home"), "OK");
  pass(150);
  for (int i = 0; i < 10; i++) {
    checkFrame("home", true);
    key("right");
  }
  ui_task.simBeginBlePinEntry();
  pass(100);
  EXPECT_FALSE(ui_task.simEditingBlePin());
  checkFrame("settings:blepin", true);

  // Walk Bot across all 5 tabs and all rows; locate the Channel tab ("Bot 1") first
  // so pressing Enter actually targets CH_SLOT regardless of prior tab state under --gtest_shuffle.
  ASSERT_EQ(cli("open bot"), "OK");
  pass(150);
  bool found_bot1 = false;
  for (int t = 0; t < botcfg::TAB_COUNT; t++) {
    if (shows("Bot 1")) { found_bot1 = true; break; }
    key("right");
  }
  ASSERT_TRUE(found_bot1);
  EXPECT_EQ(sim_bot_ch_slot(), 0u);
  key("enter");   // CH_SLOT must be blocked in Kid mode
  EXPECT_EQ(sim_bot_ch_slot(), 0u);
  for (int tab = 0; tab < botcfg::TAB_COUNT; tab++) {
    for (int row = 0; row < 10; row++) {
      checkFrame("bot", true);
      key("down");
    }
    key("right");
  }

  // Walk SOS rows.
  ASSERT_EQ(cli("open sos"), "OK");
  pass(150);
  for (int row = 0; row < 14; row++) {
    checkFrame("sos", true);
    key("down");
  }

  // Walk Live Share and Locator.
  ASSERT_EQ(cli("open live-share"), "OK");
  pass(150);
  for (int row = 0; row < 8; row++) { checkFrame("live-share", true); key("down"); }
  ASSERT_EQ(cli("open locator"), "OK");
  pass(150);
  for (int row = 0; row < 8; row++) { checkFrame("locator", true); key("down"); }

  // Walk Settings & Status (secrets must never appear).
  ASSERT_EQ(cli("open settings"), "OK");
  pass(150);
  for (int row = 0; row < 16; row++) { checkFrame("settings", true); key("down"); }
  ASSERT_EQ(cli("open status"), "OK");
  pass(150);
  for (int tab = 0; tab < 5; tab++) { checkFrame("status", true); key("right"); }

  // Allowed Family channel bot remains readable on Bot 1 while blocked Bot 2 / Room / Direct stay redacted.
  p->bot_channel_idx = 1;
  ASSERT_EQ(cli("open bot"), "OK");
  pass(150);
  bool saw_family_bot = false;
  for (int t = 0; t < botcfg::TAB_COUNT && !saw_family_bot; t++) {
    if (shows("Bot 1")) {
      for (int row = 0; row < 6; row++) {
        if (shows("Family")) { saw_family_bot = true; break; }
        key("down");
      }
      break;
    }
    key("right");
  }
  EXPECT_TRUE(saw_family_bot);

  // Non-vacuity proof for BLE PIN guard: with Kid mode OFF, simBeginBlePinEntry() opens.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ui_task.simBeginBlePinEntry();
  pass(100);
  EXPECT_TRUE(ui_task.simEditingBlePin());
  key("cancel");
  EXPECT_FALSE(ui_task.simEditingBlePin());

  // Restore exact state for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  the_mesh.setBLEPin(saved_ble_pin);
  if (!saved_bt) ui_task.disableBluetooth();
  sim_bot_set_slot(saved_bot_slot);
  static_cast<NodePrefsFields&>(*the_mesh.getNodePrefs()) = saved_prefs;
  the_mesh.savePrefs();
  ASSERT_EQ(cli("open home"), "OK");
  pass(150);
  blocked_dm.remove();
  blocked_rm.remove();
  blocked_ch.remove();
  family.remove();
}

static std::vector<std::string> collectAllSchemaKeys() {
  std::vector<std::string> out;
  for (int page = 1; page <= 20; page++) {
    std::string r = page == 1 ? cli("keys") : cli("keys " + std::to_string(page));
    if (r.empty() || r.find("no more keys") != std::string::npos || r.find("Error") == 0) break;
    size_t more = r.find("(more:");
    std::string body = more == std::string::npos ? r : r.substr(0, more);
    std::istringstream iss(body);
    std::string tok;
    while (iss >> tok) out.push_back(tok);
    if (more == std::string::npos) break;
  }
  return out;
}

// Fire NaN/Inf/overflow/empty/fractional hostile values at every schema
// key from `keys` plus radio/coord CLI commands under ASan+UBSan.
TEST_F(KidModeFirmware, AllSettingsKeysNumericUbFuzzOracle) {
  const NodePrefsFields saved_prefs = *the_mesh.getNodePrefs();
  const std::vector<std::string> keys = collectAllSchemaKeys();
  ASSERT_GT(keys.size(), 100u);

  const char* const PAYLOADS[] = {
    "nan", "inf", "-inf", "1e308", "-1e308", "999999999999", "-999999999999", "", " ", "1.5"
  };
  for (const std::string& k : keys) {
    for (const char* v : PAYLOADS) {
      std::string cmd = "set " + k;
      if (v[0]) { cmd += ' '; cmd += v; }
      std::string r = cli(cmd);
      EXPECT_FALSE(r.empty()) << "Empty reply for: " << cmd;
    }
  }
  for (const char* cmd : {
    "set radio nan,125,7,5", "set radio 915,inf,7,5", "set radio 915,125,nan,5",
    "set radio 915,125,7,1e308", "set tx 999999999999", "set tx -999999999999",
    "set lat nan", "set lon inf", "set af 1e308", "set dutycycle -inf",
    "set int.thresh 999999999999", "set agc.reset.interval 999999999999",
    "set tz.offset nan", "set adc.multiplier inf", "set coverage.home ,",
    "set coverage.home nan,10", "set coverage.home 10,inf"
  }) {
    std::string r = cli(cmd);
    const bool is_err = (r.rfind("Error", 0) == 0 || r.rfind("ERROR", 0) == 0);
    EXPECT_TRUE(is_err) << "Expected Error for hostile command: " << cmd << " got: " << r;
  }

  cli("set scopes none");
  cli("set sound Auto");
  cli("set gps off");
  static_cast<NodePrefsFields&>(*the_mesh.getNodePrefs()) = saved_prefs;
  for (int i = 0; i < settings::COUNT; i++) {
    if (settings::ALL[i].changed) settings::ALL[i].changed(ui_task.core());
  }
  ui_task.applyRadioParams();
  ui_task.applyTxPower();
  the_mesh.savePrefs();
  pass(150);
}

// Exhaustive remote LoRa CLI matrix across ALL schema keys and sensitive
// commands in both Kid ON (strict 12-command read-only allowlist, zero prefs drift)
// and Kid OFF (zero credential/lock/BLE/WiFi/room/send/hist/input/pages leaks).
TEST_F(KidModeFirmware, ExhaustiveRemoteLoRaCliMatrixOracle) {
  const NodePrefsFields saved_prefs = *the_mesh.getNodePrefs();
  FakeChannel family(1, "Family", 0x96);
  family.setUp();
  FakeNode remote(942, "RemoteAdmin");
  remote.answer = false;
  ASSERT_EQ(remote.add(ADV_CHAT, 0, 0, 0x10), RESP_OK);   // CONTACT_FLAG_REMOTE_CLI
  FakeNode room(943, "RoomSecret");
  ASSERT_EQ(room.add(ADV_ROOM), RESP_OK);
  ASSERT_EQ(cli(("set room.pw " + room.hex(4) + ",topsecret").c_str()), "OK");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  the_mesh.savePrefs();
  pass(150);
  sent();

  uint32_t ts = deviceTime() + 10;
  int req_n = 0;
  auto askRemote = [&](const std::string& cmd) -> std::string {
    remote.commands.clear();
    remote.cliCmd(cmd.c_str(), ++ts);
    pass(400, 50);
    remote.serve();
    if (++req_n % 20 == 0) sent();
    return remote.commands.empty() ? std::string() : remote.commands.back();
  };

  const std::vector<std::string> keys = collectAllSchemaKeys();
  ASSERT_GT(keys.size(), 100u);

  const std::string prefs_before = readFile("/prefs.json");
  // Kid ON: only the exact diagnostic getters may succeed; zero `set` commands may succeed.
  for (const std::string& k : keys) {
    const std::string gr = askRemote("get " + k);
    const bool allowed_get = (k == "name" || k == "lock.kid" || k == "radio" || k == "freq" ||
                              k == "tx" || k == "af" || k == "dutycycle" || k == "tz.offset");
    if (!allowed_get) {
      EXPECT_EQ(gr, "Error, only over USB or Bluetooth") << "Kid ON remote get leaked: " << k << " -> " << gr;
    }
    const std::string sr = askRemote("set " + k + " 1");
    EXPECT_EQ(sr, "Error, only over USB or Bluetooth") << "Kid ON remote set allowed: " << k << " -> " << sr;
  }
  EXPECT_EQ(readFile("/prefs.json"), prefs_before);

  // Kid OFF: every sensitive / lock / BLE / WiFi / room / send / hist / pages / UI input command must fail.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock on"), "OK");
  pass(100);
  for (const std::string& k : keys) {
    const bool sensitive = (k == "lock" || k.rfind("lock.", 0) == 0 ||
                            k == "bluetooth" || k == "wifi" || k.rfind("wifi.", 0) == 0);
    if (!sensitive) continue;
    const std::string sr = askRemote("set " + k + " 1");
    EXPECT_NE(sr.rfind("Error", 0), std::string::npos) << "Kid OFF remote set allowed on sensitive key: " << k << " -> " << sr;
    EXPECT_NE(sr, "OK") << "Kid OFF remote set mutated sensitive key: " << k;
  }
  for (const std::string& cmd : {
    std::string("get pin"), std::string("set pin 654321"),
    std::string("set ble.name Pwned"), std::string("set ble.name"),
    std::string("get wifi.pwd"), std::string("set wifi.ssid X"),
    std::string("set wifi.pwd Y"), std::string("set wifi.clear"),
    std::string("set wifi.enabled on"), std::string("get wifi.net.1"),
    std::string("get room.pw"), std::string("get room.pw.1"),
    std::string("set room.pw ") + room.hex(4) + ",pwned",
    std::string("send ch 0 hi"), std::string("hist list 0"),
    std::string("set pages Clock"), std::string("input"),
    std::string("key enter"), std::string("btn click")
  }) {
    const std::string r = askRemote(cmd);
    const bool is_wifi_iface = (cmd.find("wifi.pwd") != std::string::npos ||
                                cmd.find("wifi.ssid") != std::string::npos ||
                                cmd.find("wifi.clear") != std::string::npos ||
                                cmd.find("wifi.enabled") != std::string::npos);
    const bool blocked = (r.rfind("Error", 0) == 0) || (is_wifi_iface && r == "Unknown command");
    EXPECT_TRUE(blocked) << "Kid OFF remote command not blocked: " << cmd << " -> " << r;
  }

  // Restore exact state.
  static_cast<NodePrefsFields&>(*the_mesh.getNodePrefs()) = saved_prefs;
  the_mesh.savePrefs();
  pass(150);
  room.remove();
  remote.remove();
  family.remove();
}

TEST_F(KidModeFirmware, EinkPostExpiryAlertCommitAndTurnOff) {
  // 1. GXEPD_4C model: Frame 1 commits at SETTLE_MS (1000 ms), consumes _input,
  //    and blocks 20 s. After _alert_expiry, Frame 2 (clean, no banner) must call
  //    noteInput(), settle & commit onto the glass BEFORE turnOff(), and then
  //    power off cleanly (both locked and unlocked with auto_off_secs < 180).
  class MockGxEpd4cDisplay : public SimDisplayDriver {
  public:
    enum : unsigned long { SETTLE_MS = 1000, BACKGROUND_GAP_MS = 180000, REFRESH_MS = 20000 };
    bool input = true;
    bool pending = false;
    unsigned long pending_since = 0;
    unsigned long refreshed_at = 0;
    std::string buf_text, pending_text, glass_text;
    int commits = 0, note_inputs = 0;

    bool isEink() override { return true; }
    uint32_t frameLagMs() const override { return SETTLE_MS + REFRESH_MS; }
    void noteInput() override { input = true; note_inputs++; }
    void startFrame(ColorVal bkg = UIColor::window_bkg) override {
      SimDisplayDriver::startFrame(bkg);
      buf_text.clear();
    }
    void print(const char* str) override {
      SimDisplayDriver::print(str);
      if (str) { buf_text += str; buf_text += '\n'; }
    }
    void refreshIfDue() {
      const unsigned long now = millis();
      if (!pending || !isOn() || now - pending_since < SETTLE_MS) return;
      if (!input && now - refreshed_at < BACKGROUND_GAP_MS) return;
      input = false;
      glass_text = pending_text;
      pending = false;
      commits++;
      sim_skip_ms(REFRESH_MS);
      refreshed_at = millis();
    }
    void endFrame() override {
      SimDisplayDriver::endFrame();
      if (buf_text == glass_text) { pending = false; return; }
      if (!pending || buf_text != pending_text) {
        pending = true;
        pending_text = buf_text;
        pending_since = millis();
      }
      refreshIfDue();
    }
    void idle() override { refreshIfDue(); }
  };

  // 2. Monochrome BW e-ink with a slow 3500 ms periodic full refresh on Frame 1:
  //    even when _lock_wake_until elapses inside Frame 1's endFrame(), Frame 2
  //    (clean, no banner) must render and commit before turnOff(), then sleep.
  class MockBwSlowRefreshDisplay : public SimDisplayDriver {
  public:
    bool slow_next = false;
    std::string buf_text, glass_text;
    int commits = 0;

    bool isEink() override { return true; }
    void startFrame(ColorVal bkg = UIColor::window_bkg) override {
      SimDisplayDriver::startFrame(bkg);
      buf_text.clear();
    }
    void print(const char* str) override {
      SimDisplayDriver::print(str);
      if (str) { buf_text += str; buf_text += '\n'; }
    }
    void endFrame() override {
      SimDisplayDriver::endFrame();
      if (slow_next) { slow_next = false; sim_skip_ms(3500); }
      glass_text = buf_text;
      commits++;
    }
  };

  const uint16_t saved_auto_off = ui_task.getNodePrefs()->auto_off_secs;
  struct DisplayGuard {
    DisplayDriver* orig;
    explicit DisplayGuard(DisplayDriver* d) : orig(ui_task.simSwapDisplay(d)) {}
    ~DisplayGuard() { ui_task.simSwapDisplay(orig); }
  };
  FakeChannel family(1, "Family", 0x33);
  family.setUp();
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);

  // 1a. GXEPD_4C locked: "Kid mode" banner commits, then clean lock screen commits before turnOff().
  {
    MockGxEpd4cDisplay d4c;
    d4c.turnOn();
    {
      DisplayGuard guard(&d4c);
      ui_task.lockScreen();
      pass(200, 100);
      d4c.note_inputs = 0;
      d4c.commits = 0;
      d4c.input = true;
      ui_task.showAlert("Kid mode", 1500);
      for (int i = 0; i < 30 && d4c.commits == 0; i++) pass(100, 100);
      EXPECT_EQ(d4c.commits, 1);
      EXPECT_NE(d4c.glass_text.find("Kid mode"), std::string::npos);
      EXPECT_FALSE(d4c.input);
      EXPECT_EQ(d4c.note_inputs, 0);
      // Advance until display turns off (must commit clean Frame 2 first).
      for (int i = 0; i < 80 && d4c.isOn(); i++) pass(250, 50);
      EXPECT_FALSE(d4c.isOn()) << "GXEPD_4C locked panel stayed awake forever";
      EXPECT_GE(d4c.commits, 2);
      EXPECT_GE(d4c.note_inputs, 1) << "onAlertCleared() did not wake GXEPD_4C via noteInput()";
      EXPECT_EQ(d4c.glass_text.find("Kid mode"), std::string::npos)
          << "Expired Kid mode banner left burned on powered-off GXEPD_4C glass: " << d4c.glass_text;
    }
    if (ui_task.isLocked()) ui_task.toggleLock();
    pass(100);
  }

  // 1b. GXEPD_4C unlocked with auto_off_secs = 15 (< 180 s BACKGROUND_GAP_MS):
  //     clean screen commits BEFORE auto-off turns off the panel.
  {
    ASSERT_FALSE(ui_task.isLocked());
    ui_task.getNodePrefs()->auto_off_secs = 15;
    MockGxEpd4cDisplay d4c;
    d4c.turnOn();
    {
      DisplayGuard guard(&d4c);
      d4c.note_inputs = 0;
      d4c.commits = 0;
      d4c.input = true;
      ui_task.showAlert("Kid mode", 1500);
      for (int i = 0; i < 30 && d4c.commits == 0; i++) pass(100, 100);
      EXPECT_EQ(d4c.commits, 1);
      EXPECT_NE(d4c.glass_text.find("Kid mode"), std::string::npos);
      EXPECT_FALSE(d4c.input);
      for (int i = 0; i < 160 && d4c.isOn(); i++) pass(250, 50);
      EXPECT_FALSE(d4c.isOn()) << "GXEPD_4C unlocked panel did not auto-off";
      EXPECT_GE(d4c.commits, 2);
      EXPECT_GE(d4c.note_inputs, 1);
      EXPECT_EQ(d4c.glass_text.find("Kid mode"), std::string::npos)
          << "Expired banner stuck on unlocked auto-off GXEPD_4C glass: " << d4c.glass_text;
    }
    ui_task.getNodePrefs()->auto_off_secs = saved_auto_off;
    if (ui_task.isLocked()) ui_task.toggleLock();
    pass(100);
  }

  // 2. Monochrome BW e-ink locked with 3500 ms periodic full refresh on Frame 1:
  //    clean Frame 2 renders before turnOff() even though _lock_wake_until elapsed during Frame 1.
  {
    MockBwSlowRefreshDisplay dbw;
    dbw.turnOn();
    {
      DisplayGuard guard(&dbw);
      ui_task.lockScreen();
      pass(200, 100);
      dbw.commits = 0;
      dbw.slow_next = true;
      ui_task.showAlert("Kid mode", 1500);
      pass(100, 50);   // Frame 1 blocks 3500 ms, blowing past _lock_wake_until (+3000 ms)
      EXPECT_GE(dbw.commits, 1);
      for (int i = 0; i < 40 && dbw.isOn(); i++) pass(100, 50);
      EXPECT_FALSE(dbw.isOn()) << "BW e-ink locked panel stayed awake forever";
      EXPECT_EQ(dbw.glass_text.find("Kid mode"), std::string::npos)
          << "Expired banner left on powered-off BW e-ink after slow full refresh: " << dbw.glass_text;
    }
    if (ui_task.isLocked()) ui_task.toggleLock();
    pass(100);
  }

  // 3. Narrow-screen Messages mode picker in Kid mode ellipsizes row labels so
  //    long translations never overlap the right-aligned "off" tag.
  {
    class NarrowModeDisplay : public SimDisplayDriver {
    public:
      struct DrawItem { int x, y, w; std::string text; };
      int cx = 0, cy = 0;
      std::vector<DrawItem> items;
      NarrowModeDisplay() { setDimensions(96, 64); }
      void startFrame(ColorVal bkg = UIColor::window_bkg) override {
        SimDisplayDriver::startFrame(bkg);
        items.clear();
      }
      void setCursor(int x, int y) override {
        SimDisplayDriver::setCursor(x, y);
        cx = x; cy = y;
      }
      void print(const char* str) override {
        SimDisplayDriver::print(str);
        if (str && *str) items.push_back({ cx, cy, (int)getTextWidth(str), str });
      }
    };
    NarrowModeDisplay narrow;
    narrow.turnOn();
    {
      DisplayGuard guard(&narrow);
      ASSERT_EQ(cli("open messages"), "OK");
      pass(150);
      int dm_end = -1, off_x = -1, dm_y = -1;
      int rm_end = -1, rm_off_x = -1, rm_y = -1;
      for (const auto& it : narrow.items) {
        if (it.text.rfind("Direct", 0) == 0) { dm_end = it.x + it.w; dm_y = it.y; }
        if (it.text.rfind("Room", 0) == 0)   { rm_end = it.x + it.w; rm_y = it.y; }
      }
      ASSERT_GE(dm_y, 0);
      ASSERT_GE(rm_y, 0);
      for (const auto& it : narrow.items) {
        if (it.y == dm_y && it.text == "off") off_x = it.x;
        if (it.y == rm_y && it.text == "off") rm_off_x = it.x;
      }
      ASSERT_GE(off_x, 0);
      ASSERT_GE(rm_off_x, 0);
      EXPECT_LE(dm_end + 2, off_x) << "Selected row label overlapped right-aligned 'off' on narrow screen";
      EXPECT_LE(rm_end + 2, rm_off_x) << "Unselected row label overlapped right-aligned 'off' on narrow screen";
    }
    ASSERT_EQ(cli("open home"), "OK");
    pass(100);
  }

  // 4. Pressing Left/Right on an unlocked Settings section header in
  //    Kid mode is a silent no-op (no false "Kid mode" alert banner).
  {
    ASSERT_EQ(cli("open settings"), "OK");
    pass(150);
    ui_task.clearAlert();
    pass(50);
    key("right");
    EXPECT_FALSE(ui_task.alertShowing()) << "Right on Settings section header fired false Kid mode alert";
    key("left");
    EXPECT_FALSE(ui_task.alertShowing()) << "Left on Settings section header fired false Kid mode alert";
    ASSERT_EQ(cli("open home"), "OK");
    pass(100);
  }

  ui_task.getNodePrefs()->auto_off_secs = saved_auto_off;
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  family.remove();
}

TEST_F(KidModeFirmware, TombstoneStopConnectionAndPassiveKeySilence) {
  FakeChannel family(1, "Family", 0x99);
  family.setUp();
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid off"), "OK");

  // 1. BaseChatMesh::connections[] lower-slot tombstone shadowing:
  //    Login RoomX (slot 15) -> Login RoomA (slot 14) -> Logout RoomA (slot 14 tombstone)
  //    -> Logout RoomX (slot 15 free) -> Relogin RoomA (live slot 15 above slot-14 tombstone).
  //    stopConnectionForce() must clear the live slot 15 on both Kid-mode activation and
  //    CMD_REMOVE_CONTACT without leaving periodic REQ_TYPE_KEEP_ALIVE traffic alive.
  FakeNode room_x(950, "RoomX");
  FakeNode room_a(951, "RoomA");
  room_x.keep_alive_16 = 2;
  room_a.keep_alive_16 = 2;
  ASSERT_EQ(room_x.add(ADV_ROOM), RESP_OK);
  ASSERT_EQ(room_a.add(ADV_ROOM), RESP_OK);
  room_x.advert(ADV_ROOM);
  room_a.advert(ADV_ROOM);
  pass(200);

  auto loginRoom = [&](FakeNode& r) {
    Frame f{ 26 /* CMD_SEND_LOGIN */ };
    f.insert(f.end(), r.key(), r.key() + PUB_KEY_SIZE);
    f.insert(f.end(), r.password.begin(), r.password.end());
    auto got = roundTrip(f, [](const Frame& resp) { return !resp.empty() && (resp[0] == 6 || resp[0] == RESP_ERR); });
    ASSERT_FALSE(got.empty());
    ASSERT_EQ(got.back()[0], 6 /* RESP_CODE_SENT */);
    pass(300, 50);
    r.serve();
    pass(300, 50);
  };
  auto logoutRoom = [&](FakeNode& r) {
    Frame f{ 29 /* CMD_LOGOUT */ };
    f.insert(f.end(), r.key(), r.key() + PUB_KEY_SIZE);
    auto got = roundTrip(f, [](const Frame& resp) { return !resp.empty() && (resp[0] == RESP_OK || resp[0] == RESP_ERR); });
    ASSERT_FALSE(got.empty());
    ASSERT_EQ(got.back()[0], RESP_OK);
  };
  auto hasConn = [&](FakeNode& r) -> Frame {
    Frame f{ 28 /* CMD_HAS_CONNECTION */ };
    f.insert(f.end(), r.key(), r.key() + PUB_KEY_SIZE);
    auto got = roundTrip(f, [](const Frame& resp) { return !resp.empty() && (resp[0] == RESP_OK || resp[0] == RESP_ERR); });
    return got.empty() ? Frame{} : got.back();
  };

  loginRoom(room_x);
  loginRoom(room_a);
  ASSERT_EQ(hasConn(room_x), Frame{ RESP_OK });
  ASSERT_EQ(hasConn(room_a), Frame{ RESP_OK });
  logoutRoom(room_a);
  ASSERT_EQ(hasConn(room_a), (Frame{ RESP_ERR, 2 /* ERR_CODE_NOT_FOUND */ }));
  logoutRoom(room_x);
  ASSERT_EQ(hasConn(room_x), (Frame{ RESP_ERR, 2 /* ERR_CODE_NOT_FOUND */ }));
  loginRoom(room_a);
  ASSERT_EQ(hasConn(room_a), Frame{ RESP_OK });

  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_EQ(hasConn(room_a), (Frame{ RESP_ERR, 2 /* ERR_CODE_NOT_FOUND */ }))
      << "Lower-slot tombstone shadowed stopConnection() during Kid-mode activation";
  sent();
  pass(60000, 1000);
  int req_tx = 0;
  for (const Frame& raw : sent()) {
    mesh::Packet p;
    if (p.readFrom(raw.data(), (uint8_t)raw.size()) && p.getPayloadType() == PAYLOAD_TYPE_REQ) req_tx++;
  }
  EXPECT_EQ(req_tx, 0);

  // Repeat tombstone setup and verify CMD_REMOVE_CONTACT also clears the live higher slot.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  loginRoom(room_x);
  loginRoom(room_a);
  logoutRoom(room_a);
  logoutRoom(room_x);
  loginRoom(room_a);
  ASSERT_EQ(hasConn(room_a), Frame{ RESP_OK });
  Frame rm_f{ 15 /* CMD_REMOVE_CONTACT */ };
  rm_f.insert(rm_f.end(), room_a.key(), room_a.key() + PUB_KEY_SIZE);
  {
    auto got = roundTrip(rm_f, [](const Frame& resp) { return !resp.empty() && (resp[0] == RESP_OK || resp[0] == RESP_ERR); });
    ASSERT_FALSE(got.empty());
    ASSERT_EQ(got.back()[0], RESP_OK);
  }
  EXPECT_EQ(hasConn(room_a), (Frame{ RESP_ERR, 2 /* ERR_CODE_NOT_FOUND */ }))
      << "Lower-slot tombstone shadowed stopConnection() during CMD_REMOVE_CONTACT";
  room_x.remove();

  // 2. ui-new passive/no-op key silence in Kid mode (no false "Kid mode" banners).
  FakeNode bob(952, "Bob");
  ASSERT_EQ(bob.add(ADV_CHAT, 37774900, -122419400), RESP_OK);
  pass(100);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ASSERT_EQ(cli("screen on"), "OK");   // wake display after 60 s keep-alive soak above
  pass(100);

  // MessagesPick Channel options: row 0 ("Mark all read") ignores Left/Right; row 1 (Notif) alerts.
  ASSERT_EQ(cli("open messages"), "OK");
  pass(100);
  key("down");    // Channels (row 1; row 0 is Direct message)
  key("enter");   // enter Channels list
  pass(100);
  key("down");    // Family (row 1; row 0 is Public)
  key("menu");    // Channel options (row 0 = Mark all read, row 1 = Notif)
  pass(100);
  ASSERT_TRUE(shows("Mark all read"));
  ASSERT_TRUE(shows("Notif"));
  ui_task.clearAlert();
  key("right");
  EXPECT_FALSE(ui_task.alertShowing()) << "Right on Channel options 'Mark all read' fired false Kid mode alert";
  key("left");
  EXPECT_FALSE(ui_task.alertShowing()) << "Left on Channel options 'Mark all read' fired false Kid mode alert";
  key("down");    // Notif (value row)
  key("right");
  EXPECT_TRUE(ui_task.alertShowing()) << "Right on Channel options 'Notif' did not fire Kid mode alert";
  key("cancel");
  pass(100);

  // NearbyScreen Options popup: row 0 ("Navigate") ignores Left/Right.
  ASSERT_EQ(cli("open nearby"), "OK");
  pass(100);
  for (int i = 0; i < 6 && !shows("Bob"); i++) { key("right"); pass(50); }
  ASSERT_TRUE(shows("Bob"));
  key("menu");
  pass(100);
  ASSERT_TRUE(shows("Navigate"));
  ui_task.clearAlert();
  key("right");
  EXPECT_FALSE(ui_task.alertShowing()) << "Right on Nearby options 'Navigate' fired false Kid mode alert";
  key("left");
  EXPECT_FALSE(ui_task.alertShowing()) << "Left on Nearby options 'Navigate' fired false Kid mode alert";
  key("cancel");
  pass(100);

  // BatteryCurveScreen: onShow() starts on TOP (curve point); step up to row 0 ("Now") for
  // passive silence, then back down to curve point for positive Kid-mode alert check.
  ASSERT_EQ(cli("open battery"), "OK");
  pass(100);
  key("up"); key("up"); key("up");   // row 0 ("Now")
  pass(50);
  ui_task.clearAlert();
  key("right");
  EXPECT_FALSE(ui_task.alertShowing()) << "Right on BatteryCurve 'Now' fired false Kid mode alert";
  key("left");
  EXPECT_FALSE(ui_task.alertShowing()) << "Left on BatteryCurve 'Now' fired false Kid mode alert";
  key("enter");
  EXPECT_FALSE(ui_task.alertShowing()) << "Enter on BatteryCurve 'Now' fired false Kid mode alert";
  key("down"); key("down"); key("down");   // curve point
  key("right");
  EXPECT_TRUE(ui_task.alertShowing()) << "Right on BatteryCurve point did not fire Kid mode alert";
  // 1-button LONG on a lr_only valueRow() fires "Kid mode" via kidBlock() instead of falling through silently.
  {
    struct OneButtonGuard {
      ~OneButtonGuard() { ui_task.simResetOneButton(); }
    } ob_guard;
    ui_task.clearAlert();
    ui_task.simOneButtonGesture(OneButton::LONG);
    pass(100);
    EXPECT_TRUE(ui_task.alertShowing()) << "OneButton LONG on BatteryCurve valueRow() did not fire Kid mode alert";
    EXPECT_FALSE(ui_task.simObEdit()) << "OneButton LONG entered _ob_edit while Kid mode is active";
  }
  key("cancel");
  pass(100);

  // ClockToolsScreen Stopwatch: Left/Right refresh quietly; Enter alerts.
  ASSERT_EQ(cli("open clock"), "OK");
  pass(100);
  key("down"); key("down"); key("enter");   // Stopwatch
  pass(100);
  ASSERT_TRUE(shows("Stopwatch"));
  ui_task.clearAlert();
  key("right");
  EXPECT_FALSE(ui_task.alertShowing()) << "Right on Stopwatch fired false Kid mode alert";
  key("left");
  EXPECT_FALSE(ui_task.alertShowing()) << "Left on Stopwatch fired false Kid mode alert";
  key("enter");
  EXPECT_TRUE(ui_task.alertShowing()) << "Enter on Stopwatch did not fire Kid mode alert";
  key("cancel");
  pass(100);

  // RingtoneEditorScreen menu: non-value row ("Melody 2") ignores Left/Right; value row ("BPM") alerts.
  ASSERT_EQ(cli("open ringtone"), "OK");
  pass(100);
  key("menu");
  pass(100);
  ASSERT_TRUE(shows("Melody 2"));
  key("down");   // MI_SWITCH ("Melody 2")
  ui_task.clearAlert();
  key("right");
  EXPECT_FALSE(ui_task.alertShowing()) << "Right on Ringtone 'Melody 2' fired false Kid mode alert";
  key("left");
  EXPECT_FALSE(ui_task.alertShowing()) << "Left on Ringtone 'Melody 2' fired false Kid mode alert";
  key("down"); key("down");   // MI_BPM
  key("right");
  EXPECT_TRUE(ui_task.alertShowing()) << "Right on Ringtone 'BPM' did not fire Kid mode alert";
  key("cancel");
  pass(100);

  // HomeScreen Favourites: empty '+' slot ignores Menu; filled slot alerts.
  for (int s = 0; s < NodePrefs::FAVOURITES_COUNT; s++) ui_task.clearFavouriteSlot(s);
  favslots::setChannel(ui_task.getNodePrefs(), 1, 1);   // slot 0 empty, slot 1 = Family
  ASSERT_EQ(cli("open home"), "OK");
  pass(100);
  for (int i = 0; i < 14 && !(shows("Family") && shows("+")); i++) { key("right"); pass(50); }
  ASSERT_TRUE(shows("Family") && shows("+"));
  // Deterministically normalize _fav_sel to slot 0 regardless of prior test/shuffle state.
  key("up"); key("up");
  for (int i = 0; i < 4 && shows("Family") && shows("+"); i++) key("left");
  key("right");
  ASSERT_TRUE(shows("Family") && shows("+"));
  ui_task.clearAlert();
  key("menu");   // slot 0 is empty '+'
  EXPECT_FALSE(ui_task.alertShowing()) << "Menu on empty Favourites slot fired false Kid mode alert";
  key("right");  // slot 1 is filled (Family)
  key("menu");
  EXPECT_TRUE(ui_task.alertShowing()) << "Menu on filled Favourites slot did not fire Kid mode alert";
  key("left");   // restore _fav_sel = 0
  ui_task.clearFavouriteSlot(1);

  // CLI Kid-mode OFF while on Messages > Channels (CHANNEL_PICK) or Nearby (F_FAV) refreshes immediately.
  FakeChannel fav_ch(2, "FavOnly", 0x33);
  fav_ch.setUp();
  NodePrefs* np = ui_task.getNodePrefs();
  const uint64_t saved_ch_fav = np->ch_fav_bitmask;
  const uint8_t saved_ch_fav_only = np->ch_fav_only;
  np->ch_fav_bitmask = (1ULL << 2);   // FavOnly is favourite; Family (slot 1) is not
  np->ch_fav_only = 1;
  the_mesh.savePrefs();
  ASSERT_EQ(cli("open messages"), "OK");
  pass(100);
  key("down"); key("enter");          // MODE_SELECT -> Channels (CHANNEL_PICK)
  pass(100);
  ASSERT_TRUE(shows("Family"));
  EXPECT_FALSE(shows("FavOnly"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(shows("FavOnly")) << "CHANNEL_PICK stayed stale after CLI set lock.kid off";
  // Re-enable Kid mode and check NearbyScreen F_FAV immediate refresh on CLI set lock.kid off.
  ASSERT_TRUE(contactctl::setFavourite(bob.key(), true));
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open nearby"), "OK");
  pass(100);
  int fav_steps = 0;
  for (; fav_steps < 6 && !shows("No Fav"); fav_steps++) { key("right"); pass(50); }
  ASSERT_TRUE(shows("No Fav"));
  EXPECT_FALSE(shows("Bob"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);   // far below TIME_LIST_REFRESH_MS (3000 ms)
  EXPECT_TRUE(shows("Bob")) << "NearbyScreen F_FAV stayed stale after CLI set lock.kid off";
  for (int j = 0; j < fav_steps; j++) { key("left"); pass(30); }

  // NearbyScreen Path/trace view: CLI set lock.kid off reloads unredacted stored route immediately.
  ContactInfo* bc = the_mesh.lookupContactByPubKey(bob.key(), PUB_KEY_SIZE);
  ASSERT_NE(bc, nullptr);
  bc->out_path_len = 1;
  bc->out_path[0] = 0xAB;
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.openRouteFor(bob.key());
  pass(100);
  ASSERT_EQ(ui_task.core().route.count(), 0);
  ASSERT_FALSE(ui_task.core().route.hasStoredPath());
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_EQ(ui_task.core().route.count(), 1) << "NearbyScreen PathEditor stayed redacted after CLI set lock.kid off";
  EXPECT_TRUE(ui_task.core().route.hasStoredPath());
  bc->out_path_len = OUT_PATH_UNKNOWN;

  contactctl::setFavourite(bob.key(), false);
  bob.remove();

  // NearbyScreen Nodes map: CLI set lock.kid off while viewing a positioned recentlyHeard node
  // with a starred non-GPS contact must re-anchor _sel instead of showing "No node positions".
  const uint8_t saved_manual_add = np->manual_add_contacts;
  const uint8_t saved_fav_sort = np->fav_sort;
  np->manual_add_contacts = 1;
  np->fav_sort = 1;
  the_mesh.savePrefs();
  ASSERT_EQ(cli("fakegps 50.0614,19.9372"), "OK");
  pass(200);
  FakeNode nogps_fav(78, "NoGpsFav");
  ASSERT_EQ(nogps_fav.add(ADV_CHAT, 0, 0), RESP_OK);
  ASSERT_TRUE(contactctl::setFavourite(nogps_fav.key(), true));
  FakeNode heard_pos(79, "HeardPos");
  heard_pos.advert(ADV_CHAT, 50.0614, 19.9372);
  pass(150);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  // Prove non-vacuously that HeardPos genuinely sorts ahead of NoGpsFav at index 0 in Kid mode.
  ASSERT_EQ(cli("open nearby"), "OK");
  pass(100);
  key("enter");
  pass(100);
  ASSERT_TRUE(shows("HeardPos"));
  ASSERT_FALSE(shows("NoGpsFav"));
  ASSERT_TRUE(ui_task.openNodesMap());
  pass(100);
  ASSERT_TRUE(shows("HeardPos"));
  EXPECT_FALSE(shows("No node positions"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_FALSE(shows("No node positions")) << "NearbyScreen Nodes map blanked after CLI set lock.kid off";
  EXPECT_TRUE(shows("HeardPos")) << "NearbyScreen Nodes map lost positioned node after CLI set lock.kid off";
  ASSERT_EQ(cli("fakegps off"), "OK");
  contactctl::setFavourite(nogps_fav.key(), false);
  nogps_fav.remove();
  np->manual_add_contacts = saved_manual_add;
  np->fav_sort = saved_fav_sort;

  np->ch_fav_bitmask = saved_ch_fav;
  np->ch_fav_only = saved_ch_fav_only;
  the_mesh.savePrefs();
  fav_ch.remove();

  ASSERT_EQ(cli("open home"), "OK");
  pass(100);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  family.remove();
}

// Bidirectional Mode-Exit (CLI `set lock.kid off`) Screen/Popup Refresh
// + Differential Input-Silence Oracle (Kid-OFF no-op => Kid-ON silent; Kid-OFF
// NodePrefs mutator => Kid-ON blocked with alert and zero pref drift).
TEST_F(KidModeFirmware, BidirectionalKidExitAndDifferentialInputSilenceOracle) {
  const NodePrefsFields saved_prefs = *the_mesh.getNodePrefs();
  const uint8_t saved_bot_slot = sim_bot_ch_slot();
  const uint32_t saved_ble_pin = the_mesh.getBLEPin();
  const bool saved_bt = ui_task.isBluetoothEnabled();

  FakeChannel family(1, "Family", 0xA1);
  FakeChannel exit_ch(2, "ExitCh", 0xA2);
  family.setUp();
  exit_ch.setUp();

  FakeNode exit_dm(960, "ExitDm");
  ASSERT_EQ(exit_dm.add(ADV_CHAT, 50061420, 19937210), RESP_OK);
  ASSERT_TRUE(contactctl::setFavourite(exit_dm.key(), true));
  ContactInfo* dc = the_mesh.lookupContactByPubKey(exit_dm.key(), PUB_KEY_SIZE);
  ASSERT_NE(dc, nullptr);
  dc->out_path_len = 1;
  dc->out_path[0] = 0xAB;
  pass(100);

  NodePrefs* np = the_mesh.getNodePrefs();
  ASSERT_NE(np, nullptr);
  sim_bot_set_slot(0);
  np->ch_fav_bitmask = (1ULL << 2);
  np->ch_fav_only = 1;
  np->bot_channel_enabled = 1;
  np->bot_channel_idx = 2;
  snprintf(np->bot_trigger_ch, sizeof(np->bot_trigger_ch), "%s", "EXIT_BTRG");
  snprintf(np->bot_reply_ch, sizeof(np->bot_reply_ch), "%s", "EXIT_BRPL");
  np->sos_enabled = 1;
  np->sos_ch_mask = (1ULL << 2);
  memcpy(np->sos_dm[0], exit_dm.key(), NodePrefs::FAVOURITE_PREFIX_LEN);
  snprintf(np->sos_msg, sizeof(np->sos_msg), "%s", "EXIT_SOSM");
  np->loc_share_enabled = 1;
  np->loc_share_target_type = 1;
  memcpy(np->loc_share_dm_prefix, exit_dm.key(), sizeof(np->loc_share_dm_prefix));
  ui_task.setTarget(1, exit_dm.key(), 50061420, 19937210, "ExitDm");
  for (int s = 0; s < NodePrefs::FAVOURITES_COUNT; s++) ui_task.clearFavouriteSlot(s);
  favslots::setContact(np, 0, exit_dm.key());
  favslots::setChannel(np, 1, 1);
  the_mesh.savePrefs();

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");

  // ── Part 1: Bidirectional Mode-Exit Sweep (all redacted ui-new screens) ───
  // 1a. Home Favourites page
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open home"), "OK");
  pass(100);
  for (int i = 0; i < 14 && !(shows("Family") && shows("Disabled")); i++) { key("right"); pass(50); }
  ASSERT_TRUE(shows("Family") && shows("Disabled"));
  ASSERT_FALSE(shows("ExitDm"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(shows("ExitDm")) << "Home Favourites stayed redacted after CLI set lock.kid off";

  // 1b. Messages > Channels (CHANNEL_PICK with ch_fav_only=1)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open messages"), "OK");
  pass(100);
  key("down"); key("enter");
  pass(100);
  ASSERT_TRUE(shows("Family"));
  ASSERT_FALSE(shows("ExitCh"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(shows("ExitCh")) << "Messages CHANNEL_PICK stayed stale after CLI set lock.kid off";

  // 1c. Nearby F_FAV tab
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open nearby"), "OK");
  pass(100);
  int fav_steps = 0;
  for (; fav_steps < 6 && !shows("No Fav"); fav_steps++) { key("right"); pass(50); }
  ASSERT_TRUE(shows("No Fav"));
  ASSERT_FALSE(shows("ExitDm"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(shows("ExitDm")) << "Nearby F_FAV stayed stale after CLI set lock.kid off";
  for (int j = 0; j < fav_steps; j++) { key("left"); pass(30); }

  // 1d. Nearby detail + open Options popup (Reset path absent -> appears on CLI Kid-off)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open nearby"), "OK");
  pass(100);
  for (int i = 0; i < 6 && !shows("ExitDm"); i++) { key("right"); pass(50); }
  ASSERT_TRUE(shows("ExitDm"));
  key("enter");   // detail
  key("menu");    // open Options popup
  pass(100);
  ASSERT_FALSE(shows("Reset path"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  bool saw_reset = shows("Reset path");
  for (int i = 0; i < 12 && !saw_reset; i++) { key("down"); saw_reset = shows("Reset path"); }
  EXPECT_TRUE(saw_reset) << "Nearby Options popup stayed redacted after CLI set lock.kid off";
  key("cancel");

  // 1e. Nearby Path/trace (_route.active())
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.openRouteFor(exit_dm.key());
  pass(100);
  ASSERT_EQ(ui_task.core().route.count(), 0);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_EQ(ui_task.core().route.count(), 1) << "Nearby PathEditor stayed redacted after CLI set lock.kid off";

  // 1f. Bot Channel tab
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open bot"), "OK");
  pass(100);
  for (int t = 0; t < botcfg::TAB_COUNT && !shows("Bot 1"); t++) { key("right"); pass(50); }
  ASSERT_TRUE(shows("Bot 1"));
  ASSERT_FALSE(shows("ExitCh"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  bool saw_bot_ch = shows("ExitCh") || shows("EXIT_BTRG");
  for (int r = 0; r < 6 && !saw_bot_ch; r++) { key("down"); saw_bot_ch = shows("ExitCh") || shows("EXIT_BTRG"); }
  EXPECT_TRUE(saw_bot_ch) << "BotScreen stayed redacted after CLI set lock.kid off";

  // 1g. SOS screen
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open sos"), "OK");
  pass(100);
  ASSERT_FALSE(shows("EXIT_SOSM"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  bool saw_sos = shows("EXIT_SOSM") || shows("ExitDm");
  for (int r = 0; r < 10 && !saw_sos; r++) { key("down"); saw_sos = shows("EXIT_SOSM") || shows("ExitDm"); }
  EXPECT_TRUE(saw_sos) << "SosScreen stayed redacted after CLI set lock.kid off";

  // 1h. Live Share screen
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open live-share"), "OK");
  pass(100);
  ASSERT_FALSE(shows("ExitDm"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  bool saw_ls = shows("ExitDm");
  for (int r = 0; r < 6 && !saw_ls; r++) { key("down"); saw_ls = shows("ExitDm"); }
  EXPECT_TRUE(saw_ls) << "LiveShareScreen stayed redacted after CLI set lock.kid off";

  // 1i. Locator screen
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ASSERT_EQ(cli("open locator"), "OK");
  pass(100);
  ASSERT_FALSE(shows("ExitDm"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(shows("ExitDm")) << "LocatorScreen stayed redacted after CLI set lock.kid off";

  // ── Part 2: Differential Input-Silence Oracle (Kid OFF vs Kid ON) ─────────
  // Clean baseline so row layouts match identically between Kid OFF and Kid ON.
  // Populate SOS contact slots so K_DM1..3 are genuinely exercised as mutators
  // (Left/Right clears a configured contact in Kid OFF and alerts uniformly in Kid ON).
  ui_task.clearTarget();
  static_cast<NodePrefsFields&>(*np) = saved_prefs;
  for (int s = 0; s < 3; s++) memcpy(np->sos_dm[s], exit_dm.key(), NodePrefs::FAVOURITE_PREFIX_LEN);
  the_mesh.savePrefs();
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  const NodePrefsFields diff_base = *np;

  auto snapScreen = [&]() -> std::string {
    std::ostringstream os;
    os << screen() << "|";
    for (const SimText& t : sim_texts_shown()) os << t.x << "," << t.y << ":" << t.s << ";";
    return os.str();
  };

  struct DiffScreen { const char* name; int rows; };
  const DiffScreen DIFF_SCREENS[] = {
    { "settings", 12 },
    { "repeater", 8 },
    { "sos", 10 },
    { "locator", 6 },
    { "live-share", 6 },
    { "auto-advert", 6 },
    { "dashboard", 8 },
    { "clock", 4 },
    { "battery", 5 },
  };
  int passive_rows_checked = 0;
  int mutator_keys_checked = 0;

  for (const DiffScreen& ds : DIFF_SCREENS) {
    for (int r = 0; r < ds.rows; r++) {
      // Probe Kid OFF baseline for BOTH left and right on row r.
      bool left_noop = false, right_noop = false;
      bool left_mut = false, right_mut = false;
      for (int dir = 0; dir < 2; dir++) {
        const char* k = dir == 0 ? "left" : "right";
        static_cast<NodePrefsFields&>(*np) = diff_base;
        np->kid_mode = 0;
        the_mesh.savePrefs();
        ASSERT_EQ(cli(std::string("open ") + ds.name), "OK");
        pass(80);
        for (int s = 0; s < r; s++) key("down");
        ui_task.clearAlert();
        uint8_t p_before[sizeof(NodePrefsFields)];
        memcpy(p_before, static_cast<const NodePrefsFields*>(np), sizeof(p_before));
        const std::string scr_before = snapScreen();
        key(k);
        const bool prefs_eq = memcmp(p_before, static_cast<const NodePrefsFields*>(np), sizeof(p_before)) == 0;
        const bool scr_eq = (snapScreen() == scr_before);
        const bool no_al = !ui_task.alertShowing();
        if (dir == 0) { left_noop = (prefs_eq && scr_eq && no_al); left_mut = !prefs_eq; }
        else          { right_noop = (prefs_eq && scr_eq && no_al); right_mut = !prefs_eq; }
        key("cancel");   // reset per-screen persistent cursor (e.g. SosScreen::_sel)
      }
      const bool row_passive = left_noop && right_noop;
      if (!row_passive && !left_mut && !right_mut) continue;

      // Probe Kid ON on the exact same (screen, row, key).
      static_cast<NodePrefsFields&>(*np) = diff_base;
      the_mesh.savePrefs();
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(80);
      ASSERT_EQ(cli(std::string("open ") + ds.name), "OK");
      pass(80);
      for (int s = 0; s < r; s++) key("down");

      if (row_passive) {
        passive_rows_checked++;
        for (const char* k : { "left", "right" }) {
          ui_task.clearAlert();
          uint8_t p_kid[sizeof(NodePrefsFields)];
          memcpy(p_kid, static_cast<const NodePrefsFields*>(np), sizeof(p_kid));
          key(k);
          EXPECT_EQ(memcmp(p_kid, static_cast<const NodePrefsFields*>(np), sizeof(p_kid)), 0)
              << "Passive key '" << k << "' mutated prefs on " << ds.name << " row " << r;
          EXPECT_FALSE(ui_task.alertShowing())
              << "Passive key '" << k << "' fired false Kid mode alert on " << ds.name << " row " << r;
        }
      }
      if (left_mut || right_mut) {
        const char* mk = right_mut ? "right" : "left";
        mutator_keys_checked++;
        ui_task.clearAlert();
        uint8_t p_kid[sizeof(NodePrefsFields)];
        memcpy(p_kid, static_cast<const NodePrefsFields*>(np), sizeof(p_kid));
        key(mk);
        EXPECT_EQ(memcmp(p_kid, static_cast<const NodePrefsFields*>(np), sizeof(p_kid)), 0)
            << "Mutator key '" << mk << "' changed prefs in Kid mode on " << ds.name << " row " << r;
        EXPECT_TRUE(ui_task.alertShowing())
            << "Mutator key '" << mk << "' failed to fire Kid mode alert on " << ds.name << " row " << r;
      }
      key("cancel");
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      pass(50);
    }
  }
  // Non-vacuity guards: ensure the differential sweep actually exercised both classes.
  EXPECT_GT(passive_rows_checked, 10) << "Differential oracle checked too few passive rows";
  EXPECT_GT(mutator_keys_checked, 10) << "Differential oracle checked too few mutator keys";

  // Restore exact state for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ui_task.clearTarget();
  dc = the_mesh.lookupContactByPubKey(exit_dm.key(), PUB_KEY_SIZE);
  if (dc) dc->out_path_len = OUT_PATH_UNKNOWN;
  contactctl::setFavourite(exit_dm.key(), false);
  exit_dm.remove();
  exit_ch.remove();
  family.remove();
  the_mesh.setBLEPin(saved_ble_pin);
  if (saved_bt) ui_task.enableBluetooth();
  else ui_task.disableBluetooth();
  sim_bot_set_slot(saved_bot_slot);
  static_cast<NodePrefsFields&>(*np) = saved_prefs;
  the_mesh.savePrefs();
  ASSERT_EQ(cli("open home"), "OK");
  pass(150);
}

FIRMWARE_TEST_MAIN()
