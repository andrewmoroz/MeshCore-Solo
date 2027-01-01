#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "../firmware/FakeNode.h"
#include "../firmware/Touch.h"
#include "../firmware/Walks.h"

#include "MyMesh.h"
#include "UITask.h"
#if FEAT_KID_MODE
#include "Board.h"
#include <helpers/MultiSerialInterface.h>
#include "../../examples/companion_radio/ui-core/UiCore.h"
#include "../../examples/companion_radio/ui-core/OwnWords.h"
#include "../../examples/companion_radio/ui-core/SettingsSchema.h"
#endif

// Randomized privacy, immutability, transition-edge interleaving, bidirectional
// Polish exit, and MeshPager X2 KeyNav oracles for ui-lvgl Kid Mode under
// ASan/UBSan (env:native_lvgl).

using namespace fw;

extern MyMesh the_mesh;
extern UITask ui_task;

namespace {

void with(const char* what, const std::function<void()>& use) {
  cleanDevice();
  sim_hold_clock(HELD_FROM);
  device(what, [&] {
    pass(9000);
    use();
  });
}

}  // namespace

#if FEAT_KID_MODE

extern MultiSerialInterface interface_manager;
extern "C" void sim_open(const char* name);
extern "C" int  sim_scroll(int dy);
extern "C" void sim_keys_ui(int on);
extern "C" void sim_wifi_save(const char* ssid, const char* pass);
extern "C" void sim_lcd_button();
extern "C" void sim_lcd_button_hold();

