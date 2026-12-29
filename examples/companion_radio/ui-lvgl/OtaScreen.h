#pragma once
#include "../TextFit.h"
#include "../ui-core/JsonText.h"
// Settings > System > Firmware update: one-button OTA from this fork's GitHub
// Releases. The latest release's app image for this board (the asset whose
// name ends in OTA_ASSET_SUFFIX, published by build-solo-firmwares.yml) is
// streamed over verified TLS (the framework's Mozilla CA bundle) straight into
// the idle OTA slot; the device then restarts into it. Settings, contacts and
// messages live outside the app slots and are kept.
//
// Needs Arduino-ESP32 3.x for the CA bundle: the sim says so instead of
// offering the update.
//
// Single-TU fragment: included at the end of ui-lvgl/UITask.cpp.

#ifndef OTA_REPO
  #define OTA_REPO "MarekZegare4/MeshCore-Solo"
#endif

#if defined(ESP32) && defined(OTA_ASSET_SUFFIX) && defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  #define OTA_SUPPORTED 1
  #include <Update.h>
  #include <NetworkClientSecure.h>
  #include <HTTPClient.h>
  extern const uint8_t ota_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
  extern const uint8_t ota_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");
#else
  #define OTA_SUPPORTED 0
#endif

namespace ota {

enum State : uint8_t { IDLE, CONNECTING, CHECKING, CHECKED, INSTALLING, DONE, FAILED, CANCELLED };
static uint8_t s_state = IDLE;
static bool s_cancel = false;
static uint8_t loadState() { return __atomic_load_n(&s_state, __ATOMIC_ACQUIRE); }
static void storeState(uint8_t st) { __atomic_store_n(&s_state, st, __ATOMIC_RELEASE); }
static bool loadCancel() { return __atomic_load_n(&s_cancel, __ATOMIC_ACQUIRE); }
static void storeCancel(bool v) { __atomic_store_n(&s_cancel, v, __ATOMIC_RELEASE); }
static char s_msg[96] = "";          // why it failed / what was found
static char s_latest[24] = "";       // the release tag
static char s_url[256] = "";         // the asset's download URL
static volatile uint32_t s_size = 0, s_written = 0;
static uint32_t s_since = 0;         // WiFi connect start / restart countdown
static bool s_newer = false;         // the release is newer than this build
static bool s_net_held = false;      // OTA acquired WiFi and still needs a release on FAILED/up-to-date/sleep
static uint8_t s_job = 0;            // what the task does once the WiFi is up: 1 check, 2 install

// "v1.28" / "1.28.3" / "v2.0-rc1" -> comparable number; 0 when it isn't a
// version (a dev build). A release candidate comes before its release
// (v2.0-rc1 < v2.0-rc2 < v2.0).
static uint32_t versionNum(const char* v) {
  if (*v == 'v' || *v == 'V') v++;
  unsigned a = 0, b = 0, c = 0, rc = 0;
  int n = sscanf(v, "%u.%u.%u", &a, &b, &c);
  if (n < 2) return 0;
  const char* r = strstr(v, "-rc");
  if (r) rc = (unsigned)atoi(r + 3);
  if (rc > 62) rc = 62;
  return (a << 22) | ((b & 1023) << 12) | ((c & 63) << 6) | (r ? rc : 63);
}

#if OTA_SUPPORTED
static bool s_running = false;
static bool isRunning() { return __atomic_load_n(&s_running, __ATOMIC_ACQUIRE); }

static void fail(const char* m) { snprintf(s_msg, sizeof(s_msg), "%s", m); storeState(FAILED); }
static State failTask(const char* m) { snprintf(s_msg, sizeof(s_msg), "%s", m); return FAILED; }

static State check(HTTPClient& http, NetworkClientSecure& tls) {
  if (loadCancel()) return CANCELLED;
  if (!http.begin(tls, "https://api.github.com/repos/" OTA_REPO "/releases/latest")) return failTask(TR("Bad release URL"));
  http.addHeader("Accept", "application/vnd.github+json");
  int code = http.GET();
  if (loadCancel()) { http.end(); return CANCELLED; }
  if (code != 200) {
    http.end();
    if (code == 404) return failTask(TR("No published release yet"));
    if (code < 0) return failTask(HTTPClient::errorToString(code).c_str());
    textfit::fmt(s_msg, sizeof(s_msg), TR("GitHub answered %d"), code);
    return FAILED;
  }
  String body = http.getString();   // tens of KB: lands in PSRAM (large mallocs do)
  http.end();
  if (loadCancel()) return CANCELLED;
  const char* b = body.c_str();
  char tag[sizeof(s_latest)] = "";
  if (!jsonr::findStr(b, "tag_name", tag, sizeof(tag))) return failTask(TR("Unexpected answer from GitHub"));
  const char* a = strstr(b, OTA_ASSET_SUFFIX "\"");   // the asset's "name" comes before its size / URL
  if (!a) { textfit::fmt(s_msg, sizeof(s_msg), TR("%s has no image for this device"), tag); return FAILED; }
  const char* sz = strstr(a, "\"size\":");
  s_size = sz ? (uint32_t)strtoul(sz + 7, nullptr, 10) : 0;
  if (!jsonr::findStr(a, "browser_download_url", s_url, sizeof(s_url)) || !s_size) return failTask(TR("Unexpected answer from GitHub"));
  uint32_t have = versionNum(FIRMWARE_VERSION), got = versionNum(tag);
  s_newer = !have || got > have;
  if (loadCancel()) return CANCELLED;
  snprintf(s_latest, sizeof(s_latest), "%s", tag);
  return CHECKED;
}

static State install(HTTPClient& http, NetworkClientSecure& tls) {
  s_written = 0;
  if (loadCancel()) return CANCELLED;
  if (!http.begin(tls, s_url)) return failTask(TR("Bad download URL"));
  int code = http.GET();   // github.com answers with a redirect to its download host
  if (loadCancel()) { http.end(); return CANCELLED; }
  if (code != 200) {
    http.end();
    if (code < 0) return failTask(HTTPClient::errorToString(code).c_str());
    textfit::fmt(s_msg, sizeof(s_msg), TR("Download answered %d"), code);
    return FAILED;
  }
  int len = http.getSize();
  if (len <= 0 || (uint32_t)len != s_size) { http.end(); return failTask(TR("Download size doesn't match the release")); }
  if (loadCancel()) { http.end(); return CANCELLED; }
  if (!Update.begin(len)) { textfit::fmt(s_msg, sizeof(s_msg), TR("No room for the update: %s"), Update.errorString()); http.end(); return FAILED; }
  uint8_t* buf = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t*)malloc(4096);
  NetworkClient* in = http.getStreamPtr();
  uint32_t last_data = millis();
  bool ok = buf != nullptr;
  if (!ok) textfit::copy(s_msg, sizeof(s_msg), TR("Out of memory"));
  while (ok && !loadCancel() && s_written < (uint32_t)len) {
    size_t avail = in->available();
    if (!avail || (s_written == 0 && avail < 16)) {   // the header check below wants its 16 bytes in one read
      if (!in->connected() || millis() - last_data > 20000) { textfit::copy(s_msg, sizeof(s_msg), TR("Download stalled")); ok = false; break; }
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    int n = in->readBytes(buf, avail > 4096 ? 4096 : avail);
    if (n <= 0) continue;
    last_data = millis();
    // The image header: ESP magic, and the chip (offset 12, little endian) must be this one.
    if (s_written == 0 && (n < 16 || buf[0] != 0xE9 || (buf[12] | (buf[13] << 8)) != CONFIG_IDF_FIRMWARE_CHIP_ID)) {
      textfit::copy(s_msg, sizeof(s_msg), TR("Not a firmware image for this chip"));
      ok = false;
      break;
    }
    if (loadCancel()) break;
    if (Update.write(buf, n) != (size_t)n) { textfit::fmt(s_msg, sizeof(s_msg), TR("Flash write failed: %s"), Update.errorString()); ok = false; break; }
    s_written += n;
  }
  free(buf);
  http.end();
  if (loadCancel()) { Update.abort(); return CANCELLED; }
  if (!ok) { Update.abort(); return FAILED; }
  if (!Update.end(true)) { textfit::fmt(s_msg, sizeof(s_msg), TR("Image rejected: %s"), Update.errorString()); return FAILED; }
  return DONE;
}

static void task(void*) {
  mbedtls_platform_set_calloc_free(lvport::tlsCalloc, heap_caps_free);   // TLS buffers in PSRAM
  State next = IDLE;
  {   // the connection is closed at its end, and only then let go of
    NetworkClientSecure tls;
    tls.setCACertBundle(ota_crt_bundle_start, ota_crt_bundle_end - ota_crt_bundle_start);
    tls.setHandshakeTimeout(20);
    HTTPClient http;
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setConnectTimeout(10000);
    http.setTimeout(20000);
    http.setUserAgent("MeshCore-Solo-OTA");
    next = s_job == 1 ? check(http, tls) : install(http, tls);
  }
  lvport::netLetGo();
  __atomic_store_n(&s_running, false, __ATOMIC_RELEASE);
  storeState(next == DONE ? DONE : (loadCancel() ? CANCELLED : next));
  vTaskDelete(nullptr);
}

static bool startTask() {
  storeCancel(false);
  __atomic_store_n(&s_running, true, __ATOMIC_RELEASE);
  storeState(s_job == 1 ? CHECKING : INSTALLING);
  // Idle priority, as the tile fetch (LvglPort.h): HTTPClient only yields
  // with delay(0), which at priority 1 starves IDLE0 into a watchdog reset.
  lvport::netHold();
  if (xTaskCreatePinnedToCore(task, "ota", 12288, nullptr, tskIDLE_PRIORITY, nullptr, 0) != pdPASS) {
    __atomic_store_n(&s_running, false, __ATOMIC_RELEASE);
    lvport::netLetGo();
    fail(TR("Out of memory (update task)"));
    return false;
  }
  return true;
}
#endif

}  // namespace ota

