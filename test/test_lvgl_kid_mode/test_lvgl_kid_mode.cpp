#include <cstdio>
#include <filesystem>
#include <random>   // before Arduino.h's abs() macro

#include <SimNet.h>

#include "../firmware/FakeNode.h"
#include "../firmware/Touch.h"

#include "MyMesh.h"
#include "UITask.h"
#include "../../examples/companion_radio/ui-core/BotConfig.h"
#include "../../examples/companion_radio/ui-core/SoundControl.h"
#include "../../examples/companion_radio/ui-core/UiCore.h"
#include "../../examples/companion_radio/ui-core/SettingsSchema.h"

extern "C" void sim_lcd_button();
extern "C" void sim_lcd_button_hold();
extern "C" void sim_wake_button();
extern "C" void sim_wifi_save(const char* ssid, const char* pass);
extern "C" bool sim_map_live_on();
extern "C" bool sim_storage_walking();
extern "C" bool sim_wifi_in_use();
extern "C" bool sim_wifi_test_active();
extern "C" bool sim_doze_ok();
extern "C" uint8_t sim_bot_ch_slot();
extern "C" void sim_bot_set_slot(uint8_t s);
extern "C" int  sim_net_radio();
extern "C" void sim_wifi_forget(int idx);
extern "C" bool sim_wifi_secrets_clean();
extern "C" bool sim_live_pass_zero();
extern "C" bool sim_freeze_retry_probe();
extern "C" bool sim_backup_seed_and_check_open(const char* pw);
extern "C" bool sim_backup_seed_inner(const char* text);
extern "C" bool sim_backup_has_secrets();
extern "C" bool sim_chan_secret_seed(const char* sec);
extern "C" const char* sim_chan_secret_text();
extern "C" bool sim_nav_ta_seed(const char* pw);
extern "C" bool sim_nav_overlay_open();
extern "C" bool sim_open_admin_pw_popup();
extern "C" int  sim_gallery_shots_count();
extern "C" bool sim_gallery_view_open();
extern "C" bool sim_gallery_names_zero();

// End-to-end ui-lvgl (Wio Tracker L2) Kid Mode tests under ASan/UBSan:
// - Disabled channels/DMs/rooms render as Disabled and refuse to open
// - Allowed family channel opens and sends over the air
// - Settings stay browsable read-only with no prefs drift
// - Toggling Kid mode off prompts for parent PIN and unlocks on right PIN

using namespace fw;

extern MyMesh the_mesh;
extern UITask ui_task;

namespace {

void clearKidMode() {
  cli("set lock.kid off");
  cli("set lock.kid.channel none");
  cli("set lock.pin ");
  ui_task.pinTries().ok();
  pass(200);
}

class LvglKidMode : public ::testing::Test {
protected:
  static void SetUpTestSuite() {
    sim_hold_clock(1790000000);
    pass(3000, 100);   // let boot splash (SPLASH_MS=2500 + 300 ms fade) finish before any test taps
  }
  void SetUp() override {
    clearKidMode();
    ui_task.simLock(false);
    cli("screen on");
    ui_task.core().markAllRead();
    ui_task.showNearby();
    ui_task.setNearbyFilter(0);
    ui_task.setNearbySort(false);
    ui_task.goHome();
    pass(400);
  }
  void TearDown() override {
    clearKidMode();
    ui_task.simLock(false);
    cli("screen on");
    ui_task.showNearby();
    ui_task.setNearbyFilter(0);
    ui_task.setNearbySort(false);
    ui_task.goHome();
    pass(300);
  }
};

}  // namespace