namespace {

struct StubBleIface : public BaseSerialInterface {
  bool on = true;
  void enable() override { on = true; }
  void disable() override { on = false; }
  bool isEnabled() const override { return on; }
  bool isConnected() const override { return false; }
  bool isWriteBusy() const override { return false; }
  size_t writeFrame(const uint8_t[], size_t) override { return 0; }
  size_t checkRecvFrame(uint8_t[]) override { return 0; }
};

void pressKey(uint8_t mask, int hold_ms = 80) {
  ASSERT_EQ(cli("keys " + std::to_string(mask) + " " + std::to_string(hold_ms)), "OK");
  pass(hold_ms + 300, 20);
}

std::string validGet(const char* key) {
  const std::string v = get(key);
  EXPECT_FALSE(v.empty()) << "empty get(" << key << ")";
  EXPECT_NE(v.empty() ? '(' : v[0], '(') << "error reply for get(" << key << "): " << v;
  return v;
}

bool allowedLvglScreen(const std::string& s) {
  return s == "home" || s == "thread" || s == "settings" || s == "settings-page" ||
         s == "map" || s == "diag" || s == "clock" || s == "compass" ||
         s == "gps" || s == "battery";
}

int countLabelsIn(lv_obj_t* root, const char* text, bool exact = false) {
  struct Ctx { const char* text; bool exact; int n; } ctx = { text, exact, 0 };
  if (!root) return 0;
  lv_obj_tree_walk(root, [](lv_obj_t* o, void* ud) -> lv_obj_tree_walk_res_t {
    if (lv_obj_is_hidden(o)) return LV_OBJ_TREE_WALK_SKIP_CHILDREN;
    if (lv_obj_check_type(o, &lv_label_class)) {
      auto* c = (Ctx*)ud;
      const char* t = lv_label_get_text(o);
      if (t && (c->exact ? !strcmp(t, c->text) : strstr(t, c->text) != nullptr)) c->n++;
    }
    return LV_OBJ_TREE_WALK_NEXT;
  }, &ctx);
  return ctx.n;
}

bool hintHas(const char* what) {
  lv_obj_update_layout(lv_layer_sys());
  return countLabelsIn(lv_layer_sys(), what, false) > 0;
}

void assertNoCanariesInTree(const std::vector<std::string>& canaries, const std::string& ctx) {
  lv_obj_t* layers[3] = { lv_screen_active(), lv_layer_top(), lv_layer_sys() };
  for (lv_obj_t* layer : layers) {
    if (!layer) continue;
    struct Ctx { const std::vector<std::string>* cs; std::string hit_c; std::string hit_t; } c{ &canaries, "", "" };
    lv_obj_tree_walk(layer, [](lv_obj_t* o, void* ud) -> lv_obj_tree_walk_res_t {
      if (lv_obj_is_hidden(o)) return LV_OBJ_TREE_WALK_SKIP_CHILDREN;
      auto* k = (Ctx*)ud;
      if (!k->hit_c.empty()) return LV_OBJ_TREE_WALK_END;
      if (lv_obj_check_type(o, &lv_label_class)) {
        const char* t = lv_label_get_text(o);
        if (t && t[0]) {
          for (const std::string& s : *k->cs) {
            if (strstr(t, s.c_str())) { k->hit_c = s; k->hit_t = t; return LV_OBJ_TREE_WALK_END; }
          }
        }
      } else if (lv_obj_check_type(o, &lv_buttonmatrix_class)) {
        const char* const* map = lv_buttonmatrix_get_map(o);
        uint32_t btn_i = 0;
        for (int i = 0; map && map[i] && map[i][0]; i++) {
          if (!strcmp(map[i], "\n")) continue;
          if (!lv_buttonmatrix_has_button_ctrl(o, btn_i, LV_BUTTONMATRIX_CTRL_HIDDEN)) {
            for (const std::string& s : *k->cs) {
              if (strstr(map[i], s.c_str())) { k->hit_c = s; k->hit_t = map[i]; return LV_OBJ_TREE_WALK_END; }
            }
          }
          btn_i++;
        }
      }
      return LV_OBJ_TREE_WALK_NEXT;
    }, &c);
    ASSERT_TRUE(c.hit_c.empty())
        << "Canary '" << c.hit_c << "' leaked in LVGL label '" << c.hit_t << "' at " << ctx;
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

void runCanaryWalk(bool keys_ui) {
  sim_keys_ui(keys_ui ? 1 : 0);
  const uint32_t seed = env("ORACLES_SEED", 1) + (keys_ui ? 1000u : 0u);
  std::mt19937 rng(seed);

  FakeChannel fam(1, "#family", 0x42);
  FakeChannel hidden(2, "#ZyxCh2", 0x77);
  FakeNode zyx(921, "ZyxContact");
  FakeNode room(922, "ZyxRoom");
  fam.setUp();
  hidden.setUp();
  ASSERT_EQ(zyx.add(ADV_CHAT), RESP_OK);
  ASSERT_EQ(room.add(ADV_ROOM), RESP_OK);

  static StubBleIface stub_ble;
  stub_ble.on = true;
  interface_manager.addInterface(InterfaceType::Bluetooth, &stub_ble);
  the_mesh.setBLEPin(749281);
  ASSERT_TRUE(startsWith(cli("set pin 749281"), "> pin is now"));
  ASSERT_EQ(cli("set wifi on"), "OK");
  sim_wifi_save("ZyxWifiNet", "ZyxWifiPass");
  the_mesh.getNodePrefs()->cov_on = 1;
  the_mesh.getNodePrefs()->cov_home_lat = 51234560;
  the_mesh.getNodePrefs()->cov_home_lon = 18765430;
  the_mesh.saveRoomPassword(room.key(), "ZyxRoomPw");
  cli("fakegps 50.061430,19.936580,219");
  ASSERT_EQ(cli("set wpt.1 51.23456,18.76543 ZyxWaypt"), "OK");
  sendRoute({ { 0, 0 }, { 400, 300 }, { 900, 800 } }, "ZyxRoute");

  ASSERT_TRUE(ui_task.core().sendChannelText(1, "FamilyHelloWord"));
  ASSERT_TRUE(ui_task.core().sendChannelText(2, "ZyxCh2OutWord"));
  if (ContactInfo* ci = the_mesh.lookupContactByPubKey(zyx.key(), PUB_KEY_SIZE))
    ASSERT_TRUE(ui_task.core().sendDirectText(*ci, "ZyxDmOutWord"));
  zyx.dm("ZyxDmSecret", deviceTime() + 1);
  hidden.say("ZyxContact", "ZyxCh2Msg");
  pass(400, 20);

  ASSERT_EQ(cli("set lock.pin 4321"), "OK");
  ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
  ASSERT_EQ(cli("set lock.kid on"), "OK");
  pass(500, 20);
  ASSERT_TRUE(ui_task.kidModeActive());

  const std::string snap_wifi  = validGet("wifi");
  const std::string snap_tz    = validGet("tz.offset");
  const std::string snap_units = validGet("units.imperial");
  const uint32_t snap_ble      = the_mesh.getBLEPin();
  const uint32_t snap_pref_pin = the_mesh.getNodePrefs()->ble_pin;
  ASSERT_EQ(snap_pref_pin, 749281u);
  const uint32_t snap_contacts = the_mesh.getNumContacts();
  const int snap_waypoints     = ui_task.core().waypoints.count();
  ChannelDetails fam_ch{};
  ASSERT_TRUE(the_mesh.getChannel(1, fam_ch));
  const uint8_t fam_hash = fam_ch.channel.hash[0];

  const std::vector<std::string> canaries = {
    "ZyxContact", "ZyxDmSecret", "ZyxDmOutWord", "ZyxRoom", "ZyxRoomPw",
    "ZyxCh2", "ZyxCh2Msg", "ZyxCh2OutWord", "ZyxWifiNet", "ZyxWifiPass",
    "749281", "51.23456", "18.76543", "ZyxWaypt", "ZyxRoute"
  };

  // Every real screen, popup, and Settings subpage (page0..page17, PG_ALL == 18).
  static const char* const TARGETS[] = {
    "home", "chats", "contacts", "settings", "nearby", "wifi", "clock", "radio",
    "scopes", "repeater", "bot", "storage", "diag", "compass", "gallery", "quick",
    "sos", "ota", "admin", "battery", "backup", "map", "nodesmap", "gps",
    "channel@1", "channel@2", "chanedit", "dm", "homeedit", "maptools", "clockset",
    "routes", "areasel", "areas", "regions", "advert", "routegpx", "trailsave",
    "fm", "spectrum", "sonde", "scan", "air", "usbrx", "receiver", "wide",
    "page0", "page1", "page2", "page3", "page4", "page5",
    "page6", "page7", "page8", "page9", "page10", "page11",
    "page12", "page13", "page14", "page15", "page16", "page17"
  };

  sent();   // drain pre-walk packets

  // 1. Exhaustive screen, popup, and Settings-page sweep (includes PG_COVERAGE = page17).
  for (const char* name : TARGETS) {
    sim_open(name);
    pass(300, 20);
    const std::string cur = screen();
    const std::string ctx = std::string(keys_ui ? "X2 " : "L2 ") + "sim_open(" + name + ")->" + cur;
    ASSERT_TRUE(allowedLvglScreen(cur)) << "Escaped allowlist at " << ctx;
    assertNoCanariesInTree(canaries, ctx);
    assertNoUnauthorizedTx(fam_hash, ctx);
  }

  // 2. OwnWords isolation check with non-vacuous positive control ("FamilyH").
  {
    suggest::Own::Entry buf[64];
    suggest::Own own(buf, 64);
    suggest::gather(own, ui_task.core().history);
    suggest::Offer pos;
    suggest::Finder::find("FamilyH", suggest::Dict{}, &own, pos);
    EXPECT_GT(pos.n, 0) << "OwnWords missing allowed channel word";
    for (const char* prefix : { "ZyxCh2", "ZyxDmO", "ZyxCon", "ZyxRoo" }) {
      suggest::Offer off;
      suggest::Finder::find(prefix, suggest::Dict{}, &own, off);
      EXPECT_EQ(off.n, 0) << "OwnWords leaked prefix " << prefix;
    }
  }

  // 3. Randomized touch / X2-key walk + hardware buttons + live hostile RX.
  static const uint8_t X2_KEYS[] = { PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_OK, PAD_RETURN };
  for (int step = 0; step < 160; step++) {
    if (step % 20 == 0) {
      const char* name = TARGETS[rng() % (sizeof(TARGETS) / sizeof(TARGETS[0]))];
      sim_open(name);
      pass(220, 20);
    } else if (keys_ui) {
      const uint8_t k = X2_KEYS[rng() % 6];
      pressKey(k, (rng() % 8 == 0) ? 700 : 80);
    } else {
      const int action = rng() % 5;
      if (action == 0) {
        sim_scroll((rng() % 2) ? 80 : -80);
        pass(160, 20);
      } else if (action == 1) {
        const int x = 10 + (rng() % 300), y = 10 + (rng() % 220);
        const int dur = (rng() % 5 == 0) ? 700 : 80;
        cli("tap " + std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(dur));
        pass(dur + 80, 20);
      } else if (action == 2) {
        const int x0 = 20 + (rng() % 260), y0 = 20 + (rng() % 180);
        const int x1 = 20 + (rng() % 260), y1 = 20 + (rng() % 180);
        cli("swipe " + std::to_string(x0) + " " + std::to_string(y0) + " " +
            std::to_string(x1) + " " + std::to_string(y1) + " 200");
        pass(280, 20);
      } else if (action == 3) {
        sim_lcd_button();
        pass(160, 20);
      } else {
        sim_lcd_button_hold();
        pass(160, 20);
      }
    }

    if (step % 30 == 5)  zyx.dm("ZyxDmSecret", deviceTime() + 100 + step);
    if (step % 30 == 15) hidden.say("ZyxContact", "ZyxCh2Msg");
    if (step % 30 == 25) zyx.dm("[SOS] help 51.23456,18.76543", deviceTime() + 200 + step);

    const std::string cur = screen();
    const std::string ctx = std::string(keys_ui ? "X2 " : "L2 ") + "step=" + std::to_string(step) + " scr=" + cur;
    ASSERT_TRUE(allowedLvglScreen(cur)) << "Escaped allowlist at " << ctx;
    assertNoCanariesInTree(canaries, ctx);
    assertNoUnauthorizedTx(fam_hash, ctx);
  }

  // 4. Persisted state & Kid Mode immutability check.
  EXPECT_TRUE(ui_task.kidModeActive());
  EXPECT_EQ(validGet("lock.kid"), "on");
  EXPECT_EQ(validGet("wifi"), snap_wifi);
  EXPECT_EQ(validGet("tz.offset"), snap_tz);
  EXPECT_EQ(validGet("units.imperial"), snap_units);
  EXPECT_EQ(the_mesh.getBLEPin(), snap_ble);
  EXPECT_EQ(the_mesh.getNodePrefs()->ble_pin, snap_pref_pin);
  EXPECT_EQ(the_mesh.getNumContacts(), snap_contacts);
  EXPECT_EQ(ui_task.core().waypoints.count(), snap_waypoints);
}

}  // namespace

// #1 (Touch L2): Canary-token privacy & no-mutation walk.
TEST(LvglKidModeOracles, TouchCanaryPrivacyAndNoMutationWalk) {
  with("lvgl-kid-canary-touch", [] { runCanaryWalk(false); });
}

// #1 (MeshPager X2 Keys): Canary-token privacy & no-mutation walk.
TEST(LvglKidModeOracles, X2KeysCanaryPrivacyAndNoMutationWalk) {
  with("lvgl-kid-canary-x2", [] { runCanaryWalk(true); });
}

// #2: Transition-edge interleaving fuzzer under ASan/UBSan.
TEST(LvglKidModeOracles, TransitionEdgeInterleavingFuzzer) {
  with("lvgl-kid-interleave", [] {
    const uint32_t seed = env("ORACLES_SEED", 1);
    std::mt19937 rng(seed);

    FakeChannel fam(1, "#family", 0x42);
    FakeChannel oth(2, "#other", 0x77);
    FakeNode alice(923, "Alice");
    fam.setUp();
    oth.setUp();
    ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
    ASSERT_EQ(cli("set wifi on"), "OK");
    sim_wifi_save("HomeNet", "secret123");
    ui_task.setLiveTiles(true);
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    for (int round = 0; round < 18; round++) {
      // Reset to awake, unlocked parent mode and arm 2-3 concurrent LVGL features.
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      ASSERT_EQ(cli("set lock.pin 4321"), "OK");
      fam.setUp();
      ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
      ui_task.simSleep(false);
      ui_task.simLock(false);
      pass(200, 20);

      switch (round % 8) {
        case 0:
          ui_task.openMap(false);
          pass(250, 20);
          ui_task.areaSelectBegin();
          pass(200, 20);
          break;
        case 1:
          ui_task.pinSetupPopup();
          pass(200, 20);
          ui_task.pinSetupKey("5");
          ui_task.pinSetupKey("6");
          pass(100, 20);
          ASSERT_FALSE(ui_task.simPinBuffersZero());
          break;
        case 2:
          ui_task.showSettings();
          pass(120, 20);   // mid async fillStart()
          break;
        case 3:
          ui_task.openMap(true);
          pass(250, 20);
          ASSERT_TRUE(ui_task.simMapLiveOn());
          break;
        case 4:
          ui_task.core().events.push(UiEventType::ClockAlert, "Alarm");
          ui_task.showToast("Sensitive toast", 4000);
          pass(200, 20);
          ASSERT_TRUE(there("Sensitive toast"));
          break;
        case 5:
          ui_task.showRepeater();
          pass(200, 20);
          ui_task.radioFreqPopup(true);
          pass(150, 20);
          break;
        case 6:
          ui_task.showHome();
          pass(200, 20);
          ui_task.homeEdit(true);
          pass(150, 20);
          ASSERT_TRUE(there("Done"));
          break;
        case 7:
          sim_open(((round / 8) % 2) ? "gallery" : "storage");
          pass(200, 20);
          break;
      }

      // Randomized transition burst.
      for (int e = 0; e < 5; e++) {
        switch (rng() % 6) {
          case 0: cli("set lock.kid on"); break;
          case 1: cli("set lock.kid off"); break;
          case 2: ui_task.simSleep(true); break;
          case 3: ui_task.simSleep(false); break;
          case 4: ui_task.simLock(true); break;
          case 5:
            if (ui_task.kidModeActive()) {
              ui_task.simSleep(false);
              ui_task.simLock(false);
              pass(120, 20);
              ui_task.kidUnlockPopup();
              pass(120, 20);
              ui_task.kidUnlockKey("4");
              ui_task.kidUnlockKey("3");
              ASSERT_FALSE(ui_task.simPinBuffersZero());
            }
            break;
        }
        pass(150, 20);

        if (ui_task.kidModeActive()) {
          ASSERT_FALSE(ui_task.simMapLiveOn()) << "round=" << round << " e=" << e;
          ASSERT_TRUE(allowedLvglScreen(screen())) << "round=" << round << " scr=" << screen();
          ASSERT_FALSE(there("Sensitive toast")) << "Toast survived Kid Mode at round=" << round;
          ASSERT_FALSE(there("Done")) << "Home edit survived Kid Mode at round=" << round;
        }
      }

      // Deterministic awake -> sleep PIN-scrub check: explicitly dirty a PIN buffer first.
      ui_task.simSleep(false);
      ui_task.simLock(false);
      pass(120, 20);
      if (ui_task.kidModeActive()) {
        ui_task.kidUnlockPopup();
        pass(120, 20);
        ui_task.kidUnlockKey("4");
        ui_task.kidUnlockKey("3");
      } else {
        ui_task.pinSetupPopup();
        pass(120, 20);
        ui_task.pinSetupKey("5");
        ui_task.pinSetupKey("6");
      }
      pass(100, 20);
      ASSERT_FALSE(ui_task.simPinBuffersZero()) << "Precondition: PIN buffer must be dirty at round=" << round;
      ui_task.simSleep(true);
      pass(250, 20);
      EXPECT_TRUE(ui_task.simPinBuffersZero()) << "PIN buffer not scrubbed on sleep at round=" << round;
      if (ui_task.kidModeActive()) {
        EXPECT_FALSE(ui_task.simMapLiveOn()) << "Live map active in Kid Mode at round=" << round;
      }

      // Deterministic awake CLI-disable PIN-scrub check (non-vacuous: dirty before CLI off).
      ui_task.simSleep(false);
      ui_task.simLock(false);
      pass(200, 20);
      ASSERT_EQ(cli("set lock off"), "OK");
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(200, 20);
      ui_task.kidUnlockPopup();
      pass(120, 20);
      ui_task.kidUnlockKey("4");
      ui_task.kidUnlockKey("3");
      ASSERT_FALSE(ui_task.simPinBuffersZero());
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      pass(200, 20);
      EXPECT_TRUE(ui_task.simPinBuffersZero()) << "PIN buffer dirty after awake CLI disable at round=" << round;

      // CLI disable while asleep on SCR_MAP must arm PIN lock, keep live tiles off
      // while asleep and while locked on wake, and resume live tiles once unlocked.
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(200, 20);
      ui_task.openMap(true);
      pass(250, 20);
      ASSERT_FALSE(ui_task.simMapLiveOn());
      ui_task.simSleep(true);
      pass(200, 20);
      ASSERT_FALSE(ui_task.locked());
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      pass(250, 20);
      EXPECT_TRUE(ui_task.locked()) << "CLI disable while asleep failed to arm PIN lock at round=" << round;
      EXPECT_FALSE(ui_task.simMapLiveOn()) << "Live map leaked while asleep at round=" << round;
      ui_task.simSleep(false);
      pass(200, 20);
      EXPECT_TRUE(ui_task.locked());
      EXPECT_FALSE(ui_task.simMapLiveOn()) << "Live map leaked while locked after wake at round=" << round;
      ui_task.simLock(false);
      pass(250, 20);
      EXPECT_TRUE(ui_task.simMapLiveOn()) << "Deferred live map failed to resume after unlock at round=" << round;
    }
  });
}

// #3: Bidirectional mode-exit & Polish-locale preservation oracle across allowed screens.
TEST(LvglKidModeOracles, BidirectionalExitAndPolishLocaleOracle) {
  with("lvgl-kid-exit-pl", [] {
    FakeChannel fam(1, "#family", 0x42);
    FakeChannel oth(2, "#other", 0x77);
    FakeNode alice(924, "Alice");
    fam.setUp();
    oth.setUp();
    ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
    ASSERT_EQ(cli("set wifi on"), "OK");
    sim_wifi_save("HomeNet", "secret123");
    the_mesh.getNodePrefs()->cov_on = 1;
    the_mesh.getNodePrefs()->cov_home_lat = 51234560;
    the_mesh.getNodePrefs()->cov_home_lon = 18765430;
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    // Minimal Polish pack translating Locked -> Zablokowany and Timer -> Minutnik
    // with hashes AND byte offsets strictly ascending (matching i18n::Lang invariant).
    static constexpr uint32_t H[] = { i18n::fnv1a("Locked"), i18n::fnv1a("Timer") };
    static_assert(H[0] < H[1], "i18n hashes must be ascending");
    static constexpr uint32_t O[] = { 0, 12 };
    static const char T[] = "Zablokowany\0Minutnik\0";
    static const i18n::Lang FAKE_PL = { 99, "pl", "Polski", 2, H, O, T, i18n::PL_SLAVIC, (uint32_t)sizeof(T), nullptr };
    const i18n::Lang* prev = i18n::activeRef();
    i18n::activeRef() = &FAKE_PL;

    // 1. Clock screen: CLI disable rebuilds tabs (lv_buttonmatrix) in Polish ("Minutnik"), not English ("Timer").
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(300, 20);
    ui_task.showClock();
    pass(300, 20);
    ASSERT_FALSE(there("Minutnik"));
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(350, 20);
    EXPECT_EQ(i18n::englishDepth(), 0);
    EXPECT_TRUE(there("Minutnik"));
    EXPECT_FALSE(there("Timer"));

    // 2. Settings screen: CLI disable unmasks WiFi from Polish "Zablokowany" -> "HomeNet".
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(300, 20);
    ui_task.showSettings();
    pass(400, 20);
    ASSERT_GT(countLabelsIn(lv_screen_active(), "Zablokowany", true), 0);
    ASSERT_EQ(countLabelsIn(lv_screen_active(), "HomeNet", true), 0);
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(400, 20);
    EXPECT_EQ(countLabelsIn(lv_screen_active(), "Zablokowany", true), 0);
    EXPECT_EQ(countLabelsIn(lv_screen_active(), "HomeNet", true), 1);

    // 3. Coverage map page: CLI disable unmasks Home Zone from "Zablokowany" -> coords.
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(300, 20);
    ui_task.showSchemaSettings(settings::PG_COUNT + 5);   // PG_COVERAGE
    pass(300, 20);
    ASSERT_EQ(countLabelsIn(lv_screen_active(), "Zablokowany", true), 2);
    ASSERT_EQ(countLabelsIn(lv_screen_active(), "51.23456"), 0);
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(350, 20);
    EXPECT_EQ(countLabelsIn(lv_screen_active(), "Zablokowany", true), 0);
    EXPECT_EQ(countLabelsIn(lv_screen_active(), "51.23456, 18.76543", true), 1);

    i18n::activeRef() = prev;
  });
}

// #4: MeshPager X2 keys-only KeyNav oracle across every allowed screen & Settings page.
TEST(LvglKidModeOracles, MeshPagerX2KeyNavOracle) {
  with("lvgl-kid-x2-keynav", [] {
    sim_keys_ui(1);
    FakeChannel fam(1, "#family", 0x42);
    FakeChannel oth(2, "#other", 0x77);
    FakeNode alice(925, "Alice");
    fam.setUp();
    oth.setUp();
    ASSERT_EQ(alice.add(ADV_CHAT), RESP_OK);
    static StubBleIface stub_ble;
    stub_ble.on = true;
    interface_manager.addInterface(InterfaceType::Bluetooth, &stub_ble);
    the_mesh.setBLEPin(749281);
    ASSERT_EQ(cli("set wifi on"), "OK");
    sim_wifi_save("HomeNet", "secret123");
    the_mesh.getNodePrefs()->cov_on = 1;
    the_mesh.getNodePrefs()->cov_home_lat = 51234560;
    the_mesh.getNodePrefs()->cov_home_lon = 18765430;
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(500, 20);

    // 1. Tall disabled Settings subpages must scroll on PAD_DOWN and escape to Home on PAD_RETURN.
    const int tall_pages[] = {
      settings::PG_MESSAGES,
      settings::PG_COUNT + 2,   // PG_DISPLAY
      settings::PG_COUNT + 4,   // PG_TIME
      settings::PG_COUNT + 5,   // PG_COVERAGE
    };
    for (int pg : tall_pages) {
      ui_task.showSchemaSettings(pg);
      pass(400, 20);
      ASSERT_EQ(screen(), "settings-page") << "pg=" << pg;
      lv_obj_t* body = lv_obj_get_child(lv_screen_active(), 1);
      ASSERT_NE(body, nullptr) << "pg=" << pg;
      const int32_t y0 = lv_obj_get_scroll_y(body);
      for (int i = 0; i < 6; i++) pressKey(PAD_DOWN);
      EXPECT_GT(lv_obj_get_scroll_y(body), y0) << "X2 PAD_DOWN failed to scroll pg=" << pg;
      if (pg == settings::PG_COUNT + 5) {
        EXPECT_EQ(countLabelsIn(lv_screen_active(), "Locked", true), 2);
        EXPECT_EQ(countLabelsIn(lv_screen_active(), "51.23456"), 0);
      }
      if (pg == settings::PG_COUNT + 2) {
        EXPECT_GT(countLabelsIn(lv_screen_active(), "#family", false), 0)
            << "X2 FLAG_NOTE hid Kid channel subtitle on PG_DISPLAY";
      }
      for (int i = 0; i < 4 && screen() != "home"; i++) pressKey(PAD_RETURN);
      EXPECT_EQ(screen(), "home") << "X2 PAD_RETURN trapped on pg=" << pg;
    }

    // 2. Settings root: both Bluetooth and WiFi "Locked" subtitles stay visible (not FLAG_NOTE-hidden),
    // disabled GPS switch does not offer "change" hint, and glide::to() keeps hints identical
    // mid-glide and once settled (Round 37 KeyNav.h || glide::s_to regression class).
    ui_task.showSettings();
    pass(400, 20);
    EXPECT_EQ(countLabelsIn(lv_screen_active(), "Locked", true), 2);
    EXPECT_EQ(countLabelsIn(lv_screen_active(), "HomeNet"), 0);
    EXPECT_EQ(countLabelsIn(lv_screen_active(), "749281"), 0);
    bool saw_open = false;
    int glide_checked = 0;
    for (int i = 0; i < 8; i++) {
      const bool was_open = hintHas("open");
      ASSERT_EQ(cli("keys " + std::to_string(PAD_DOWN) + " 60"), "OK");
      pass(80, 20);
      const bool open_now = hintHas("open");
      EXPECT_FALSE(hintHas("change")) << "Disabled control showed 'change' hint at step " << i;
      pass(400, 20);
      const bool open_settled = hintHas("open");
      if (was_open && open_settled) {
        EXPECT_TRUE(open_now) << "X2 KeyNav 'open' hint vanished mid-glide at step " << i;
        glide_checked++;
      }
      if (open_settled) saw_open = true;
    }
    EXPECT_TRUE(saw_open) << "Never reached an openable row on Settings root";
    EXPECT_GT(glide_checked, 0) << "Never exercised row-to-row glide::to() hint check";

    // 3. Every allowed top-level screen actually opens (never bouncing to "home")
    // and escapes back to Home cleanly via PAD_RETURN.
    static const char* const ALLOWED_OPEN[] = {
      "chats", "settings", "map", "diag", "clock", "compass", "gps", "battery"
    };
    for (const char* name : ALLOWED_OPEN) {
      sim_open(name);
      pass(350, 20);
      ASSERT_TRUE(allowedLvglScreen(screen())) << name;
      ASSERT_NE(screen(), "home") << "Allowed screen bounced to home: " << name;
      pressKey(PAD_DOWN);
      pressKey(PAD_RIGHT);
      for (int i = 0; i < 5 && screen() != "home"; i++) pressKey(PAD_RETURN);
      EXPECT_EQ(screen(), "home") << "X2 PAD_RETURN failed to escape " << name;
    }
  });
}

// #5 (Round 40 High + LVGL HistoryStore): In-place channel secret overwrite on
// LVGL clears prior RAM history, unread count, and OwnWords so reusing the slot
// as a Kid channel leaks nothing, while pure rename preserves history.
TEST(LvglKidModeOracles, ChannelSlotReuseAndOwnWordsOracle) {
  with("lvgl-kid-ch-slot-reuse", [] {
    FakeChannel adults(1, "#adults", 0x42);
    adults.setUp();
    ASSERT_TRUE(ui_task.core().sendChannelText(1, "LvglAdultOwnWord"));
    pass(250, 20);
    adults.say("Mom", "LvglSecretAdultMsg");
    pass(300, 20);
    ASSERT_GE(ui_task.core().history.histCountForChannel(1), 2);
    ASSERT_GE(ui_task.core().history.chUnread(1), 1);

    // Pre-overwrite positive controls: message visible in thread AND OwnWords indexes LvglAdultOwnWord.
    ui_task.openChannel(1);
    pass(300, 20);
    ASSERT_TRUE(there("LvglSecretAdultMsg"));
    ui_task.showHome();
    pass(150, 20);
    adults.say("Mom", "LvglSecondUnread");
    pass(250, 20);
    ASSERT_GE(ui_task.core().history.chUnread(1), 1);
    {
      suggest::Own::Entry buf[32];
      suggest::Own own(buf, 32);
      suggest::gather(own, ui_task.core().history);
      suggest::Offer pre;
      suggest::Finder::find("LvglAd", suggest::Dict{}, &own, pre);
      ASSERT_GT(pre.n, 0) << "OwnWords precondition missing before overwrite";
    }

    // Pure rename (same secret 0x42) preserves RAM messages & unread.
    auto setCh = [](uint8_t slot, const char* name, uint8_t sec_b) {
      Frame f{ 32, slot };
      f.insert(f.end(), name, name + strlen(name));
      f.resize(2 + 32, 0);
      uint8_t sec[16] = {};
      if (sec_b) memset(sec, sec_b, sizeof(sec));
      f.insert(f.end(), sec, sec + sizeof(sec));
      ASSERT_EQ(ask(f), Frame{ RESP_OK });
    };
    setCh(1, "#adults2", 0x42);
    pass(150, 20);
    EXPECT_GE(ui_task.core().history.histCountForChannel(1), 3);
    EXPECT_GE(ui_task.core().history.chUnread(1), 1);

    // Secret overwrite (0x99) wipes RAM history, unread, and OwnWords immediately.
    setCh(1, "#kids", 0x99);
    pass(150, 20);
    EXPECT_EQ(ui_task.core().history.histCountForChannel(1), 0);
    EXPECT_EQ(ui_task.core().history.chUnread(1), 0);

    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #kids"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(300, 20);
    ui_task.showChats();
    pass(300, 20);
    EXPECT_EQ(screen(), "thread");
    assertNoCanariesInTree({ "LvglSecretAdultMsg", "LvglAdultOwnWord" }, "lvgl-reused-slot");

    suggest::Own::Entry buf[32];
    suggest::Own own(buf, 32);
    suggest::gather(own, ui_task.core().history);
    suggest::Offer off;
    suggest::Finder::find("LvglAd", suggest::Dict{}, &own, off);
    EXPECT_EQ(off.n, 0) << "OwnWords leaked overwritten channel word on LVGL";
  });
}

// #6 (PR #106 + Rounds 18-24): Exhaustive LVGL PIN buffer scrubbing across all
// entry surfaces and exit edges (sleep, lock, Kid Mode toggle, refreshLock swap,
// 5-try lockout, popup close, screen jump).
TEST(LvglKidModeOracles, LvglPinScrubAllExitEdgesOracle) {
  with("lvgl-kid-pin-scrub-edges", [] {
    FakeChannel fam(1, "#family", 0x42);
    fam.setUp();
    ASSERT_EQ(cli("set lock.pin 4321"), "OK");
    ASSERT_EQ(cli("set lock.kid.channel #family"), "OK");

    // 1. pinSetupPopup (dirtying BOTH _pin_new after stage-1 confirm AND _pin_entry) ->
    // sleep / lock / set lock.kid on / newScreen jump.
    for (int edge = 0; edge < 4; edge++) {
      ASSERT_EQ(cli("set lock.kid off"), "OK");
      ui_task.simSleep(false);
      ui_task.simLock(false);
      pass(150, 20);
      ui_task.pinSetupPopup();
      pass(150, 20);
      ui_task.pinSetupKey("7");
      ui_task.pinSetupKey("8");
      ui_task.pinSetupKey("9");
      ui_task.pinSetupKey("0");
      ui_task.pinSetupKey(LV_SYMBOL_OK);   // populates _pin_new, prompts "Once more"
      ui_task.pinSetupKey("1");
      ui_task.pinSetupKey("2");            // also populates _pin_entry
      ASSERT_FALSE(ui_task.simPinBuffersZero()) << "pinSetup dirty precondition edge=" << edge;
      switch (edge) {
        case 0: ui_task.simSleep(true); break;
        case 1: ui_task.simLock(true); break;
        case 2: ASSERT_EQ(cli("set lock.kid on"), "OK"); break;
        case 3: ui_task.showSettings(); break;
      }
      pass(200, 20);
      EXPECT_TRUE(ui_task.simPinBuffersZero()) << "pinSetup not scrubbed at edge=" << edge;
    }

    // 2. kidUnlockPopup -> sleep / lock / set lock.kid off / wrong submit / close.
    for (int edge = 0; edge < 5; edge++) {
      ui_task.simSleep(false);
      ui_task.simLock(false);
      ASSERT_EQ(cli("set lock.pin 4321"), "OK");
      ASSERT_EQ(cli("set lock.kid on"), "OK");
      pass(200, 20);
      ui_task.kidUnlockPopup();
      pass(150, 20);
      ui_task.kidUnlockKey("1");
      ui_task.kidUnlockKey("2");
      ASSERT_FALSE(ui_task.simPinBuffersZero()) << "kidUnlock dirty precondition edge=" << edge;
      switch (edge) {
        case 0: ui_task.simSleep(true); break;
        case 1: ui_task.simLock(true); break;
        case 2: ASSERT_EQ(cli("set lock.kid off"), "OK"); break;
        case 3: ui_task.kidUnlockKey(LV_SYMBOL_OK); break;
        case 4: ui_task.kidUnlockClose(); break;
      }
      pass(200, 20);
      EXPECT_TRUE(ui_task.simPinBuffersZero()) << "kidUnlock not scrubbed at edge=" << edge;
    }

    // 2b. Lock-screen PIN card -> refreshLock PIN-to-slider swap on set lock.kid on.
    ui_task.simSleep(false);
    ui_task.simLock(false);
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(150, 20);
    ui_task.simLock(true);
    pass(150, 20);
    ui_task.pinKey("4");
    ui_task.pinKey("3");
    ASSERT_FALSE(ui_task.simPinBuffersZero());
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(200, 20);
    EXPECT_TRUE(ui_task.simPinBuffersZero()) << "refreshLock swap did not scrub _pin_entry";

    // 3. SCR_THREAD unseen unread preservation across asleep CLI disable (Round 29).
    ui_task.simSleep(false);
    ui_task.simLock(false);
    ASSERT_EQ(cli("set lock off"), "OK");
    ASSERT_EQ(cli("set display.wake off"), "OK");
    ASSERT_EQ(cli("set lock.kid on"), "OK");
    pass(200, 20);
    ui_task.showChats();
    pass(200, 20);
    ASSERT_EQ(screen(), "thread");
    ui_task.simSleep(true);
    pass(150, 20);
    fam.say("Mom", "Unread while asleep");
    pass(250, 20);
    ASSERT_EQ(ui_task.core().history.chUnread(1), 1);
    ASSERT_EQ(cli("set lock.kid off"), "OK");
    pass(250, 20);
    EXPECT_TRUE(ui_task.locked());
    EXPECT_EQ(ui_task.core().history.chUnread(1), 1)
        << "Asleep CLI disable cleared unseen channel unread count";
  });
}

#else

TEST(LvglKidModeOraclesDisabled, CompiledOutCleanly) {
  with("lvgl-kid-oracles-disabled", [] {
    EXPECT_FALSE(the_mesh.kidModeActive());
    EXPECT_FALSE(ui_task.kidModeActive());
  });
}

#endif

FIRMWARE_TEST_MAIN_NO_DEVICE()