static lv_obj_t* s_ota_latest = nullptr;   // the release found, once checked

static void onOpenOta(lv_event_t* e) { (void)e; s_ui->showOta(); }
static void onOtaButton(lv_event_t* e) { (void)e; s_ui->otaAction(); }

void UITask::showOta() {
  _screen = SCR_OTA;
  buildOta();
}

// Canonical Tier-1 exclusive WiFi arbiter: none of these may overlap each other
// or allow live tiles / SNTP to hijack WiFi.
bool UITask::wifiInUse() const {
  return mapview::s_dl.active() || otaBusy() || ota::loadState() == ota::CONNECTING ||
         coverageWorkerBusy() || _wifi_scanning || s_wifi_test_ms != 0;
}

bool UITask::wifiAnyUser() const {
  return _wifi_claiming || wifiInUse() ||
         (ota::s_net_held && ota::loadState() == ota::CHECKED && ota::s_newer && _screen == SCR_OTA && !_asleep) ||
         mapview::s_dl.liveNet() || _ntp_hold_ms != 0;
}

void UITask::wifiPreemptPassive() {
  if (_screen == SCR_MAP && !kidModeActive() && mapview::s_dl.liveOn()) _map_live_paused = true;
  mapview::s_dl.liveEnd();
  wifiClockCancelPending();
}