TEST_F(LvglKidMode, SingleChannelAndReadOnlySettingsAndPinUnlock) {
  FakeChannel family(1, "Family", 0x77);
  FakeChannel other(2, "Other", 0x88);
  family.setUp();
  other.setUp();

  FakeNode alice(601, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  pass(200);

  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(200);

  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_FALSE(ui_task.screenUnlockNeedsPin());

  // Open Chats: Public and Other show Disabled and refuse to open.
  sim_open("chats");
  pass(400);
  EXPECT_TRUE(there("Family"));
  EXPECT_TRUE(there("Disabled"));
  ui_task.openChannel(0);
  pass(200);
  EXPECT_EQ(screen(), "chats");
  ui_task.openChannel(2);
  pass(200);
  EXPECT_EQ(screen(), "chats");
  ui_task.openDM(alice.key());
  pass(200);
  EXPECT_EQ(screen(), "chats");

  // Allowed Family channel opens and transmits a message.
  sent();
  ui_task.openChannel(1);
  pass(300);
  EXPECT_EQ(screen(), "thread");
  sim_open("compose@hello family");
  pass(150);
  sim_open("send");
  family.listen(2000);
  ASSERT_FALSE(family.heard.empty());
  EXPECT_NE(family.heard.back().find("hello family"), std::string::npos);

  // Settings & Quick messages stay visible read-only; mutations are blocked.
  the_mesh.savePrefs();
  pass(200);
  const std::string prefs_before = readFile("/prefs.json");
  ui_task.showQuickMsgs();
  pass(200);
  EXPECT_EQ(screen(), "quick");
  ui_task.quickEdit(0);
  pass(150);
  ui_task.setBrightnessPct(10, true);
  ui_task.setTapWake(false);
  ui_task.nodeNamePopup();
  ui_task.factoryResetStep(1);
  ui_task.showAdminPick();
  ui_task.openAdmin(alice.key());
  pass(300);
  EXPECT_EQ(readFile("/prefs.json"), prefs_before);

  // Pocket lock uses the slide bar (no parent PIN prompt) while Kid mode is active.
  ui_task.simLock(true);
  pass(200);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_TRUE(there("slide to unlock"));
  EXPECT_FALSE(there("Enter PIN"));
  ui_task.simLock(false);
  pass(200);
  EXPECT_FALSE(ui_task.locked());

  // Unlock Kid Mode via parent PIN keypad popup on Settings > Display.
  openScreen("settings");
  tap("Display");
  for (int i = 0; i < 20 && !there("Kid mode") && sim_scroll(80) > 0; i++) pass(60, 20);
  EXPECT_TRUE(there("Kid mode"));
  for (int i = 0; i < 5 && !there("Family") && sim_scroll(80) > 0; i++) pass(60, 20);
  EXPECT_TRUE(there("Kid channel"));
  EXPECT_TRUE(there("Family"));

  ui_task.kidPinPopup();
  pass(200);
  EXPECT_TRUE(there("Enter PIN"));

  // Wrong PIN keeps Kid mode active.
  for (const char* d : { "1", "1", "1", "1", LV_SYMBOL_OK }) {
    ui_task.kidPinKey(d);
    pass(50);
  }
  EXPECT_TRUE(ui_task.kidModeActive());

  // Right PIN disables Kid mode on explicit OK submission.
  for (const char* d : { "4", "3", "2", "1", LV_SYMBOL_OK }) {
    ui_task.kidPinKey(d);
    pass(50);
  }
  pass(300);
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_EQ(get("lock.kid"), "off");

  // Without a PIN, CLI refuses set lock.kid on; even if a stale kid_mode=1
  // flag exists in memory, setting a regular Screen PIN must clear kid_mode
  // rather than silently locking the device.
  ASSERT_EQ(cli("set lock.pin "), "OK");
  EXPECT_EQ(cli("set lock.kid on"), "Error, set Screen PIN first");
  the_mesh.getNodePrefs()->kid_mode = 1;
  EXPECT_FALSE(ui_task.kidModeActive());
  ui_task.pinSetupPopup();
  pass(200);
  for (const char* d : { "5", "6", "7", "8", LV_SYMBOL_OK, "5", "6", "7", "8", LV_SYMBOL_OK }) {
    ui_task.pinSetupKey(d);
    pass(50);
  }
  pass(300);
  EXPECT_FALSE(ui_task.kidModeActive());
  EXPECT_EQ(get("lock.kid"), "off");
  EXPECT_TRUE(ui_task.screenUnlockNeedsPin());

  // One-step enable: with no PIN set yet and a Kid channel picked, toggling
  // Kid mode on opens PIN setup and activates Kid mode once confirmed.
  ASSERT_EQ(cli("set lock.pin "), "OK");
  EXPECT_FALSE(ui_task.kidModeActive());
  ui_task.kidModeSwitch(nullptr, true);
  pass(200);
  for (const char* d : { "2", "4", "6", "8", LV_SYMBOL_OK, "2", "4", "6", "8", LV_SYMBOL_OK }) {
    ui_task.pinSetupKey(d);
    pass(50);
  }
  pass(300);
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_EQ(get("lock.kid"), "on");
  EXPECT_FALSE(ui_task.screenUnlockNeedsPin());

  // 5-try lockout inside LVGL kidPinKey, blocked kidPinPopup, then unlock after 30 s.
  ui_task.kidPinPopup();
  pass(200);
  for (int attempt = 0; attempt < 5; attempt++) {
    for (const char* d : { "9", "9", "9", "9", LV_SYMBOL_OK }) {
      ui_task.kidPinKey(d);
      pass(30);
    }
  }
  EXPECT_TRUE(ui_task.kidModeActive());
  ui_task.navClosePopup();
  pass(100);
  // Opening kidPinPopup while blocked refuses and shows wait toast.
  ui_task.kidPinPopup();
  pass(150);
  EXPECT_FALSE(there("Enter PIN"));
  pass(31000, 1000);
  ui_task.kidPinPopup();
  pass(200);
  EXPECT_TRUE(there("Enter PIN"));
  for (const char* d : { "2", "4", "6", "8", LV_SYMBOL_OK }) {
    ui_task.kidPinKey(d);
    pass(40);
  }
  pass(200);
  EXPECT_FALSE(ui_task.kidModeActive());

  // Channel picker popup + ENABLE_NO_CHANNEL + ENABLE_OK with existing PIN.
  ui_task.kidChannelPopup();
  pass(200);
  EXPECT_TRUE(there("Family"));
  ui_task.kidChannelPick(NodePrefs::NO_CHANNEL);
  pass(150);
  ui_task.kidModeSwitch(nullptr, true);
  pass(150);
  EXPECT_FALSE(ui_task.kidModeActive());
  ui_task.kidChannelPopup();
  pass(200);
  ui_task.kidChannelPick(1);
  pass(150);
  ui_task.kidModeSwitch(nullptr, true);
  pass(200);
  EXPECT_TRUE(ui_task.kidModeActive());

  family.remove();
  other.remove();
  alice.remove();
}

TEST_F(LvglKidMode, FuzzWalkEveryScreenPreservesPrefsAndBlocksLeaks) {
  pass(9000);   // past the 8 s boot window where holding side button enters CLI rescue
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();

  FakeNode alice(611, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode lounge(612, "Lounge");
  ASSERT_EQ(lounge.add(ADV_ROOM), RESP_OK);
  FakeNode hill(613, "Hill");
  ASSERT_EQ(hill.add(ADV_REPEATER), RESP_OK);
  cli("fakegps 50.0614,19.9372");
  pass(200);
  ui_task.core().waypoints.add(50061400, 19937200, deviceTime(), "HomeWP");

  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.pin 839274"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(200);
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
  const int wp_before = ui_task.core().waypoints.count();
  const bool bt_before = ui_task.isBluetoothEnabled();
  const bool gps_before = ui_task.core().gpsEnabled();
  const int pub_hist_before = ui_task.core().history.histCountForChannel(0);
  const int other_hist_before = ui_task.core().history.histCountForChannel(2);
  const int dm_hist_before = ui_task.core().history.dmHistCountForContact(alice.key());

  static const char* const SCREENS[] = {
    "home", "chats", "settings", "nearby", "wifi", "clock", "radio", "scopes",
    "repeater", "bot", "storage", "diag", "compass", "gallery", "quick", "sos",
    "ota", "battery", "backup", "map", "nodesmap", "gps", "page0", "page1",
    "page2", "page3", "page4", "page5", "page6", "page7", "page8", "page9",
    "page10", "page11", "page12", "maptools", "routes", "areas", "regions"
  };

  std::mt19937 rng(0x4B1D0002u);
  auto pressable = [&](int& x, int& y) -> bool {
    struct Find { std::vector<lv_obj_t*> v; } f;
    auto walk = [](lv_obj_t* o, void* u) -> lv_obj_tree_walk_res_t {
      if (lv_obj_is_hidden(o)) return LV_OBJ_TREE_WALK_SKIP_CHILDREN;
      if (lv_obj_is_clickable(o) && lv_obj_get_parent(o) && lv_obj_is_visible(o)) ((Find*)u)->v.push_back(o);
      return LV_OBJ_TREE_WALK_NEXT;
    };
    lv_obj_tree_walk(lv_layer_top(), walk, &f);
    if (f.v.empty() || rng() % 4 == 0) lv_obj_tree_walk(lv_screen_active(), walk, &f);
    if (f.v.empty()) return false;
    lv_area_t a;
    lv_obj_get_coords(f.v[rng() % f.v.size()], &a);
    x = LV_CLAMP(0, (a.x1 + a.x2) / 2, SimLcdDisplay::W - 1);
    y = LV_CLAMP(0, (a.y1 + a.y2) / 2, SimLcdDisplay::H - 1);
    return true;
  };

  int msg_seq = 0;
  for (const char* scr : SCREENS) {
    openScreen(scr);
    std::string trace = std::string(scr) + ":";
    for (int step = 0; step < 16; step++) {
      const uint32_t k = rng() % 30;
      if (k == 0) { trace += " side"; sim_lcd_button(); pass(120, 20); }
      else if (k == 1) { trace += " sidehold"; sim_lcd_button_hold(); pass(120, 20); }
      else if (k == 2) { trace += " top"; sim_wake_button(); pass(120, 20); }
      else if (k < 6) {
        int x0 = (int)(rng() % SimLcdDisplay::W), y0 = (int)(rng() % SimLcdDisplay::H);
        int y1 = (int)(rng() % SimLcdDisplay::H);
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "swipe %d %d %d %d 180", x0, y0, x0, y1);
        trace += std::string(" ") + cmd;
        ASSERT_EQ(cli(cmd), "OK") << trace;
        pass(240, 20);
      } else {
        int x = (int)(rng() % SimLcdDisplay::W), y = (int)(rng() % SimLcdDisplay::H);
        pressable(x, y);
        int ms = (rng() % 5 == 0) ? 700 : 80;
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "tap %d %d %d", x, y, ms);
        trace += std::string(" ") + cmd;
        ASSERT_EQ(cli(cmd), "OK") << trace;
        pass(ms + 120, 20);
      }
      if (step == 4) other.say("Bob", "blocked " + std::to_string(++msg_seq));
      if (step == 8) alice.dm("blocked dm " + std::to_string(++msg_seq));
      if (step == 12) lounge.post(alice.key(), "blocked room " + std::to_string(++msg_seq));
      if (step == 14) family.say("Mom", "allowed " + std::to_string(++msg_seq));
    }
    if (ui_task.locked()) { ui_task.simLock(false); pass(150, 20); }
    ui_task.navClosePopup();
    pass(300, 20);
    the_mesh.savePrefs();
    pass(50, 20);

    EXPECT_TRUE(ui_task.kidModeActive()) << trace;
    EXPECT_EQ(readFile("/prefs.json"), prefs_before) << trace;
    EXPECT_EQ(the_mesh.getNumContacts(), contacts_before) << trace;
    EXPECT_EQ(ui_task.core().waypoints.count(), wp_before) << trace;
    EXPECT_EQ(ui_task.isBluetoothEnabled(), bt_before) << trace;
    EXPECT_EQ(ui_task.core().gpsEnabled(), gps_before) << trace;
    EXPECT_TRUE(chanctl::exists(0) && chanctl::exists(1) && chanctl::exists(2)) << trace;
    EXPECT_FALSE(chanctl::exists(3)) << trace;
    EXPECT_TRUE(ui_task.core().sos.idle()) << trace;
    EXPECT_FALSE(ui_task.core().trail.isActive()) << trace;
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
  while (ui_task.core().waypoints.count() > 0) ui_task.core().waypoints.remove(0);
  ui_task.core().waypoints.save();
  // Unfold any chat sections that random fuzz taps toggled in RAM so later
  // shuffled tests start with all three SCR_CHATS sections expanded.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  sim_open("chats");
  pass(150);
  auto chatHas = [](const std::string& what) {
    for (int i = 0; i < 20 && sim_scroll(-80) > 0; i++) pass(30, 20);
    for (int i = 0; i < 20; i++) {
      if (there(what)) return true;
      if (sim_scroll(80) <= 0) break;
      pass(40, 20);
    }
    return there(what);
  };
  if (!chatHas("Family"))               { ui_task.chatFold(0); pass(60); }
  if (!chatHas("No conversations yet")) { ui_task.chatFold(1); pass(60); }
  if (!chatHas("Lounge"))               { ui_task.chatFold(2); pass(60); }
  family.remove();
  other.remove();
  alice.remove();
  lounge.remove();
  hill.remove();
}

TEST_F(LvglKidMode, SecurityAndWidgetRegressions) {
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();

  FakeNode alice(621, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  ui_task.core().waypoints.add(50061400, 19937200, deviceTime(), "CampWP");

  // Open a disallowed DM thread BEFORE enabling Kid mode via CLI.
  ui_task.openDM(alice.key());
  pass(200);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(200);
  ASSERT_TRUE(ui_task.kidModeActive());
  // CLI enable evicted the disallowed DM thread cleanly to Home.
  EXPECT_EQ(screen(), "home");
  EXPECT_FALSE(there("Alice"));

  // CLI channel reassignment while viewing Family evicts back to Home.
  ui_task.openChannel(1);
  pass(200);
  EXPECT_EQ(screen(), "thread");
  ASSERT_EQ(cli("set lock.kid.channel Other"), "OK");
  pass(200);
  EXPECT_EQ(screen(), "home");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  pass(150);

  // Flashlight is blocked in Kid mode.
  ui_task.showFlashlight();
  pass(100);
  EXPECT_FALSE(ui_task.flashlightOn());

  // setFrontValue over CLI works while Kid mode is active and does NOT hijack Home into Settings.
  ASSERT_EQ(cli("set display.tap.wake off"), "OK");
  pass(250);
  EXPECT_EQ(get("display.tap.wake"), "Off");
  EXPECT_FALSE(there("Tap to wake"));   // stayed on Home, not hijacked to SCR_SETTINGS_NAV
  ASSERT_EQ(cli("set display.tap.wake on"), "OK");

  // NavMap target selection and Live Share target change are blocked in Kid mode.
  const uint8_t share_ch_before = the_mesh.getNodePrefs()->loc_share_channel_idx;
  ui_task.navPick((1 << 8) | 0);   // T_WAYPOINT slot 0
  EXPECT_FALSE(the_mesh.getNodePrefs()->locator_has_target);
  ui_task.navSetShareTarget(0);
  EXPECT_EQ(the_mesh.getNodePrefs()->loc_share_channel_idx, share_ch_before);

  // Opening kidPinPopup then locking & unlocking cleans up without crashing or dangling pointers.
  ui_task.kidPinPopup();
  pass(150);
  ui_task.simLock(true);
  pass(150);
  ui_task.simLock(false);
  pass(150);
  ui_task.kidPinPopup();
  pass(150);
  EXPECT_TRUE(there("Enter PIN"));
  ui_task.navClosePopup();
  pass(150);

  // Bot Log tab hides prior replies behind Disabled in Kid mode.
  ui_task.showBot();
  pass(150);
#ifdef BOT_LOG
  ui_task.botTab(botcfg::TAB_LOG);
  pass(150);
  EXPECT_TRUE(there("Disabled"));
#endif

  // Removing the assigned Kid channel fails closed and evicts an open thread on LVGL.
  ui_task.openChannel(1);
  pass(150);
  EXPECT_EQ(screen(), "thread");
  ASSERT_TRUE(chanctl::remove(1));
  pass(150);
  EXPECT_EQ(screen(), "home");
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_EQ(ui_task.core().kidAllowedChannel(), (uint8_t)NodePrefs::NO_CHANNEL);

  while (ui_task.core().waypoints.count() > 0) ui_task.core().waypoints.remove(0);
  ui_task.core().waypoints.save();
  family.remove();
  other.remove();
  alice.remove();
}

TEST_F(LvglKidMode, LifecycleLockAndRemoteCliRegressions) {
  FakeChannel family(1, "Family", 0x33);
  family.setUp();
  FakeNode remote(631, "RemoteAdmin");
  remote.answer = false;
  ASSERT_EQ(remote.add(ADV_CHAT, 0, 0, 0x10), RESP_OK);   // CONTACT_FLAG_REMOTE_CLI

  // 1. Open SOS sheet is evicted cleanly when Kid mode turns on via CLI.
  ui_task.sosSheet();
  pass(150);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(200);
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_TRUE(ui_task.core().sos.idle());
  EXPECT_FALSE(there("slide for SOS"));

  // 2. Remote LoRa CLI cannot inject touch/tap/swipe/input on LVGL (both Kid ON and Kid OFF).
  auto askRemote = [&](const char* cmd, uint32_t ts) -> std::string {
    remote.commands.clear();
    remote.cliCmd(cmd, ts);
    pass(800, 50);
    remote.serve();
    return remote.commands.empty() ? std::string() : remote.commands.back();
  };
  const uint32_t base_ts = deviceTime() + 10;
  EXPECT_EQ(askRemote("input", base_ts + 1), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("tap 160 120", base_ts + 2), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("touch 160 120", base_ts + 3), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("swipe 10 120 300 120", base_ts + 4), "Error, only over USB or Bluetooth");
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  EXPECT_EQ(askRemote("input", base_ts + 5), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("tap 160 120", base_ts + 6), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("touch 160 120", base_ts + 7), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("swipe 10 120 300 120", base_ts + 8), "Error, only over USB or Bluetooth");
  ASSERT_EQ(cli("set lock.kid on"), "OK");

  // 3. Stale lock screen rebuilds synchronously when CLI toggles Kid mode while locked:
  //    Kid ON -> slide bar; CLI set lock.kid off -> PIN pad (no slide bypass!);
  //    CLI set lock.kid on -> back to slide bar.
  ui_task.simLock(true);
  pass(150);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_TRUE(there("slide to unlock"));
  EXPECT_FALSE(there("Enter PIN"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_FALSE(there("slide to unlock"));
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_TRUE(there("slide to unlock"));
  ui_task.simSleep(false);
  ui_task.simLock(false);
  pass(150);

  // 4. Opening kidPinPopup then disabling Kid mode via CLI closes the stale popup cleanly.
  ui_task.kidPinPopup();
  pass(150);
  EXPECT_TRUE(there("Enter PIN"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_FALSE(there("Enter PIN"));

  // 5. Re-enable Kid mode from Route map-pick mode: kidEvict clears _route_pick,
  //    openMap stays clean, and routeMapTap is blocked; gpsAsked / galleryGpx stay blocked.
  FakeNode hill(632, "HillRep");
  ASSERT_EQ(hill.add(ADV_REPEATER), RESP_OK);
  ui_task.core().route.clear();
  ui_task.openMap(false, true);
  pass(150);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  ui_task.openMap(true);
  pass(150);
  ui_task.routeMapTap(hill.key(), ADV_TYPE_REPEATER);
  pass(100);
  EXPECT_EQ(ui_task.core().route.count(), 0);
  openScreen("home");
  if (ui_task.core().gpsAvailable()) {
    ASSERT_EQ(cli("set gps off"), "OK");
    pass(100);
    EXPECT_TRUE(ui_task.gpsAsked(UITask::GA_CENTRE));
    EXPECT_FALSE(there("Turn on GPS"));
  }
  ui_task.galleryGpx(0);
  pass(150);
  EXPECT_NE(screen(), "map");

  hill.remove();
  remote.remove();
  family.remove();
}

TEST_F(LvglKidMode, StructuralTeardownAndRingOverlayRegressions) {
  FakeChannel family(1, "Family", 0x33);
  family.setUp();
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");

  // 1. Incoming SOS ring overlay + active outgoing SOS are torn down synchronously
  //    inside kidModeSwitch() so sosCloseIfIdle() and ClockRingEnded clear both.
  ui_task.core().startSos();
  EXPECT_FALSE(ui_task.core().sos.idle());
  ui_task.core().clock.ringSos("SOS: Alice");
  pass(150);
  EXPECT_TRUE(there("SOS: Alice"));

  ui_task.kidModeSwitch(nullptr, true);
  // Synchronously idle before next tick:
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_TRUE(ui_task.core().sos.idle());
  EXPECT_FALSE(ui_task.core().clock.isSosRinging());
  pass(150);
  EXPECT_FALSE(there("SOS: Alice"));

  // 2. Non-SOS timer ring stays visible above rebuilt lock overlay when CLI toggles Kid mode.
  ui_task.simLock(true);
  pass(150);
  ui_task.core().clock.startTimer(50);
  pass(200);
  EXPECT_TRUE(there("Timer done"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(there("Timer done"));
  // Real touch on Dismiss proves clockview::s_ring is on top of s_lock (not occluded).
  tap("Dismiss");
  pass(150);
  EXPECT_FALSE(ui_task.core().clock.isRinging());
  EXPECT_FALSE(there("Timer done"));
  ui_task.simLock(false);
  pass(150);

  family.remove();
}

TEST_F(LvglKidMode, TransitionEdgeStateMachineFuzz) {
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(651, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode hill(652, "HillRep");
  ASSERT_EQ(hill.add(ADV_REPEATER), RESP_OK);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  pass(150);

  uint8_t fam_secret[16], fam_hash[32], oth_secret[16], oth_hash[32];
  memset(fam_secret, 0x33, sizeof(fam_secret));
  memset(oth_secret, 0x44, sizeof(oth_secret));
  mesh::Utils::sha256(fam_hash, sizeof(fam_hash), fam_secret, sizeof(fam_secret));
  mesh::Utils::sha256(oth_hash, sizeof(oth_hash), oth_secret, sizeof(oth_secret));

  std::mt19937 rng(0x4B1D0005u);
  for (int iter = 0; iter < 20; iter++) {
    const uint32_t act = rng() % 8;
    if (act == 0 && !ui_task.kidModeActive()) {
      ui_task.core().startSos();
    } else if (act == 1) {
      ui_task.core().clock.ringSos("SOS: Alice");
    } else if (act == 2) {
      ui_task.openMap(false, true);
    } else if (act == 3) {
      ui_task.simLock(!ui_task.locked());
    } else if (act == 4 && ui_task.kidModeActive()) {
      ui_task.kidPinPopup();
    } else if (act == 5) {
      if (!ui_task.kidModeActive()) {
        if (!chanctl::exists(1)) family.setUp();
        if (!ui_task.core().kidChannelExists()) ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
        ui_task.kidModeSwitch(nullptr, true);
        EXPECT_TRUE(ui_task.kidModeActive()) << "iter=" << iter;
        EXPECT_TRUE(ui_task.core().sos.idle()) << "iter=" << iter;
        EXPECT_FALSE(ui_task.core().clock.isSosRinging()) << "iter=" << iter;
      } else {
        ASSERT_EQ(cli("set lock.kid off"), "OK");
      }
    } else if (act == 6) {
      if (!chanctl::exists(1)) family.setUp();
      if (!chanctl::exists(2)) other.setUp();
      const char* target = the_mesh.getNodePrefs()->kid_channel_idx == 1 ? "Other" : "Family";
      ASSERT_EQ(cli(std::string("set lock.kid.channel ") + target), "OK");
      if (ui_task.kidModeActive()) {
        EXPECT_FALSE(ui_task.core().clock.isSosRinging()) << "iter=" << iter;
      }
    } else {
      const bool removed_kid_ch = ui_task.kidModeActive() && the_mesh.getNodePrefs()->kid_channel_idx == 1;
      family.remove();
      pass(50);
      if (ui_task.kidModeActive() && the_mesh.getNodePrefs()->kid_channel_idx == NodePrefs::NO_CHANNEL) {
        EXPECT_EQ(ui_task.core().kidAllowedChannel(), (uint8_t)NodePrefs::NO_CHANNEL) << "iter=" << iter;
      }
      if (removed_kid_ch) {
        EXPECT_FALSE(ui_task.core().clock.isSosRinging()) << "iter=" << iter;
      }
      family.setUp();
      if (!ui_task.kidModeActive()) ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
    }

    sent();
    pass(120, 40);
    if (ui_task.kidModeActive()) {
      const uint8_t allowed = ui_task.core().kidAllowedChannel();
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

  ui_task.simLock(false);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  if (!ui_task.core().sos.idle()) ui_task.core().stopSos();
  ui_task.core().clock.endRing();
  pass(150);
  hill.remove();
  alice.remove();
  other.remove();
  family.remove();
}

TEST_F(LvglKidMode, WidgetSnapBackPinZeroingAndZOrderInvariants) {
  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(661, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set sos.channels Family"), "OK");
  pass(150);

  // 1. rebuildLockOverlay() keeps sosview::s_view on top of s_lock (not occluded).
  ui_task.simLock(true);
  pass(100);
  ui_task.sosSheet();
  pass(100);
  ASSERT_TRUE(there("Emergency SOS"));
  ASSERT_EQ(cli("set lock.pin "), "OK");   // triggers rebuildLockOverlay()
  pass(150);
  ASSERT_TRUE(there("Emergency SOS"));
  tap("Cancel");   // real touch hits SOS Cancel, proving s_view stays above s_lock
  pass(150);
  EXPECT_FALSE(there("Emergency SOS"));
  ui_task.simLock(false);
  pass(100);

  // 2. Removing an unrelated channel while Kid mode is active does not evict
  //    Settings / PIN popup / Map.
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  ui_task.showSettings();
  pass(150);
  EXPECT_TRUE(there("Settings"));
  other.remove();
  pass(150);
  EXPECT_TRUE(there("Settings"));   // still on Settings, not evicted to Home

  // 3. Disabling Kid mode via CLI while on SCR_SETTINGS refreshes Settings cleanly.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(there("Settings"));

  // 4. Allowed-channel options popup keeps open and snaps back choices via real widget tap.
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  ui_task.channelMenu(1);
  pass(150);
  EXPECT_TRUE(there("Alerts"));
  const uint8_t mel_before = chanctl::melody(the_mesh.getNodePrefs(), 1);
  tap("Default");   // opens Sound choice sheet (last "Default" label in popup)
  pass(120);
  ASSERT_TRUE(there("Melody 1"));
  tap("Melody 1");
  pass(150);
  EXPECT_EQ(chanctl::melody(the_mesh.getNodePrefs(), 1), mel_before);
  EXPECT_TRUE(there("Alerts"));   // popup stayed open and snapped back
  EXPECT_TRUE(there("Default"));
  ui_task.navClosePopup();
  pass(100);

  // 5. Background screen rebuild while PIN-locked must NOT wipe mid-entry lock PIN.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ui_task.core().markAllRead();
  sim_open("chats");
  pass(150);
  ui_task.simLock(true);
  pass(150);
  ASSERT_TRUE(ui_task.locked());
  ui_task.pinKey("4");
  ui_task.pinKey("3");
  alice.dm("bg rebuild while locked");
  pass(250);
  ui_task.pinKey("2");
  ui_task.pinKey("1");
  ui_task.pinKey(LV_SYMBOL_OK);
  pass(150);
  EXPECT_FALSE(ui_task.locked());

  // 6. Live Share HUD hides "LIVE" while Kid mode suppresses a blocked target.
  ASSERT_EQ(cli("set share.to Public"), "OK");
  ASSERT_EQ(cli("set share on"), "OK");
  ui_task.openMap(true);
  pass(250);
  EXPECT_TRUE(there("LIVE"));
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.openMap(true);
  pass(250);
  EXPECT_FALSE(there("LIVE"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share off"), "OK");

  // 7. Leaving Map mid-area-selection then enabling Kid mode must not UAF/crash.
  ui_task.openMap(true);
  pass(150);
  ui_task.areaSelectBegin();
  pass(100);
  ui_task.showSettings();
  pass(150);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  EXPECT_FALSE(ui_task.areaSelecting());
  ASSERT_EQ(cli("set lock.kid off"), "OK");

  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(150);
  ui_task.core().deleteMessages(alice.key());
  alice.remove();
  family.remove();
}

TEST_F(LvglKidMode, ChatListAndMapLiveRegressions) {
  static const char* kStar = "\xEF\x80\x85";   // UI_SYMBOL_STAR
  static const char* kMute = "\xEF\x9A\xA9";   // UI_SYMBOL_MUTE
  const std::string star_other = std::string(kStar) + " Other";
  const std::string star_alice = std::string(kStar) + " Alice";
  const std::string star_club  = std::string(kStar) + " ClubRoom";

  auto scrollTop = []() {
    for (int i = 0; i < 30 && sim_scroll(-80) > 0; i++) pass(40, 20);
  };
  auto scrollBottom = []() {
    for (int i = 0; i < 30 && sim_scroll(80) > 0; i++) pass(40, 20);
  };
  auto findInChats = [&](const std::string& what) -> bool {
    scrollTop();
    for (int step = 0; step < 30; step++) {
      if (there(what)) return true;
      if (sim_scroll(80) <= 0) break;
      pass(60, 20);
    }
    return there(what);
  };

  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(671, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode plain_room(672, "PlainRoom");
  ASSERT_EQ(plain_room.add(ADV_ROOM), RESP_OK);
  FakeNode club_room(673, "ClubRoom");
  ASSERT_EQ(club_room.add(ADV_ROOM), RESP_OK);
  pass(150);

  NodePrefs* p = the_mesh.getNodePrefs();
  chanctl::setFavourite(p, 2, true);
  chanctl::setNotif(p, 2, chanctl::NOTIF_MUTED);
  contactctl::setFavourite(alice.key(), true);
  contactctl::setNotif(p, alice.key(), contactctl::NOTIF_MUTED);
  contactctl::setFavourite(club_room.key(), true);
  alice.dm("hello dm");
  pass(5000, 500);   // let incoming-DM banner auto-dismiss so it cannot intercept taps or match there()

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set chats.rooms All"), "OK");
  ASSERT_EQ(cli("set contacts.fav.first on"), "OK");

  // 1. Kid OFF baseline: unfold any sections folded by an earlier shuffled test,
  //    then verify star/mute indicators and fav-first room ordering.
  sim_open("chats");
  pass(250);
  if (!findInChats("Other"))     { ui_task.chatFold(0); pass(150); }
  if (!findInChats("Alice"))     { ui_task.chatFold(1); pass(150); }
  if (!findInChats("PlainRoom")) { ui_task.chatFold(2); pass(150); }
  EXPECT_TRUE(findInChats(star_other));
  EXPECT_TRUE(findInChats(star_alice));
  EXPECT_TRUE(findInChats(star_club));
  EXPECT_TRUE(findInChats(kMute));
  scrollBottom();
  int x = 0, y_club_off = -1, y_plain_off = -1;
  ASSERT_TRUE(where("ClubRoom", x, y_club_off));
  ASSERT_TRUE(where("PlainRoom", x, y_plain_off));
  EXPECT_LT(y_club_off, y_plain_off);

  // 2. Kid ON: blocked channels/rooms suppress star/mute indicators, DIRECT
  //    hides DM correspondents behind "Disabled", ROOMS stay in neutral order,
  //    and chats.rooms=Favourites hides blocked rooms.
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  sim_open("chats");
  pass(250);
  EXPECT_TRUE(findInChats("Other"));
  EXPECT_FALSE(findInChats("Alice"));
  EXPECT_TRUE(findInChats("Disabled"));
  EXPECT_TRUE(findInChats("ClubRoom"));
  EXPECT_TRUE(findInChats("PlainRoom"));
  EXPECT_FALSE(findInChats(star_other));
  EXPECT_FALSE(findInChats(star_alice));
  EXPECT_FALSE(findInChats(star_club));
  EXPECT_FALSE(findInChats(kMute));
  scrollBottom();
  int y_club_on = -1, y_plain_on = -1;
  ASSERT_TRUE(where("ClubRoom", x, y_club_on));
  ASSERT_TRUE(where("PlainRoom", x, y_plain_on));
  EXPECT_LT(y_plain_on, y_club_on);

  ASSERT_EQ(cli("set chats.rooms Favourites"), "OK");
  sim_open("chats");
  pass(250);
  EXPECT_FALSE(findInChats("ClubRoom"));
  EXPECT_TRUE(findInChats("No favourite rooms"));

  // 3. Live map tiles stay disarmed in Kid mode and stop immediately on activation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  sim_wifi_save("TestNet", "secret");
  ASSERT_EQ(cli("set wifi on"), "OK");
  ui_task.setLiveTiles(true);
  ui_task.openMap(true);
  pass(200);
  ASSERT_TRUE(sim_map_live_on());

  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  EXPECT_FALSE(sim_map_live_on());
  ui_task.openMap(true);
  pass(200);
  EXPECT_FALSE(sim_map_live_on());

  // Clean up test state for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set wifi.networks none"), "OK");
  ui_task.setLiveTiles(true);   // factory default (harmless with no saved WiFi)
  ASSERT_EQ(cli("set chats.rooms All"), "OK");
  chanctl::setFavourite(p, 2, false);
  chanctl::setNotif(p, 2, chanctl::NOTIF_DEFAULT);
  contactctl::setFavourite(alice.key(), false);
  contactctl::setNotif(p, alice.key(), contactctl::NOTIF_DEFAULT);
  contactctl::setFavourite(club_room.key(), false);
  ui_task.core().deleteMessages(alice.key());
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(150);
  club_room.remove();
  plain_room.remove();
  alice.remove();
  other.remove();
  family.remove();
}

TEST_F(LvglKidMode, AdminNavMapNodesAndStorageRegressions) {
  static const char* kStar = "\xEF\x80\x85";   // UI_SYMBOL_STAR
  const std::string star_alice = std::string(kStar) + " Alice";
  const std::string star_club  = std::string(kStar) + " ClubRoom";

  auto findScrolling = [](const std::string& what) -> bool {
    for (int i = 0; i < 30 && sim_scroll(-80) > 0; i++) pass(40, 20);
    for (int step = 0; step < 30; step++) {
      if (there(what)) return true;
      if (sim_scroll(80) <= 0) break;
      pass(60, 20);
    }
    return there(what);
  };

  FakeChannel family(1, "Family", 0x33);
  FakeChannel other(2, "Other", 0x44);
  family.setUp();
  other.setUp();
  FakeNode alice(681, "Alice");
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  FakeNode bob(682, "Bob");
  ASSERT_EQ(bob.add(ADV_CHAT), RESP_OK);
  FakeNode club_room(683, "ClubRoom");
  ASSERT_EQ(club_room.add(ADV_ROOM), RESP_OK);
  pass(150);

  contactctl::setFavourite(alice.key(), true);
  contactctl::setFavourite(club_room.key(), true);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set contacts.fav.first on"), "OK");
  ASSERT_EQ(cli("set share.to Alice"), "OK");

  // 1. Kid OFF baseline: Nodes Favourites filter + node detail + Map tools Send to show starred Alice.
  ui_task.showNearby();
  ui_task.setNearbyFilter(1 /* F_FAV */);
  pass(250);
  EXPECT_TRUE(findScrolling(star_alice));
  EXPECT_TRUE(findScrolling(star_club));
  EXPECT_FALSE(findScrolling("Bob"));
  ui_task.openNode(0);
  pass(200);
  EXPECT_TRUE(findScrolling("Favourite"));
  EXPECT_TRUE(findScrolling("Remove from favourites"));

  ui_task.openMap(true);
  ui_task.navToolsPopup();
  pass(200);
  EXPECT_TRUE(findScrolling(star_alice));
  ui_task.navClosePopup();
  pass(100);

  // 2. SCR_STORAGE walk closes DIR handles synchronously when kidEvict() runs.
  ui_task.showStorage();
  ASSERT_TRUE(sim_storage_walking());
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_FALSE(sim_storage_walking());
  pass(150);

  // 3. SCR_ADMIN_PICK is blocked from opening in Kid mode.
  sim_open("home");
  pass(150);
  ui_task.showAdminPick();
  pass(150);
  EXPECT_EQ(screen(), "home");

  // 4. SCR_NEARBY + SCR_NODE suppress Favourites filter, star, and favourite labels in Kid mode.
  ui_task.showNearby();
  ui_task.setNearbyFilter(1 /* F_FAV */);
  pass(250);
  EXPECT_FALSE(findScrolling("Alice"));
  EXPECT_FALSE(findScrolling("ClubRoom"));
  EXPECT_FALSE(findScrolling(kStar));
  ui_task.setNearbyFilter(0 /* F_ALL */);
  pass(250);
  EXPECT_TRUE(findScrolling("Alice"));
  EXPECT_TRUE(findScrolling("Bob"));
  EXPECT_FALSE(findScrolling(kStar));
  tap("Alice");
  pass(200);
  ASSERT_EQ(screen(), "node");
  EXPECT_FALSE(findScrolling("Favourite"));
  EXPECT_FALSE(findScrolling("Remove from favourites"));
  EXPECT_TRUE(findScrolling("Add to favourites"));

  // 5. Map tools > Live Share > Send to hides starred DM contacts & blocked target in Kid mode.
  ui_task.openMap(true);
  ui_task.navToolsPopup();
  pass(200);
  EXPECT_TRUE(findScrolling("Disabled"));
  EXPECT_FALSE(findScrolling("Alice"));
  EXPECT_FALSE(findScrolling(kStar));
  tap("Disabled");
  pass(150);
  EXPECT_TRUE(there("Disabled"));
  EXPECT_FALSE(there("Alice"));
  EXPECT_FALSE(there("Other"));
  EXPECT_FALSE(there("Public"));
  EXPECT_FALSE(there(kStar));
  tap("Disabled");   // exercises onNavShareTarget() with s_share_n == 0
  pass(150);
  EXPECT_EQ(get("share.to"), "Alice");
  ui_task.showHome();
  pass(150);

  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.openMap(true);
  ui_task.navToolsPopup();
  pass(200);
  EXPECT_TRUE(findScrolling("Family"));
  tap("Family");     // open Choice picker to verify unselected options are excluded
  pass(150);
  EXPECT_TRUE(there("Family"));
  EXPECT_FALSE(there("Alice"));
  EXPECT_FALSE(there("Other"));
  EXPECT_FALSE(there("Public"));
  EXPECT_FALSE(there(kStar));
  tap("Family");     // exercises onNavShareTarget() with s_share_n == 1
  pass(150);
  EXPECT_EQ(get("share.to"), "Family");
  ui_task.showHome();
  pass(100);

  // 6. Asleep hardware button holds in Kid mode must NOT queue a stale "Kid mode" toast for next wake.
  pass(2000, 500);   // let any prior toast expire
  ASSERT_EQ(cli("screen off"), "OK");
  pass(150);
  sim_lcd_button_hold();   // toggleMute() -> kidBlock() while _asleep == true
  pass(150);
  ASSERT_EQ(cli("screen on"), "OK");
  pass(150);
  EXPECT_FALSE(there("Kid mode"));

  // Clean up test state for --gtest_shuffle isolation.
  ui_task.showNearby();
  ui_task.setNearbyFilter(0 /* F_ALL */);
  ui_task.showHome();
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set share.to Public"), "OK");
  contactctl::setFavourite(alice.key(), false);
  contactctl::setFavourite(club_room.key(), false);
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(150);
  club_room.remove();
  bob.remove();
  alice.remove();
  other.remove();
  family.remove();
}

TEST_F(LvglKidMode, PinLockoutSleepAndBotPrivacy) {
  FakeChannel family(1, "Family", 0x91);
  FakeNode alice(910, "Alice");
  family.setUp();
  ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);

  // 1. kidPinKey() must NOT auto-unlock on the 4th digit without LV_SYMBOL_OK
  //    (closes the 0-miss Backspace brute-force lockout bypass).
  ui_task.kidPinPopup();
  pass(150);
  for (const char* d : { "4", "3", "2", "1" }) {
    ui_task.kidPinKey(d);
    pass(30);
  }
  EXPECT_TRUE(ui_task.kidModeActive());   // did NOT auto-unlock before OK
  ui_task.kidPinKey(LV_SYMBOL_BACKSPACE);
  ui_task.kidPinKey("9");
  ui_task.kidPinKey(LV_SYMBOL_OK);
  pass(50);
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_TRUE(there("4 tries left"));
  for (const char* d : { "4", "3", "2", "1", LV_SYMBOL_OK }) {
    ui_task.kidPinKey(d);
    pass(30);
  }
  pass(150);
  EXPECT_FALSE(ui_task.kidModeActive());

  // 2. pinKey() on the lock screen also requires LV_SYMBOL_OK for 4-7 digit PINs,
  //    counts misses on submit, and still auto-submits at full 8 digits.
  ui_task.simLock(true);
  pass(150);
  ASSERT_TRUE(ui_task.locked());
  for (const char* d : { "4", "3", "2", "1" }) {
    ui_task.pinKey(d);
    pass(30);
  }
  EXPECT_TRUE(ui_task.locked());   // did NOT auto-unlock before OK
  ui_task.pinKey(LV_SYMBOL_BACKSPACE);
  ui_task.pinKey("9");
  ui_task.pinKey(LV_SYMBOL_OK);
  pass(50);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_TRUE(there("4 tries left"));
  for (const char* d : { "4", "3", "2", "1", LV_SYMBOL_OK }) {
    ui_task.pinKey(d);
    pass(30);
  }
  pass(150);
  EXPECT_FALSE(ui_task.locked());

  // Full 8-digit PIN auto-submits at PIN_MAX (wrong -> miss, right -> unlock).
  ASSERT_EQ(cli("set lock.pin 12345678"), "OK");
  ui_task.simLock(true);
  pass(150);
  for (const char* d : { "9", "9", "9", "9", "9", "9", "9", "9" }) ui_task.pinKey(d);
  pass(50);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_TRUE(there("4 tries left"));
  for (const char* d : { "1", "2", "3", "4", "5", "6", "7", "8" }) ui_task.pinKey(d);
  pass(150);
  EXPECT_FALSE(ui_task.locked());

  // 3. sleep() closes active PIN popups and zeroes _pin_entry/_pin_new even when
  //    auto_lock == 0 and screenUnlockNeedsPin() == false (Kid mode active).
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);
  ASSERT_FALSE(ui_task.screenUnlockNeedsPin());
  ui_task.kidPinPopup();
  pass(150);
  ASSERT_TRUE(there("Enter PIN"));
  ui_task.kidPinKey("4");
  ui_task.kidPinKey("3");
  pass(50);
  ASSERT_EQ(cli("screen off"), "OK");
  pass(150);
  ASSERT_EQ(cli("screen on"), "OK");
  pass(150);
  EXPECT_FALSE(there("Enter PIN"));   // popup closed on sleep
  ui_task.kidPinPopup();
  pass(150);
  // If "4","3" had survived sleep(), typing "2","1",OK would unlock Kid mode.
  for (const char* d : { "2", "1", LV_SYMBOL_OK }) {
    ui_task.kidPinKey(d);
    pass(30);
  }
  EXPECT_TRUE(ui_task.kidModeActive());
  // Valid full PIN still unlocks post-sleep and resets _pin_tries for shuffle/repeat isolation.
  for (const char* d : { "4", "3", "2", "1", LV_SYMBOL_OK }) {
    ui_task.kidPinKey(d);
    pass(30);
  }
  pass(100);
  EXPECT_FALSE(ui_task.kidModeActive());

  // Regular pinSetupPopup() with auto_lock == 0 also closes & zeroes across sleep().
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(100);
  ui_task.pinSetupPopup();
  pass(150);
  for (const char* d : { "5", "6", "7", "8", LV_SYMBOL_OK }) ui_task.pinSetupKey(d);
  pass(50);
  ASSERT_TRUE(there("Once more"));
  ASSERT_EQ(cli("screen off"), "OK");
  pass(150);
  ASSERT_EQ(cli("screen on"), "OK");
  pass(150);
  EXPECT_FALSE(there("Once more"));
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");

  // 4. Bot screen header hides botReplyCount() while Kid mode is active.
  ASSERT_EQ(cli("set bot.dm on"), "OK");
  ASSERT_EQ(cli("set bot.dm.trigger hi"), "OK");
  ASSERT_EQ(cli("set bot.dm.reply yo"), "OK");
  alice.dm("hi");
  pass(1000, 100);
  ASSERT_GT(the_mesh.botReplyCount(), 0u);
  ui_task.showBot();
  pass(150);
  EXPECT_TRUE(there("sent"));
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.showBot();
  pass(150);
  EXPECT_FALSE(there("sent"));

  // Clean up for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set bot.dm off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
  ui_task.showHome();
  pass(150);
  ui_task.core().deleteMessages(alice.key());
  alice.remove();
  family.remove();
}

TEST_F(LvglKidMode, LocatorRedactionOverlaysAndCliRefresh) {
  FakeChannel family(1, "Family", 0x99);
  FakeNode alice(940, "Alice");
  family.setUp();
  ASSERT_EQ(alice.add(ADV_CHAT, 50061400, 19937200), RESP_OK);
  contactctl::setFavourite(alice.key(), true);
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");

  // 1. Locator DM/share target is redacted on SCR_MAP in Kid mode; saved waypoint stays visible.
  ui_task.core().locator.setTarget(1, alice.key(), 50061400, 19937200, "Alice");
  ASSERT_EQ(cli("set alert on"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.openMap(true);
  pass(200);
  EXPECT_FALSE(ui_task.core().locator.hasVisibleTarget());
  EXPECT_FALSE(there("Alice"));
  ui_task.core().locator.setTarget(0, nullptr, 50060000, 19930000, "Camp");
  ui_task.openMap(true);
  pass(200);
  EXPECT_TRUE(ui_task.core().locator.hasVisibleTarget());
  EXPECT_TRUE(there("Camp"));
  ui_task.core().locator.clearTarget();
  ASSERT_EQ(cli("set alert off"), "OK");

  // 2. CLI set lock.kid off refreshes SCR_NODE fav button label from Add -> Remove.
  auto findScrolling = [](const std::string& what) -> bool {
    for (int i = 0; i < 30 && sim_scroll(-80) > 0; i++) pass(40, 20);
    for (int step = 0; step < 30; step++) {
      if (there(what)) return true;
      if (sim_scroll(80) <= 0) break;
      pass(60, 20);
    }
    return there(what);
  };
  ui_task.showNearby();
  pass(200);
  tap("Alice");
  pass(200);
  ASSERT_EQ(screen(), "node");
  EXPECT_TRUE(findScrolling("Add to favourites"));
  EXPECT_FALSE(findScrolling("Remove from favourites"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(200);
  EXPECT_TRUE(findScrolling("Remove from favourites"));

  // 3. CLI set lock.pin with Kid mode OFF closes an open pinSetupPopup().
  ui_task.showHome();
  pass(100);
  ui_task.pinSetupPopup();
  pass(150);
  ASSERT_TRUE(there("New PIN"));
  ASSERT_EQ(cli("set lock.pin 5678"), "OK");
  pass(150);
  EXPECT_FALSE(there("New PIN"));

  // 4. pinSetupKey() refuses programmatic calls when _pin_setup_open is false:
  //    (a) Kid mode OFF + screen lock overlay active (kidBlock() is false, proving !_pin_setup_open works),
  //    (b) Kid mode ON + kidPinPopup active.
  ui_task.simLock(true);
  pass(150);
  ASSERT_TRUE(ui_task.locked());
  for (const char* d : { "9", "9", "9", "9", LV_SYMBOL_OK, "9", "9", "9", "9", LV_SYMBOL_OK }) {
    ui_task.pinSetupKey(d);
    pass(20);
  }
  EXPECT_TRUE(ui_task.locked());
  EXPECT_TRUE(screenlock::check(*the_mesh.getNodePrefs(), "5678"));
  EXPECT_FALSE(screenlock::check(*the_mesh.getNodePrefs(), "9999"));
  ui_task.simLock(false);
  pass(100);

  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.kidPinPopup();
  pass(150);
  for (const char* d : { "9", "9", "9", "9", LV_SYMBOL_OK, "9", "9", "9", "9", LV_SYMBOL_OK }) {
    ui_task.pinSetupKey(d);
    pass(20);
  }
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_TRUE(screenlock::check(*the_mesh.getNodePrefs(), "5678"));
  ui_task.navClosePopup();
  pass(100);

  // Clean up for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  contactctl::setFavourite(alice.key(), false);
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
  ui_task.showHome();
  pass(150);
  alice.remove();
  family.remove();
}

TEST_F(LvglKidMode, CoverageBuzzerRingZOrderAndLockSlideGuard) {
  FakeChannel family(1, "Family", 0x92);
  family.setUp();
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");

  // 1. Active buzzer melody stops on Kid mode activation in ui-lvgl too.
  ui_task.playMelody(soundctl::MEL_SOS);
  ASSERT_TRUE(ui_task.melodyPlaying());
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  EXPECT_FALSE(ui_task.melodyPlaying());

  // 2. Coverage upload and status text enforce Kid mode (non-vacuous on simulator):
  //    Kid ON -> Coverage map page shows "Not recording." and coverageUpload(true)
  //    hits kidBlock() ("Kid mode") instead of the test-build upload stub.
  auto findScrolling = [](const std::string& what) -> bool {
    for (int i = 0; i < 30 && sim_scroll(-80) > 0; i++) pass(40, 20);
    for (int step = 0; step < 30; step++) {
      if (there(what)) return true;
      if (sim_scroll(80) <= 0) break;
      pass(60, 20);
    }
    return there(what);
  };
  ASSERT_EQ(cli("set coverage on"), "OK");
  ASSERT_EQ(cli("set coverage.upload on"), "OK");
  ui_task.showSchemaSettings(settings::PG_COUNT + 5 /* PG_COVERAGE */);
  pass(200);
  EXPECT_TRUE(findScrolling("Not recording."));
  EXPECT_FALSE(ui_task.coverageUpload(true));
  pass(100);
  EXPECT_TRUE(there("Kid mode"));
  EXPECT_FALSE(there("uploads nothing"));
  // Kid OFF -> coverageUpload(true) reaches the test-build stub ("uploads nothing")
  // and Coverage map page no longer claims "Not recording." while cov_on is enabled.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(700, 100);
  EXPECT_FALSE(findScrolling("Not recording."));
  EXPECT_FALSE(ui_task.coverageUpload(true));
  pass(100);
  EXPECT_TRUE(there("uploads nothing"));
  // Paused unfinished CSV (missing #END) is NOT reported as pending upload;
  // once #END is present it IS counted (non-vacuous & order-independent under shuffle).
  ASSERT_TRUE(ui_task.core().coverage.available());
  {
    std::string dir = ui_task.core().coverage.dir();
    std::string unf = dir + "/20261113-101500.csv";
    mkdir(dir.c_str(), 0755);
    remove(unf.c_str());
    ui_task.core().coverage.pause();
    const int pend_before = ui_task.core().coverage.pending(nullptr, 0);
    FILE* f = fopen(unf.c_str(), "w");
    ASSERT_NE(f, nullptr);
    fputs("#MMCOV1,wio-l2,solo,0000\n", f);
    fclose(f);
    EXPECT_EQ(ui_task.core().coverage.pending(nullptr, 0), pend_before);
    f = fopen(unf.c_str(), "a");
    ASSERT_NE(f, nullptr);
    fputs("#END\n", f);
    fclose(f);
    EXPECT_EQ(ui_task.core().coverage.pending(nullptr, 0), pend_before + 1);
    remove(unf.c_str());
  }
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ASSERT_EQ(cli("set coverage off"), "OK");

  // 3. Alarm ring overlay preserves lock/SOS z-order and blocks occluded lock slider.
  ASSERT_EQ(cli("set lock on"), "OK");
  ui_task.simLock(true);
  pass(150);
  ASSERT_TRUE(ui_task.locked());
  ASSERT_FALSE(ui_task.screenUnlockNeedsPin());   // slide-to-unlock active in Kid mode
  int sx = 0, sy = 0;
  ASSERT_TRUE(where("slide to unlock", sx, sy));
  // Trigger a short timer ring over the lock screen.
  ui_task.core().clock.startTimer(200);
  pass(600, 50);
  ASSERT_TRUE(ui_task.ringOpen());
  // Swipe across the occluded lock slider starting on its left knob (outside Dismiss):
  // must NOT unlock the screen behind the ring overlay.
  swipe(20, sy, 300, sy, 400);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_TRUE(ui_task.ringOpen());
  ui_task.dismissRing();
  pass(150);
  EXPECT_FALSE(ui_task.ringOpen());
  // Non-vacuity: once the ring is dismissed, the same lock slider unlocks cleanly.
  swipe(20, sy, 300, sy, 600);
  EXPECT_FALSE(ui_task.locked());

  // 4. Open _nav_overlay modal popup on SCR_HOME blocks background Home horizontal swipes.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ui_task.goHome();
  pass(150);
  EXPECT_FALSE(there("Settings"));
  ui_task.advertPopup();
  pass(150);
  ASSERT_TRUE(there("Zero hop"));
  int ax = 0, ay = 0;
  ASSERT_TRUE(where("Advert", ax, ay));
  for (int i = 0; i < 3; i++) {
    swipe(230, ay, 30, ay, 300);
    pass(100);
  }
  EXPECT_TRUE(there("Zero hop"));
  ui_task.navClosePopup();
  pass(150);
  EXPECT_FALSE(there("Settings"));   // still on Clock page, did not swipe behind popup
  // Non-vacuity: once modal is closed, swiping left reaches the Apps page.
  bool reached_apps = false;
  for (int i = 0; i < 4 && !reached_apps; i++) {
    swipe(280, 120, 40, 120, 300);
    pass(150);
    reached_apps = there("Settings");
  }
  EXPECT_TRUE(reached_apps);

  // Clean up for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
  ui_task.showHome();
  pass(150);
  family.remove();
}

TEST_F(LvglKidMode, CoverageScrubCancelAndWifiOffLiveTiles) {
  // 1. CoverageRecorder::scrubForUpload() honours cooperative cancel without
  //    truncating .csv, creating a .up mark, or leaving a .tmp file behind.
  ASSERT_TRUE(ui_task.core().coverage.available());
  {
    NodePrefs* p = the_mesh.getNodePrefs();
    const int32_t saved_lat = p->cov_home_lat;
    const int32_t saved_lon = p->cov_home_lon;
    const uint8_t saved_r = p->cov_home_r;
    p->cov_home_lat = 50061400;
    p->cov_home_lon = 19937200;
    p->cov_home_r = 2;   // 500 m radius

    const char* fname = "20261116-120000.csv";
    const std::string dir = ui_task.core().coverage.dir();
    const std::string csv = dir + "/" + fname;
    const std::string up  = dir + "/20261116-120000.up";
    const std::string tmp = dir + "/20261116-120000.tmp";
    mkdir(dir.c_str(), 0755);
    remove(csv.c_str());
    remove(up.c_str());
    remove(tmp.c_str());
    FILE* f = fopen(csv.c_str(), "w");
    ASSERT_NE(f, nullptr);
    fputs("#MMCOV1,wio-l2,solo,0000\n", f);
    fputs("1790000001,50.06140,19.93720,5,1,0,0\n", f);   // inside home zone
    fputs("1790000002,50.20000,19.93720,5,1,0,0\n", f);   // outside home zone
    fputs("#END\n", f);
    fclose(f);

    bool cancel = true;
    EXPECT_EQ(ui_task.core().coverage.scrubForUpload(fname, &cancel), -2);
    struct stat st;
    EXPECT_EQ(stat(csv.c_str(), &st), 0);
    EXPECT_NE(stat(up.c_str(), &st), 0);
    EXPECT_NE(stat(tmp.c_str(), &st), 0);

    // Non-vacuity: with cancel == false, home row is scrubbed and .up mark is created
    // using an explicit pre-upload HomeZone snapshot even if _prefs changes afterward.
    const CoverageRecorder::HomeZone snap = ui_task.core().coverage.homeZone();
    p->cov_home_lat = 0;
    p->cov_home_lon = 0;
    p->cov_home_r = 0;
    cancel = false;
    EXPECT_EQ(ui_task.core().coverage.scrubForUpload(fname, snap, &cancel), 1);
    EXPECT_EQ(stat(csv.c_str(), &st), 0);
    EXPECT_EQ(stat(up.c_str(), &st), 0);
    EXPECT_NE(stat(tmp.c_str(), &st), 0);

    remove(csv.c_str());
    remove(up.c_str());
    remove(tmp.c_str());
    p->cov_home_lat = saved_lat;
    p->cov_home_lon = saved_lon;
    p->cov_home_r = saved_r;
  }

  // 2. Disabling WiFi via wifiSetAllowed(false) disarms active live map tiles immediately.
  sim_wifi_save("TestNet", "secret");
  ASSERT_EQ(cli("set wifi on"), "OK");
  ui_task.setLiveTiles(true);
  ui_task.openMap(true);
  pass(200);
  ASSERT_TRUE(sim_map_live_on());

  ui_task.wifiSetAllowed(false);
  pass(150);
  EXPECT_EQ(get("wifi"), "Off");
  EXPECT_FALSE(sim_map_live_on());

  // 3. CLI PIN rotation while LVGL lock screen has partial digits clears _pin_entry
  //    so the rotated PIN unlocks immediately without concatenating stale digits.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock.pin 1234"), "OK");
  ui_task.simLock(true);
  pass(150);
  ASSERT_TRUE(ui_task.locked());
  ui_task.pinKey("1");
  ui_task.pinKey("2");
  ASSERT_EQ(cli("set lock.pin 5678"), "OK");
  pass(150);
  EXPECT_TRUE(ui_task.locked());
  for (const char* d : { "5", "6", "7", "8", LV_SYMBOL_OK }) {
    ui_task.pinKey(d);
    pass(20);
  }
  pass(150);
  EXPECT_FALSE(ui_task.locked());

  // 4. Home > Favourites redacts blocked DM/channel slots to "Disabled",
  //    Nodes detail redacts Reset path / out_path_len / TELEM_PERM_* (and switch snap-back
  //    stays OFF without revealing real grants), and PathEditor hides learned routes in Kid mode.
  {
    FakeChannel family(1, "Family", 0x93);
    FakeNode alice(930, "Alice");
    family.setUp();
    ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
    ContactInfo* ac = the_mesh.lookupContactByPubKey(alice.key(), PUB_KEY_SIZE);
    ASSERT_NE(ac, nullptr);
    ac->out_path_len = 1;
    ac->out_path[0] = 0xCD;
    contactctl::setTelemetry(alice.key(), TELEM_PERM_BASE | TELEM_PERM_LOCATION);
    favslots::setContact(ui_task.prefsMut(), 0, alice.key());
    favslots::setChannel(ui_task.prefsMut(), 1, 1);
    const std::string saved_telem = get("telemetry.base");
    ASSERT_EQ(cli("set telemetry.base Allowed"), "OK");
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(150);

    // Home > Favourites shows Family and "Disabled", never Alice.
    ui_task.showHome();
    ui_task.setHomePage(0 /* FAVS */);
    pass(150);
    EXPECT_TRUE(there("Family"));
    EXPECT_TRUE(there("Disabled"));
    EXPECT_FALSE(there("Alice"));

    // Node detail hides Reset path, neutralizes CAN ASK FOR switches to OFF, and Route hides path.
    ui_task.showNearby();
    pass(150);
    tap("Alice");
    pass(150);
    auto hasLabel = [](const char* needle) {
      std::vector<lv_obj_t*> stack = { lv_screen_active() };
      while (!stack.empty()) {
        lv_obj_t* o = stack.back(); stack.pop_back();
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) continue;
        if (lv_obj_check_type(o, &lv_label_class)) {
          const char* txt = lv_label_get_text(o);
          if (txt && strstr(txt, needle)) return true;
        }
        uint32_t cnt = lv_obj_get_child_count(o);
        for (uint32_t i = 0; i < cnt; i++) stack.push_back(lv_obj_get_child(o, i));
      }
      return false;
    };
    EXPECT_FALSE(hasLabel("Reset path"));
    EXPECT_TRUE(hasLabel("CAN ASK FOR"));
    auto count_checked = [&](lv_obj_t* root) {
      int n = 0;
      std::vector<lv_obj_t*> q = { root };
      while (!q.empty()) {
        lv_obj_t* o = q.back(); q.pop_back();
        if (lv_obj_check_type(o, &lv_switch_class) && lv_obj_has_state(o, LV_STATE_CHECKED)) n++;
        uint32_t cnt = lv_obj_get_child_count(o);
        for (uint32_t i = 0; i < cnt; i++) q.push_back(lv_obj_get_child(o, i));
      }
      return n;
    };
    EXPECT_EQ(count_checked(lv_screen_active()), 0);
    // Tapping EVERY neutralized CAN ASK FOR switch (including granted Status & Location)
    // must snap back to OFF without revealing or mutating the real permission bits.
    std::vector<lv_obj_t*> q = { lv_screen_active() };
    std::vector<lv_obj_t*> switches;
    while (!q.empty()) {
      lv_obj_t* o = q.back(); q.pop_back();
      if (lv_obj_check_type(o, &lv_switch_class)) switches.push_back(o);
      uint32_t cnt = lv_obj_get_child_count(o);
      for (uint32_t i = 0; i < cnt; i++) q.push_back(lv_obj_get_child(o, i));
    }
    ASSERT_EQ(switches.size(), 3u);
    for (lv_obj_t* sw : switches) {
      lv_obj_add_state(sw, LV_STATE_CHECKED);
      lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
      pass(50);
      EXPECT_FALSE(lv_obj_has_state(sw, LV_STATE_CHECKED));
    }
    EXPECT_EQ(contactctl::telemetry(*ac), (uint8_t)(TELEM_PERM_BASE | TELEM_PERM_LOCATION));

    // Route view must not expose Alice's learned hop path in Kid mode.
    ui_task.showRoute(alice.key());
    pass(150);
    EXPECT_FALSE(ui_task.core().route.hasStoredPath());
    EXPECT_EQ(ui_task.core().route.count(), 0);

    // Clean up test state.
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    ASSERT_EQ(cli("set lock.pin "), "OK");
    ASSERT_EQ(cli("set lock.kid.channel none"), "OK");
    ASSERT_EQ(cli(("set telemetry.base " + saved_telem).c_str()), "OK");
    favslots::clear(ui_task.prefsMut(), 0);
    favslots::clear(ui_task.prefsMut(), 1);
    contactctl::setTelemetry(alice.key(), 0);
    ac->out_path_len = OUT_PATH_UNKNOWN;
    ui_task.showHome();
    pass(150);
    alice.remove();
    family.remove();
  }

  // Clean up for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ui_task.wifiSetAllowed(true);
  ASSERT_EQ(cli("set wifi.networks none"), "OK");
  ui_task.setLiveTiles(true);
  ui_task.showHome();
  pass(150);
}

// Canary privacy walk (LVGL), remote WiFi CLI guards, timer-leak,
// sleep mid-WiFi scan/test, credential zeroing, Backup secret cleanup, WiFi arbiter fuzz).
TEST_F(LvglKidMode, CanaryPrivacyTimerLeakAndWifiBackupHygieneOracles) {
  const NodePrefsFields saved_prefs = *the_mesh.getNodePrefs();
  const uint8_t saved_bot_slot = sim_bot_ch_slot();

  // ── 1. Canary Privacy-Leak Screen-Walk Oracle (LVGL) ───────────────────────
  FakeChannel family(1, "Family", 0x94);
  FakeChannel blocked_ch(2, "CNRY_CH2", 0x95);
  family.setUp();
  blocked_ch.setUp();
  FakeNode blocked_dm(950, "CNRY_DM");
  FakeNode blocked_rm(951, "CNRY_RM");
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
  ui_task.setBluetooth(true);
  favslots::setContact(p, 0, blocked_dm.key());
  favslots::setChannel(p, 1, 1);
  favslots::setChannel(p, 2, 2);
  sim_wifi_save("CNRY_NET", "CNRY_WIFIPW");

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(150);

  auto anyLabelContains = [](const char* needle) {
    for (lv_obj_t* root : { lv_screen_active(), lv_layer_top() }) {
      if (!root) continue;
      std::vector<lv_obj_t*> st = { root };
      while (!st.empty()) {
        lv_obj_t* o = st.back(); st.pop_back();
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) continue;
        if (lv_obj_check_type(o, &lv_label_class)) {
          const char* txt = lv_label_get_text(o);
          if (txt && strstr(txt, needle)) return true;
        }
        uint32_t cnt = lv_obj_get_child_count(o);
        for (uint32_t i = 0; i < cnt; i++) st.push_back(lv_obj_get_child(o, i));
      }
    }
    return false;
  };
  const char* const SECRET_CANARIES[] = {
    "CNRY_BTRG", "CNRY_BRPL", "CNRY_B2TRG", "CNRY_B2RPL",
    "CNRY_RTRG", "CNRY_RRPL", "CNRY_DTRG", "CNRY_DRPL",
    "CNRY_SOSM", "CNRY_SOSA", "CNRY_WIFIPW", "654321",
  };
  const char* const TARGET_CANARIES[] = { "CNRY_CH2", "CNRY_RM", "CNRY_DM" };
  auto assertNoCanaries = [&](const char* where, bool check_targets) {
    for (const char* c : SECRET_CANARIES) EXPECT_FALSE(anyLabelContains(c)) << "Leaked " << c << " on " << where;
    if (check_targets) {
      for (const char* c : TARGET_CANARIES) EXPECT_FALSE(anyLabelContains(c)) << "Leaked " << c << " on " << where;
    }
  };

  // Home Favourites page.
  ui_task.showHome();
  ui_task.setHomePage(0);
  pass(150);
  assertNoCanaries("home:favs", true);

  // Bot: all tabs redacted; switches neutralized to OFF and snap back to OFF on tap;
  // CH_SLOT cannot switch from Bot 1 to Bot 2 in Kid mode.
  ui_task.showBot();
  for (int tab = 0; tab < botcfg::TAB_COUNT; tab++) {
    ui_task.botTab(tab);
    pass(100);
    assertNoCanaries("bot", true);
    if (tab == botcfg::TAB_CHANNEL || tab == botcfg::TAB_ROOM || tab == botcfg::TAB_DIRECT) {
      std::vector<lv_obj_t*> st = { lv_screen_active() };
      while (!st.empty()) {
        lv_obj_t* o = st.back(); st.pop_back();
        if (lv_obj_check_type(o, &lv_switch_class)) {
          EXPECT_FALSE(lv_obj_has_state(o, LV_STATE_CHECKED)) << "Bot switch checked on redacted tab " << tab;
          lv_obj_add_state(o, LV_STATE_CHECKED);
          lv_obj_send_event(o, LV_EVENT_VALUE_CHANGED, nullptr);
          pass(40);
          EXPECT_FALSE(lv_obj_has_state(o, LV_STATE_CHECKED)) << "Bot switch revealed ON bit on tab " << tab;
        }
        uint32_t cnt = lv_obj_get_child_count(o);
        for (uint32_t i = 0; i < cnt; i++) st.push_back(lv_obj_get_child(o, i));
      }
    }
  }
  ui_task.botTab(botcfg::TAB_CHANNEL);
  pass(80);
  {
    // Click Bot 2 buttonmatrix item on Channel tab -> must snap back to Bot 1 (slot 0).
    bool found_slot_bm = false;
    std::vector<lv_obj_t*> st = { lv_screen_active() };
    while (!st.empty()) {
      lv_obj_t* o = st.back(); st.pop_back();
      if (lv_obj_check_type(o, &lv_buttonmatrix_class)) {
        const char* b1 = lv_buttonmatrix_get_button_text(o, 1);
        if (b1 && strcmp(b1, "Bot 2") == 0) {
          found_slot_bm = true;
          lv_buttonmatrix_set_selected_button(o, 1);
          lv_buttonmatrix_set_button_ctrl(o, 1, LV_BUTTONMATRIX_CTRL_CHECKED);
          lv_obj_send_event(o, LV_EVENT_VALUE_CHANGED, nullptr);
          pass(50);
          EXPECT_EQ(sim_bot_ch_slot(), 0u);
          EXPECT_TRUE(lv_buttonmatrix_has_button_ctrl(o, 0, LV_BUTTONMATRIX_CTRL_CHECKED));
          EXPECT_FALSE(lv_buttonmatrix_has_button_ctrl(o, 1, LV_BUTTONMATRIX_CTRL_CHECKED));
        }
      }
      uint32_t cnt = lv_obj_get_child_count(o);
      for (uint32_t i = 0; i < cnt; i++) st.push_back(lv_obj_get_child(o, i));
    }
    EXPECT_TRUE(found_slot_bm);
  }

  // SOS screen: Contacts, Channels, Message, ACK word all redacted to Disabled.
  ui_task.showSos();
  pass(150);
  assertNoCanaries("sos", true);
  EXPECT_TRUE(anyLabelContains("Disabled"));

  // WiFi / Backup / Settings screens: never leak WiFi password or BLE PIN.
  ui_task.showWifi();
  pass(150);
  assertNoCanaries("wifi", false);
  ui_task.showBackup();
  pass(150);
  assertNoCanaries("backup", false);
  ui_task.showSettings();
  pass(150);
  assertNoCanaries("settings", false);
  ui_task.blePinPopup();
  pass(80);
  EXPECT_FALSE(sim_nav_overlay_open());
  assertNoCanaries("settings:blepin", false);

  // ── 2. Real XF_WIFI remote LoRa CLI guard (Kid ON and Kid OFF) ──
  FakeNode remote(952, "RemoteLvgl");
  remote.answer = false;
  ASSERT_EQ(remote.add(ADV_CHAT, 0, 0, 0x10), RESP_OK);
  pass(100);
  sent();
  uint32_t ts = deviceTime() + 20;
  auto askRemote = [&](const char* cmd) -> std::string {
    remote.commands.clear();
    remote.cliCmd(cmd, ++ts);
    pass(400, 50);
    remote.serve();
    return remote.commands.empty() ? std::string() : remote.commands.back();
  };
  ASSERT_EQ(cli("get wifi"), "> On");
  EXPECT_EQ(askRemote("set wifi off"), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("set wifi.add Evil,Pass"), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("set wifi.networks none"), "Error, only over USB or Bluetooth");
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_EQ(askRemote("set wifi off"), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("set wifi on"), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("set wifi.add Evil,Pass"), "Error, only over USB or Bluetooth");
  EXPECT_EQ(askRemote("set wifi.networks none"), "Error, only over USB or Bluetooth");
  {
    const std::string wp = askRemote("get wifi.pwd");
    EXPECT_TRUE(wp == "Error, over USB only" || wp == "Unknown command") << wp;
  }
  EXPECT_EQ(askRemote("get wifi.net.1"), "Error, over USB only");
  EXPECT_EQ(cli("get wifi"), "> On");
  remote.remove();

  // ── 3. Sleep mid-WiFi scan/test, credential zeroing, Backup clear,
  //       and LVGL timer-leak oracle across screens + freeze::take() ─────────
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock on"), "OK");
  cli("screen on");
  ui_task.simLock(false);
  ui_task.wifiSetAllowed(true);
  ui_task.showWifi();
  pass(150);

  // Mid-WiFi-scan sleep must cancel scan, release WiFi, and allow CPU doze.
  ui_task.wifiScan();
  ASSERT_TRUE(ui_task.simWifiScanning());
  ASSERT_TRUE(sim_wifi_in_use());
  ui_task.simSleep(true);
  pass(100);
  EXPECT_FALSE(ui_task.simWifiScanning());
  EXPECT_FALSE(sim_wifi_in_use());
  EXPECT_TRUE(sim_doze_ok());
  EXPECT_EQ(sim_net_radio(), 0 /* NET_OFF */);
  EXPECT_TRUE(ui_task.locked());
  ui_task.simSleep(false);
  ui_task.simLock(false);
  pass(150);

  // Sleep-engaged lock symmetry when CLI toggles lock/PIN/Kid while asleep.
  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.simSleep(true);
  pass(100);
  EXPECT_FALSE(ui_task.locked());
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.locked());
  // Symmetric: turning Kid mode back ON while still asleep clears the sleep-engaged lock.
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  EXPECT_FALSE(ui_task.locked());
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.locked());
  ui_task.simSleep(false);
  pass(100);
  EXPECT_TRUE(ui_task.locked());
  ui_task.simLock(false);
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(100);
  ui_task.simSleep(true);
  pass(100);
  EXPECT_FALSE(ui_task.locked());
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.locked());
  // Removing PIN while still asleep clears the sleep-engaged lock.
  ASSERT_EQ(cli("set lock.pin "), "OK");
  pass(100);
  EXPECT_FALSE(ui_task.locked());
  // Sleeping with auto_lock == 1 (no PIN) locks, and CLI `set lock off` while asleep unlocks
  // WITHOUT marking unseen SCR_THREAD messages read while the screen stays dark.
  ui_task.simSleep(false);
  ui_task.openChannel(1);
  pass(100);
  ASSERT_EQ(cli("set display.wake off"), "OK");
  ASSERT_EQ(cli("set lock on"), "OK");
  ui_task.simSleep(true);
  pass(100);
  EXPECT_TRUE(ui_task.locked());
  family.say("Bob", "while asleep");
  pass(200);
  ASSERT_EQ(ui_task.core().visibleChannelUnread(1), 1);
  ASSERT_EQ(cli("set lock off"), "OK");
  pass(100);
  EXPECT_FALSE(ui_task.locked());
  EXPECT_EQ(ui_task.core().visibleChannelUnread(1), 1);   // still dark: unread preserved
  ui_task.simSleep(false);
  pass(150);
  EXPECT_EQ(ui_task.core().visibleChannelUnread(1), 0);   // now visible on wake: marked read
  ASSERT_EQ(cli("set display.wake on"), "OK");
  // Manual lock + sleep with auto_lock == 1 + `set lock off` must NOT defeat a manual lock.
  ASSERT_EQ(cli("set lock on"), "OK");
  ui_task.simLock(true);
  ui_task.simSleep(true);
  pass(100);
  ASSERT_EQ(cli("set lock off"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.locked());
  ui_task.simSleep(false);
  ui_task.simLock(false);
  // Restore awake + PIN + auto_lock == 1.
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock on"), "OK");
  pass(100);

  // Mid-WiFi-save-test sleep must cancel test, zero s_wifi_test_pass & s_nets_kept,
  // clear _wifi_pass on lock, and NOT run rollback/repopulate on wake behind s_lock.
  ui_task.showWifi();
  pass(100);
  ui_task.simWifiSetFields("SleepTestNet", "SleepSecret99");
  ui_task.wifiSave();
  ASSERT_TRUE(sim_wifi_test_active());
  ASSERT_TRUE(sim_wifi_in_use());
  // Re-populate _wifi_pass after wifiSave()'s rebuild so lockScreen()'s clearing is exercised non-vacuously.
  ui_task.simWifiSetFields("SleepTestNet", "SleepSecret99");
  ASSERT_STREQ(ui_task.simWifiPassText(), "SleepSecret99");
  ui_task.simSleep(true);
  pass(100);
  EXPECT_FALSE(sim_wifi_test_active());
  EXPECT_FALSE(sim_wifi_in_use());
  EXPECT_TRUE(sim_doze_ok());
  EXPECT_STREQ(ui_task.simWifiPassText(), "");
  EXPECT_TRUE(sim_wifi_secrets_clean());
  // Wake >15 s later while still locked: pollWifiScan must not fire or repopulate password.
  pass(16000, 1000);
  ui_task.simSleep(false);
  pass(200);
  EXPECT_TRUE(ui_task.locked());
  EXPECT_STREQ(ui_task.simWifiPassText(), "");
  EXPECT_TRUE(sim_wifi_secrets_clean());
  ui_task.simLock(false);
  pass(100);

  // forgetWifi() zeroes vacated tail slot and s_nets_kept; liveEnd() zeroes populated _lv_pass.
  // Also prove SIM_PLATFORM netState() parity: opening Map with live tiles transitions
  // sim_net_radio() from NET_OFF -> NET_UP via netBegin(), then back to NET_OFF on wifiSetAllowed(false).
  ASSERT_EQ(cli("set wifi.networks none"), "OK");
  sim_wifi_save("TailNet1", "TailPass1");
  sim_wifi_save("TailNet2", "TailPass2");
  ui_task.wifiSetAllowed(true);
  ui_task.setLiveTiles(true);
  {
    struct SimServerGuard {
      SimServerGuard() {
        sim_server() = [](const char*, std::vector<uint8_t>& body) {
          body = { 0x89, 'P', 'N', 'G' };
          return 200;
        };
      }
      ~SimServerGuard() { sim_server() = nullptr; }
    } srv_guard;
    EXPECT_EQ(sim_net_radio(), 0 /* NET_OFF */);
    sim_open("map");
    pass(250);
    ASSERT_TRUE(sim_map_live_on());
    ASSERT_FALSE(sim_live_pass_zero());
    EXPECT_EQ(sim_net_radio(), 2 /* NET_UP */);
    // Hold a non-live-tile WiFi user (wifiClockHold) so syncLiveWifi()->liveEnd()
    // cannot drop WiFi on its own. Forgetting an INACTIVE saved SSID ("TailNet1") keeps the
    // active "TailNet2" connection up; forgetting the ACTIVE SSID ("TailNet2") while another
    // saved network ("TailNet1") remains must trigger netUsingSsid() -> stopAllWifiUsers().
    ui_task.wifiClockHold();
    sim_wifi_forget(1);   // forget inactive TailNet1
    EXPECT_EQ(sim_net_radio(), 2 /* NET_UP */);
    sim_wifi_save("TailNet1", "TailPass1");   // [0]=TailNet1, [1]=TailNet2 (still connected)
    sim_wifi_forget(1);   // forget active TailNet2 while TailNet1 remains
    EXPECT_EQ(sim_net_radio(), 0 /* NET_OFF */);
    // Re-add TailNet2 (restoring 2 saved networks), connect on SCR_MAP, then prove lock/sleep
    // scrubs _lv_pass and blocks CLI re-arm behind lock.
    sim_wifi_save("TailNet2", "TailPass2");
    sim_open("map");
    pass(250);
    ASSERT_TRUE(sim_map_live_on());
    EXPECT_EQ(sim_net_radio(), 2 /* NET_UP */);
    ui_task.simLock(true);
    pass(100);
    EXPECT_FALSE(sim_map_live_on());
    EXPECT_TRUE(sim_live_pass_zero());
    ASSERT_EQ(cli("set wifi on"), "OK");
    pass(100);
    EXPECT_FALSE(sim_map_live_on());
    EXPECT_TRUE(sim_live_pass_zero());
    ui_task.simLock(false);
    pass(200);
    EXPECT_TRUE(sim_map_live_on());
    // Tier-1 WiFi preemption on SCR_MAP disarms live tiles while busy (even across
    // unlockScreen(), unlocked wake(), and direct mapLiveBegin() via `set wifi on` while Tier-1
    // still owns WiFi), then mapDownloadTick() resumes them once Tier-1 WiFi becomes idle.
    ui_task.areaSelectBegin();
    pass(50);
    ui_task.areaSelectZmax(-2);
    ui_task.areaSelectDownload();
    ASSERT_TRUE(sim_wifi_in_use());
    ASSERT_FALSE(sim_map_live_on());
    ASSERT_TRUE(sim_live_pass_zero());
    // 1) unlockScreen() while awake & Tier-1 busy must not re-arm live tiles.
    ui_task.simSleep(true);
    pass(50);
    ui_task.simSleep(false);
    ui_task.simLock(false);
    pass(50);
    ASSERT_TRUE(sim_wifi_in_use());
    EXPECT_FALSE(sim_map_live_on()) << "unlockScreen() prematurely re-armed live tiles while Tier-1 WiFi busy";
    EXPECT_TRUE(sim_live_pass_zero());
    // 2) Unlocked wake() while Tier-1 busy must not re-arm live tiles.
    ui_task.simSleep(true);
    pass(50);
    ui_task.simLock(false);
    ui_task.simSleep(false);
    pass(50);
    ASSERT_TRUE(sim_wifi_in_use());
    EXPECT_FALSE(sim_map_live_on()) << "wake() prematurely re-armed live tiles while Tier-1 WiFi busy";
    EXPECT_TRUE(sim_live_pass_zero());
    // 3) Direct mapLiveBegin() via `set wifi on` while Tier-1 busy must defer instead of arming.
    ASSERT_EQ(cli("set wifi on"), "OK");
    pass(50);
    ASSERT_TRUE(sim_wifi_in_use());
    EXPECT_FALSE(sim_map_live_on()) << "mapLiveBegin() prematurely armed live tiles while Tier-1 WiFi busy";
    EXPECT_TRUE(sim_live_pass_zero());
    ui_task.mapDownloadStop();
    ui_task.mapDownloadDiscard();
    pass(150);
    EXPECT_TRUE(sim_map_live_on()) << "Live tiles stayed permanently disarmed after Tier-1 WiFi preemption";
    // Clean up the temporary area so zero areas/.job entries leak across shuffle or repeat runs.
    ui_task.mapAreaPopup(0);
    pass(50);
    tap("Delete");
    pass(50);
    tap("Delete?");
    pass(500, 50);
    ui_task.wifiSetAllowed(false);
    pass(100);
    EXPECT_FALSE(sim_map_live_on());
    EXPECT_TRUE(sim_live_pass_zero());
    EXPECT_EQ(sim_net_radio(), 0 /* NET_OFF */);
  }
  // Re-enabling WiFi while still on SCR_MAP re-arms live tiles immediately.
  ui_task.wifiSetAllowed(true);
  pass(100);
  ASSERT_TRUE(sim_map_live_on());
  ASSERT_FALSE(sim_live_pass_zero());
  // Forgetting saved WiFi networks while live tiles are armed drops credentials & zeroes _lv_pass.
  sim_wifi_forget(0);
  ASSERT_TRUE(sim_map_live_on());   // TailNet2 still saved, re-armed on SCR_MAP
  ui_task.showWifi();
  pass(100);
  ui_task.wifiForget(0);            // last network forgotten from UI within 30 s window
  EXPECT_FALSE(sim_map_live_on());
  EXPECT_TRUE(sim_live_pass_zero());
  EXPECT_TRUE(sim_wifi_secrets_clean());
  sim_open("map");                  // returning to SCR_MAP with 0 networks must stay unarmed
  pass(100);
  EXPECT_FALSE(sim_map_live_on());
  EXPECT_TRUE(sim_live_pass_zero());
  EXPECT_TRUE(sim_wifi_secrets_clean());

  // CLI `set lock.kid off` while on SCR_MAP re-arms live tiles; Kid activation zeroes Admin/Room secrets.
  sim_wifi_save("LiveNet", "LivePass99");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ContactInfo rm_ci;
  ASSERT_TRUE(MessageHistory::contactByPrefix(blocked_rm.key(), rm_ci));
  ui_task.core().rooms.login(rm_ci, "RoomLivePw");
  ui_task.core().admin.start(rm_ci);
  ui_task.core().admin.login("AdminLivePw");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.core().rooms.simPwZero());
  EXPECT_TRUE(ui_task.core().admin.simSecretsZero());
  sim_open("map");
  pass(150);
  EXPECT_FALSE(sim_map_live_on());
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(sim_map_live_on());
  ASSERT_EQ(cli("set wifi.networks none"), "OK");
  pass(100);
  EXPECT_FALSE(sim_map_live_on());
  EXPECT_TRUE(sim_live_pass_zero());
  EXPECT_TRUE(sim_wifi_secrets_clean());

  // Backup screen: s_inner + s_pass survive neither sleep() nor lockScreen().
  ui_task.showBackup();
  pass(150);
  ASSERT_TRUE(sim_backup_seed_and_check_open("BackupSecretPw"));
  ASSERT_TRUE(sim_backup_seed_inner("{\"key\":\"deadbeef\"}"));
  ASSERT_TRUE(sim_backup_has_secrets());
  ui_task.simSleep(true);
  pass(100);
  EXPECT_FALSE(sim_backup_has_secrets());
  ui_task.simSleep(false);
  ui_task.simLock(false);
  pass(100);
  ASSERT_TRUE(sim_backup_seed_and_check_open("BackupSecretPw2"));
  ASSERT_TRUE(sim_backup_seed_inner("{\"key\":\"cafebabe\"}"));
  ui_task.simLock(true);
  pass(100);
  EXPECT_FALSE(sim_backup_has_secrets());
  ui_task.simLock(false);
  pass(100);

  // Channel secret field & password-mode room login popup clear on non-locking sleep(),
  // Settings Coverage map subtitle reflects Kid-mode pause, and CLI Kid-off rebuilds SCR_NODE / SCR_SOS.
  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  sim_open("chanedit");
  pass(120);
  ASSERT_TRUE(sim_chan_secret_seed("TopSecretChannelPSK"));
  ui_task.simSleep(true);
  pass(100);
  EXPECT_STREQ(sim_chan_secret_text(), "");
  ui_task.simSleep(false);
  pass(100);

  ui_task.roomLoginPopup(blocked_rm.key());
  pass(100);
  ASSERT_TRUE(sim_nav_overlay_open());
  ASSERT_TRUE(sim_nav_ta_seed("RoomSecret99"));
  ui_task.simSleep(true);
  pass(100);
  EXPECT_FALSE(sim_nav_overlay_open());
  ui_task.simSleep(false);
  pass(100);

  // Admin > System > Admin password popup masks input and clears on non-locking sleep().
  ASSERT_TRUE(sim_open_admin_pw_popup());
  ASSERT_TRUE(sim_nav_overlay_open());
  ASSERT_TRUE(sim_nav_ta_seed("RepeaterAdminSecret"));
  ui_task.simSleep(true);
  pass(100);
  EXPECT_FALSE(sim_nav_overlay_open());
  ui_task.simSleep(false);
  pass(100);

  // Coverage map subtitle in SCR_SETTINGS must not claim "Recording for MatterMap" while Kid mode pauses it.
  ASSERT_EQ(cli("set coverage on"), "OK");
  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.showSettings();
  pass(250);
  EXPECT_FALSE(anyLabelContains("Recording for MatterMap"));

  // CLI `set lock.kid off` while on SCR_SOS rebuilds unredacted rows; while on SCR_NODE rebuilds Reset path + CAN ASK FOR grants.
  ui_task.showSos();
  pass(150);
  EXPECT_TRUE(anyLabelContains("Disabled"));
  EXPECT_FALSE(anyLabelContains("CNRY_SOSM"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(anyLabelContains("CNRY_SOSM"));

  ContactInfo* dc = the_mesh.lookupContactByPubKey(blocked_dm.key(), PUB_KEY_SIZE);
  ASSERT_NE(dc, nullptr);
  dc->out_path_len = 1;
  dc->out_path[0] = 0xEF;
  contactctl::setTelemetry(blocked_dm.key(), TELEM_PERM_BASE | TELEM_PERM_LOCATION);
  const std::string saved_tbase = get("telemetry.base");
  ASSERT_EQ(cli("set telemetry.base Allowed"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  ui_task.showNearby();
  pass(150);
  tap("CNRY_DM");
  pass(150);
  EXPECT_FALSE(anyLabelContains("Reset path"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(anyLabelContains("Reset path"));
  int checked_after = 0;
  {
    std::vector<lv_obj_t*> st = { lv_screen_active() };
    while (!st.empty()) {
      lv_obj_t* o = st.back(); st.pop_back();
      if (lv_obj_check_type(o, &lv_switch_class) && lv_obj_has_state(o, LV_STATE_CHECKED)) checked_after++;
      uint32_t cnt = lv_obj_get_child_count(o);
      for (uint32_t i = 0; i < cnt; i++) st.push_back(lv_obj_get_child(o, i));
    }
  }
  EXPECT_EQ(checked_after, 2);
  contactctl::setTelemetry(blocked_dm.key(), 0);
  dc->out_path_len = OUT_PATH_UNKNOWN;
  ASSERT_EQ(cli(("set telemetry.base " + saved_tbase).c_str()), "OK");
  ASSERT_EQ(cli("set coverage off"), "OK");

  // LVGL Timer-Leak Oracle: active lv_timer_t count returns to baseline after cycling
  // screens + double freeze::take() + sleep/wake/kidEvict.
  auto countTimers = []() {
    int n = 0;
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t; t = lv_timer_get_next(t)) n++;
    return n;
  };
  ui_task.showHome();
  pass(250);
  const int base_timers = countTimers();
  EXPECT_TRUE(sim_freeze_retry_probe());
  for (const char* scr : { "chats", "nearby", "settings", "bot", "sos", "wifi", "storage",
                           "backup", "clock", "radio", "diag", "compass", "map", "home" }) {
    sim_open(scr);
    pass(150);
  }
  ui_task.simSleep(true);
  pass(100);
  ui_task.simSleep(false);
  ui_task.simLock(false);
  pass(250);
  EXPECT_LE(countTimers(), base_timers) << "LVGL timer leaked across screen/freeze/sleep cycle";

  // CLI WiFi forget/add during an active SCR_WIFI password test must
  // cancel the test and invalidate s_nets_kept so delayed rollback never wipes
  // saved networks; stopAllWifiUsers() drops netRadio() to NET_OFF immediately.
  ASSERT_EQ(cli("set wifi.networks none"), "OK");
  sim_wifi_save("KeepHome", "KeepHomePass");
  ui_task.wifiSetAllowed(true);
  ui_task.showWifi();
  pass(100);
  ui_task.simWifiSetFields("BadCandidate", "WrongPass");
  ui_task.wifiSave();
  ASSERT_TRUE(sim_wifi_test_active());
  ASSERT_EQ(cli("set wifi.networks KeepHome"), "OK");
  EXPECT_FALSE(sim_wifi_test_active());
  pass(16000, 1000);   // would trigger wifiPutBack() if test stayed armed
  EXPECT_EQ(get("wifi.networks"), "KeepHome");
  ui_task.showWifi();
  pass(100);
  ui_task.simWifiSetFields("BadCandidate2", "WrongPass2");
  ui_task.wifiSave();
  ASSERT_TRUE(sim_wifi_test_active());
  ASSERT_EQ(cli("set wifi.add KeepOffice,OfficePass"), "OK");
  EXPECT_FALSE(sim_wifi_test_active());
  pass(16000, 1000);
  EXPECT_NE(get("wifi.networks").find("KeepOffice"), std::string::npos);
  EXPECT_NE(get("wifi.networks").find("KeepHome"), std::string::npos);
  ASSERT_EQ(cli("set wifi.networks none"), "OK");
  ui_task.simSleep(false);
  ui_task.simLock(false);
  pass(100);

  // Non-vacuity proof for BLE PIN canary: when Kid mode is OFF, blePinPopup() opens and renders 654321.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ui_task.showSettings();
  pass(100);
  ui_task.blePinPopup();
  pass(100);
  EXPECT_TRUE(sim_nav_overlay_open());
  EXPECT_TRUE(anyLabelContains("654321"));
  ui_task.showHome();
  pass(100);

  // Gallery Screenshots privacy in Kid mode + CLI Kid-off rebuild (SCR_GALLERY & Places popup).
  {
    struct ShotGuard {
      std::string path;
      ~ShotGuard() { std::remove(path.c_str()); }
    } sg{ std::string(SD_ROOT) + "/screenshots/scr_0001.bmp" };
    std::filesystem::create_directories(std::string(SD_ROOT) + "/screenshots");
    // Minimal valid 4x4 24-bit uncompressed BMP (54-byte header + 48-byte pixel data).
    uint8_t bmp[54 + 48] = {};
    bmp[0] = 'B'; bmp[1] = 'M';
    bmp[2] = sizeof(bmp);
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = 4; bmp[22] = 4;
    bmp[26] = 1; bmp[28] = 24;
    FILE* bf = std::fopen(sg.path.c_str(), "wb");
    ASSERT_NE(bf, nullptr);
    ASSERT_EQ(std::fwrite(bmp, 1, sizeof(bmp), bf), sizeof(bmp));
    std::fclose(bf);

    // Positive control (Kid mode OFF): screenshot is scanned and opens in full viewer.
    ui_task.galleryTab(0);   // T_SHOTS
    ui_task.showGallery();
    pass(150);
    ASSERT_EQ(sim_gallery_shots_count(), 1);
    EXPECT_FALSE(anyLabelContains("Disabled"));
    ui_task.galleryOpen(0);
    pass(100);
    ASSERT_TRUE(sim_gallery_view_open());
    ui_task.galleryViewAction(1 /* V_CLOSE */);
    pass(100);
    ASSERT_FALSE(sim_gallery_view_open());

    // Kid mode ON: activation clears cached names, Screenshots shows Disabled, viewer refuses to open.
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(100);
    EXPECT_EQ(sim_gallery_shots_count(), 0);
    EXPECT_TRUE(sim_gallery_names_zero());
    ui_task.showGallery();
    pass(150);
    EXPECT_EQ(sim_gallery_shots_count(), 0);
    EXPECT_TRUE(anyLabelContains("Disabled"));
    ui_task.galleryOpen(0);
    pass(100);
    EXPECT_FALSE(sim_gallery_view_open());

    // CLI Kid-mode OFF while on SCR_GALLERY immediately rebuilds and restores screenshots.
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(150);
    EXPECT_EQ(sim_gallery_shots_count(), 1);
    EXPECT_FALSE(anyLabelContains("Disabled"));

    // CLI Kid-mode OFF while SCR_MAP Places popup is open immediately restores "Clear target" and nav bar.
    ui_task.core().locator.setTarget(1 /* contact */, blocked_dm.key(), 50061420, 19937210, "CNRY_DM");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(100);
    sim_open("map");
    pass(150);
    ui_task.navTargetsPopup();
    pass(150);
    ASSERT_TRUE(anyLabelContains("Places"));
    EXPECT_FALSE(anyLabelContains("Clear target"));
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(150);
    EXPECT_TRUE(anyLabelContains("Places"));
    EXPECT_TRUE(anyLabelContains("Clear target"));
    ui_task.navClosePopup();
    pass(150);
    EXPECT_TRUE(anyLabelContains("CNRY_DM"));
    ui_task.core().locator.clearTarget();

    // CLI Kid-mode OFF while on SCR_ROUTE reloads unredacted stored route immediately.
    ContactInfo* rdc = the_mesh.lookupContactByPubKey(blocked_dm.key(), PUB_KEY_SIZE);
    ASSERT_NE(rdc, nullptr);
    rdc->out_path_len = 1;
    rdc->out_path[0] = 0xCD;
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(100);
    ui_task.showRoute(blocked_dm.key());
    pass(150);
    ASSERT_EQ(ui_task.core().route.count(), 0);
    ASSERT_FALSE(ui_task.core().route.hasStoredPath());
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(150);
    EXPECT_EQ(ui_task.core().route.count(), 1) << "SCR_ROUTE stayed redacted after CLI set lock.kid off";
    EXPECT_TRUE(ui_task.core().route.hasStoredPath());
    EXPECT_TRUE(anyLabelContains("CD") || anyLabelContains("cd"));
    rdc->out_path_len = OUT_PATH_UNKNOWN;

    ui_task.showHome();
    pass(100);
  }

  // Restore exact state for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ASSERT_EQ(cli("set wifi.networks none"), "OK");
  the_mesh.setBLEPin(saved_ble_pin);
  ui_task.setBluetooth(saved_bt);
  sim_bot_set_slot(saved_bot_slot);
  static_cast<NodePrefsFields&>(*the_mesh.getNodePrefs()) = saved_prefs;
  the_mesh.savePrefs();
  ui_task.wifiSetAllowed(true);
  ui_task.setLiveTiles(true);
  ui_task.showHome();
  pass(150);
  blocked_dm.remove();
  blocked_rm.remove();
  blocked_ch.remove();
  family.remove();
}

// Bidirectional Mode-Exit (CLI `set lock.kid off`) Refresh Oracle across every
// Kid-redacted LVGL screen and popup + SD-card media canary verification.
TEST_F(LvglKidMode, BidirectionalKidExitRefreshAndSdCanaryOracle) {
  const NodePrefsFields saved_prefs = *the_mesh.getNodePrefs();
  const uint8_t saved_bot_slot = sim_bot_ch_slot();
  const uint32_t saved_ble_pin = the_mesh.getBLEPin();
  const bool saved_bt = ui_task.isBluetoothEnabled();

  FakeChannel family(1, "Family", 0xB1);
  FakeChannel exit_ch(2, "ExitCh", 0xB2);
  family.setUp();
  exit_ch.setUp();

  FakeNode exit_dm(970, "ExitDm");
  FakeNode exit_rm(971, "ExitRm");
  ASSERT_EQ(exit_dm.add(ADV_CHAT, 50061420, 19937210), RESP_OK);
  ASSERT_EQ(exit_rm.add(ADV_ROOM), RESP_OK);
  ASSERT_TRUE(contactctl::setFavourite(exit_dm.key(), true));
  ContactInfo* dc = the_mesh.lookupContactByPubKey(exit_dm.key(), PUB_KEY_SIZE);
  ASSERT_NE(dc, nullptr);
  dc->out_path_len = 1;
  dc->out_path[0] = 0xDE;
  pass(150);

  NodePrefs* p = the_mesh.getNodePrefs();
  ASSERT_NE(p, nullptr);
  sim_bot_set_slot(0);
  p->bot_channel_enabled = 1;
  p->bot_channel_idx = 2;
  snprintf(p->bot_trigger_ch, sizeof(p->bot_trigger_ch), "%s", "EXIT_BTRG");
  snprintf(p->bot_reply_ch, sizeof(p->bot_reply_ch), "%s", "EXIT_BRPL");
  p->sos_enabled = 1;
  p->sos_ch_mask = (1ULL << 2);
  memcpy(p->sos_dm[0], exit_dm.key(), NodePrefs::FAVOURITE_PREFIX_LEN);
  snprintf(p->sos_msg, sizeof(p->sos_msg), "%s", "EXIT_SOSM");
  p->loc_share_enabled = 1;
  p->loc_share_target_type = 1;
  memcpy(p->loc_share_dm_prefix, exit_dm.key(), sizeof(p->loc_share_dm_prefix));
  p->cov_on = 1;
  p->locator_enabled = 1;
  favslots::setContact(p, 0, exit_dm.key());
  favslots::setChannel(p, 1, 1);
  favslots::setChannel(p, 2, 2);
  the_mesh.savePrefs();

  ui_task.core().locator.setTarget(1 /* contact */, exit_dm.key(), 50061420, 19937210, "ExitDm");

  struct ShotGuard {
    std::string path;
    ~ShotGuard() { std::remove(path.c_str()); }
  } sg{ std::string(SD_ROOT) + "/screenshots/scr_exit.bmp" };
  std::filesystem::create_directories(std::string(SD_ROOT) + "/screenshots");
  uint8_t bmp[54 + 48] = {};
  bmp[0] = 'B'; bmp[1] = 'M';
  bmp[2] = sizeof(bmp);
  bmp[10] = 54; bmp[14] = 40;
  bmp[18] = 4; bmp[22] = 4;
  bmp[26] = 1; bmp[28] = 24;
  FILE* bf = std::fopen(sg.path.c_str(), "wb");
  ASSERT_NE(bf, nullptr);
  ASSERT_EQ(std::fwrite(bmp, 1, sizeof(bmp), bf), sizeof(bmp));
  std::fclose(bf);

  auto anyLabelContains = [](const char* needle) {
    for (lv_obj_t* root : { lv_screen_active(), lv_layer_top() }) {
      if (!root) continue;
      std::vector<lv_obj_t*> st = { root };
      while (!st.empty()) {
        lv_obj_t* o = st.back(); st.pop_back();
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) continue;
        if (lv_obj_check_type(o, &lv_label_class)) {
          const char* txt = lv_label_get_text(o);
          if (txt && strstr(txt, needle)) return true;
        }
        uint32_t cnt = lv_obj_get_child_count(o);
        for (uint32_t i = 0; i < cnt; i++) st.push_back(lv_obj_get_child(o, i));
      }
    }
    return false;
  };
  auto findScrolling = [&](const std::string& what) -> bool {
    if (anyLabelContains(what.c_str())) return true;
    for (int i = 0; i < 30 && sim_scroll(-80) > 0; i++) pass(40, 20);
    for (int step = 0; step < 30; step++) {
      if (there(what) || anyLabelContains(what.c_str())) return true;
      if (sim_scroll(80) <= 0) break;
      pass(60, 20);
    }
    return there(what) || anyLabelContains(what.c_str());
  };
  auto countCheckedSwitches = []() {
    int n = 0;
    std::vector<lv_obj_t*> st = { lv_screen_active() };
    while (!st.empty()) {
      lv_obj_t* o = st.back(); st.pop_back();
      if (lv_obj_check_type(o, &lv_switch_class) && lv_obj_has_state(o, LV_STATE_CHECKED)) n++;
      uint32_t cnt = lv_obj_get_child_count(o);
      for (uint32_t i = 0; i < cnt; i++) st.push_back(lv_obj_get_child(o, i));
    }
    return n;
  };

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel Family"), "OK");
  ui_task.simSleep(false);
  ui_task.simLock(false);

  // 1. SCR_HOME (Favourites page 0)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showHome();
  ui_task.setHomePage(0);
  pass(150);
  ASSERT_TRUE(anyLabelContains("Disabled"));
  ASSERT_FALSE(anyLabelContains("ExitDm"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(anyLabelContains("ExitDm")) << "SCR_HOME stayed redacted after CLI set lock.kid off";

  // 2. SCR_CHATS (Channels tab)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showChats();
  pass(150);
  ASSERT_TRUE(anyLabelContains("Disabled"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_FALSE(anyLabelContains("Disabled")) << "SCR_CHATS stayed redacted after CLI set lock.kid off";
  EXPECT_TRUE(findScrolling("ExitCh"));

  // 3. SCR_BOT (Channel tab)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showBot();
  ui_task.botTab(botcfg::TAB_CHANNEL);
  pass(150);
  ASSERT_TRUE(anyLabelContains("Disabled"));
  ASSERT_FALSE(anyLabelContains("EXIT_BTRG"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(findScrolling("EXIT_BTRG") || findScrolling("ExitCh"))
      << "SCR_BOT stayed redacted after CLI set lock.kid off";

  // 4. SCR_SOS
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showSos();
  pass(150);
  ASSERT_TRUE(anyLabelContains("Disabled"));
  ASSERT_FALSE(anyLabelContains("EXIT_SOSM"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(findScrolling("EXIT_SOSM")) << "SCR_SOS stayed redacted after CLI set lock.kid off";

  // 5. SCR_NEARBY (F_FAV filter)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showNearby();
  ui_task.setNearbyFilter(1 /* F_FAV */);
  pass(150);
  ASSERT_FALSE(findScrolling("ExitDm"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(findScrolling("ExitDm")) << "SCR_NEARBY F_FAV stayed stale after CLI set lock.kid off";
  ui_task.setNearbyFilter(0 /* F_ALL */);

  // 6. SCR_NODE (ExitDm detail: Reset path hidden -> restored)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showNearby();
  pass(150);
  tap("ExitDm");
  pass(150);
  ASSERT_EQ(screen(), "node");
  ASSERT_FALSE(findScrolling("Reset path"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(findScrolling("Reset path")) << "SCR_NODE stayed redacted after CLI set lock.kid off";

  // 7. SCR_ROUTE (ExitDm route: 0 hops -> 1 hop)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showRoute(exit_dm.key());
  pass(150);
  ASSERT_EQ(ui_task.core().route.count(), 0);
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_EQ(ui_task.core().route.count(), 1) << "SCR_ROUTE stayed redacted after CLI set lock.kid off";
  EXPECT_TRUE(anyLabelContains("DE") || anyLabelContains("de"));

  // 8. SCR_GALLERY (T_SHOTS SD-card screenshot canary)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.galleryTab(0 /* T_SHOTS */);
  ui_task.showGallery();
  pass(150);
  ASSERT_EQ(sim_gallery_shots_count(), 0);
  ASSERT_TRUE(anyLabelContains("Disabled"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_EQ(sim_gallery_shots_count(), 1) << "SCR_GALLERY stayed redacted after CLI set lock.kid off";
  EXPECT_FALSE(anyLabelContains("Disabled"));

  // 9. SCR_SETTINGS (Coverage subtitle paused -> "Recording for MatterMap")
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showSettings();
  pass(150);
  ASSERT_FALSE(findScrolling("Recording for MatterMap"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(findScrolling("Recording for MatterMap"))
      << "SCR_SETTINGS Coverage subtitle stayed stale after CLI set lock.kid off";

  // 10. SCR_SETTINGS_NAV (Settings > Map resets s_nav_section=-1; locator_enabled redacted OFF -> ON)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.simSleep(false);
  ui_task.simLock(false);
  ui_task.showSettings();
  pass(250);
  ASSERT_TRUE(findScrolling("Trail, live sharing, arrival alert"));
  tap("Trail, live sharing, arrival alert");
  pass(500);
  ASSERT_TRUE(anyLabelContains("Arrival alert"));
  const int nav_checked_kid = countCheckedSwitches();
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(200);
  EXPECT_GT(countCheckedSwitches(), nav_checked_kid)
      << "SCR_SETTINGS_NAV PG_NAV locator_enabled switch stayed redacted after CLI set lock.kid off";

  // 11. SCR_MAP (open navToolsPopup AND navTargetsPopup + nav bar)
  ui_task.simSleep(false);
  ui_task.simLock(false);
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.openMap(true);
  pass(150);
  ui_task.navToolsPopup();
  pass(150);
  ASSERT_FALSE(findScrolling("ExitDm"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(findScrolling("ExitDm")) << "SCR_MAP navToolsPopup stayed redacted after CLI set lock.kid off";
  ui_task.navClosePopup();
  pass(100);

  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.openMap(true);
  pass(150);
  ui_task.navTargetsPopup();
  pass(150);
  ASSERT_TRUE(anyLabelContains("Places"));
  ASSERT_FALSE(anyLabelContains("Clear target"));
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(150);
  EXPECT_TRUE(anyLabelContains("Clear target")) << "SCR_MAP Places popup stayed redacted after CLI set lock.kid off";
  ui_task.navClosePopup();
  pass(150);
  EXPECT_TRUE(anyLabelContains("ExitDm")) << "SCR_MAP nav bar stayed redacted after CLI set lock.kid off";

  // 12. Asleep mode-exit symmetry (engages lockScreen with PIN, wake + unlock shows unredacted)
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(100);
  ui_task.showHome();
  ui_task.setHomePage(0);
  pass(100);
  ui_task.simSleep(true);
  pass(100);
  ASSERT_FALSE(ui_task.locked());
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  pass(100);
  EXPECT_TRUE(ui_task.locked());
  ui_task.simSleep(false);
  ui_task.simLock(false);
  pass(150);
  EXPECT_TRUE(anyLabelContains("ExitDm"));

  // Restore exact state for --gtest_shuffle isolation.
  ASSERT_EQ(cli("set lock.kid off"), "OK");
  ASSERT_EQ(cli("set lock off"), "OK");
  ASSERT_EQ(cli("set lock.pin "), "OK");
  ui_task.core().locator.clearTarget();
  dc = the_mesh.lookupContactByPubKey(exit_dm.key(), PUB_KEY_SIZE);
  if (dc) dc->out_path_len = OUT_PATH_UNKNOWN;
  contactctl::setFavourite(exit_dm.key(), false);
  the_mesh.setBLEPin(saved_ble_pin);
  ui_task.setBluetooth(saved_bt);
  sim_bot_set_slot(saved_bot_slot);
  static_cast<NodePrefsFields&>(*p) = saved_prefs;
  the_mesh.savePrefs();
  ui_task.showHome();
  pass(150);
  exit_dm.remove();
  exit_rm.remove();
  exit_ch.remove();
  family.remove();
}

FIRMWARE_TEST_MAIN()