void UITask::wifiReleaseIfIdle() {
  if (!wifiAnyUser()) lvport::netEnd();
}

bool UITask::otaBusy() const {
  const uint8_t st = ota::loadState();
  return st == ota::CHECKING || st == ota::INSTALLING || st == ota::DONE;
}

void UITask::buildOta() {
  lv_obj_t* body = newScreen(TR("Firmware update"), true);
  lv_obj_t* card = infoCard(body);
  infoRow(card, TR("Installed"), FIRMWARE_VERSION);
  s_ota_latest = infoRow(card, TR("Latest release"), "");
  _ota_status = noteLabel(body, "", THEME_FONT_BODY, theme::TEXT);
  _ota_bar = lv_bar_create(body);
  lv_obj_set_size(_ota_bar, LV_PCT(100), 10);
  lv_bar_set_range(_ota_bar, 0, 1000);
  lv_obj_set_style_bg_color(_ota_bar, lv_color_hex(theme::SURFACE), LV_PART_MAIN);
  lv_obj_set_style_bg_color(_ota_bar, lv_color_hex(theme::ACCENT), LV_PART_INDICATOR);
  _ota_btn = primaryButton(body, "", onOtaButton);
  _ota_btn_lbl = lv_obj_get_child(_ota_btn, 0);
  {
    char note[200];
    textfit::fmt(note, sizeof(note), TR("From github.com/%s releases, over WiFi. About a minute; keep the device "
                                    "charged. Settings, contacts and messages are kept."), OTA_REPO);
    groupNote(body, note);
  }
  refreshOta();
}

void UITask::refreshOta() {
  if (_screen != SCR_OTA || !_ota_status) return;
  using namespace ota;
  const uint8_t cur = loadState();
  const char* btn = TR("Check for update");
  bool bar = false, btn_on = true;
  char st[128];
  st[0] = '\0';
  switch (cur) {
    case IDLE:
    case CANCELLED:
#if OTA_SUPPORTED
      textfit::copy(st, sizeof(st), TR("Looks for a newer release on GitHub."));
#elif defined(SIM_PLATFORM)
      textfit::copy(st, sizeof(st), TR("Not available in the simulator."));
      btn_on = false;
#else
      textfit::copy(st, sizeof(st), TR("Not available in this build (needs the Arduino-ESP32 3.x firmware line)."));
      btn_on = false;
#endif
      break;
    case CONNECTING: textfit::copy(st, sizeof(st), TR("Connecting to WiFi...")); btn_on = false; break;
    case CHECKING:   textfit::copy(st, sizeof(st), TR("Asking GitHub for the latest release...")); btn_on = false; break;
    case CHECKED:
      if (s_newer) {
        textfit::fmt(st, sizeof(st), TR("%s is available."), s_latest);
        static char b[48];
        textfit::fmt(b, sizeof(b), i18n::Join(LV_SYMBOL_DOWNLOAD "  ", TR("Install %s (%.1f MB)")), s_latest, s_size / 1048576.0);
        btn = b;
      } else {
        textfit::fmt(st, sizeof(st), TR("Up to date - the latest release is %s."), s_latest);
        btn = TR("Check again");
      }
      break;
    case INSTALLING:
      textfit::fmt(st, sizeof(st), TR("Installing %s: %lu of %lu KB. Don't turn the device off."), s_latest,
               (unsigned long)(s_written / 1024), (unsigned long)(s_size / 1024));
      bar = true; btn_on = false;
      if (s_size) lv_bar_set_value(_ota_bar, (int32_t)((uint64_t)s_written * 1000 / s_size), LV_ANIM_OFF);
      break;
    case DONE:
      textfit::fmt(st, sizeof(st), TR("Installed %s - restarting..."), s_latest);
      bar = true; btn_on = false;
      lv_bar_set_value(_ota_bar, 1000, LV_ANIM_OFF);
      break;
    case FAILED:
      snprintf(st, sizeof(st), "%s", s_msg);
      btn = TR("Try again");
      break;
  }
  lv_label_set_text(_ota_status, st);
  if (s_ota_latest) infoSet(s_ota_latest, (cur == CHECKED || cur == INSTALLING || cur == DONE) ? s_latest : "");
  lv_label_set_text(_ota_btn_lbl, btn);
  if (bar) lv_obj_set_hidden(_ota_bar, false); else lv_obj_set_hidden(_ota_bar, true);
  if (btn_on) lv_obj_set_hidden(_ota_btn, false); else lv_obj_set_hidden(_ota_btn, true);
}

// The button: check (after bringing the WiFi up), then install what was found.
void UITask::otaAction() {
  if (kidBlock()) return;
#if OTA_SUPPORTED
  using namespace ota;
  const uint8_t cur = loadState();
  if (otaBusy() || cur == CONNECTING || isRunning()) return;
  bool install = cur == CHECKED && s_newer;
  char ssid[33], pass[65];
  if (!lvport::wifiAllowed()) { showToast(TR("WiFi is off - Settings > WiFi")); return; }
  if (!lvport::loadWifi(ssid, sizeof(ssid), pass, sizeof(pass))) { showToast(TR("Pick a WiFi network first - Settings > WiFi"), 3000); return; }
  if (wifiInUse()) { showToast(TR("WiFi busy (a download or an update) - try later")); return; }
  if (!install) s_latest[0] = '\0';
  s_job = install ? 2 : 1;
  _wifi_claiming = true;
  wifiPreemptPassive();
  s_net_held = true;
  bool started = true;
  if (lvport::netState() == lvport::NET_UP) started = startTask();
  else { storeCancel(false); lvport::netBegin(ssid, pass); storeState(CONNECTING); s_since = millis(); }
  _wifi_claiming = false;
  if (!started) { s_net_held = false; wifiReleaseIfIdle(); }
  refreshOta();
#endif
}

// Every loop pass (the install runs on with the screen off).
void UITask::otaTick() {
  using namespace ota;
  static Every next;
  uint8_t cur = loadState();
  if (cur == IDLE || !next.due(250)) return;
  if (cur == CANCELLED || (loadCancel() && cur != CHECKING && cur != INSTALLING && cur != DONE) ||
      (kidModeActive() && cur != IDLE && cur != DONE) ||
      ((!lvport::wifiAllowed() || lvport::wifiSavedCount() == 0) && cur != IDLE && cur != DONE)) {
    otaCancelPending();
    if (loadState() == IDLE) return;
  }
#if OTA_SUPPORTED
  cur = loadState();
  if (cur == CONNECTING) {
    int ns = lvport::netState();
    if (ns == lvport::NET_UP) {
      if (!startTask()) { s_net_held = false; wifiReleaseIfIdle(); }
    } else if (ns == lvport::NET_FAILED || millis() - s_since > 20000) {
      fail(TR("WiFi: can't connect"));
      s_net_held = false;
      wifiReleaseIfIdle();
    }
  } else if (cur == DONE) {
    if (!s_since || s_job) { s_since = millis(); s_job = 0; }
    else if (millis() - s_since > 2000) { the_mesh.savePrefs(); ESP.restart(); }
  } else if ((cur == FAILED || cur == CHECKED) && _screen != SCR_OTA) {
    otaCancelPending();
  } else if (s_net_held && (cur == FAILED || (cur == CHECKED && (!s_newer || _asleep)))) {
    s_net_held = false;
    wifiReleaseIfIdle();
  }
#endif
  refreshOta();
}

// Leaving the screen: the WiFi goes unless the update is running.
void UITask::otaLeave() {
  if (otaBusy()) { showToast(TR("Updating - wait for it to finish")); return; }
  otaCancelPending();
  showSettings();
}

void UITask::otaCancelPending() {
  using namespace ota;
  const uint8_t cur = loadState();
  if (cur == CHECKING || cur == INSTALLING) {
    storeCancel(true);
    return;
  }
  if (cur == DONE) {
    storeCancel(false);
    return;
  }
  storeCancel(false);
  if (cur != IDLE) {
    storeState(IDLE);
    s_msg[0] = '\0';
    s_latest[0] = '\0';
    s_net_held = false;
    wifiReleaseIfIdle();
    refreshOta();
  }
}
