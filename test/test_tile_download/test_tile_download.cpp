// The map download (ui-lvgl/map/TileDownloader.h) against a made-up server
// and a folder as the card: what a job cut short remembers -- a refresh goes
// on as one, from where it stopped, with the trails as chosen -- and that a
// damaged trails tile isn't kept as "no trail here".

#include <gtest/gtest.h>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>
#include <stdlib.h>

#define PSRAM_BSS
#define TR(s) (s)
static uint32_t s_ms = 1000;
static uint32_t millis() { return s_ms; }
template <class T> static T* psramBuf(size_t n) { return (T*)calloc(n, sizeof(T)); }

namespace lvport {
enum { NET_DOWN, NET_UP, NET_FAILED };
static bool mountStorage() { return true; }
static bool s_wifi_allowed = true;
static bool wifiAllowed() { return s_wifi_allowed; }
static int  s_net_state = NET_UP;
static int  s_net_end = 0;
static std::string s_url, s_answer;
static std::vector<std::string> s_asked;
static std::set<std::string> s_broken;          // urls the server answers with a 404
static std::map<std::string, std::string> s_bodies;   // answers other than a plain tile
static int  netState() { return s_net_state; }
static void netBegin(const char*, const char*) {}
static void netEnd() { s_net_end++; }
static int  fetchStart(const char* url) { s_url = url; s_asked.push_back(url); return 1; }
static int  fetchPoll() { return s_broken.count(s_url) ? -404 : 200; }
static const uint8_t* fetchData(size_t& n) {
  s_answer = s_bodies.count(s_url) ? s_bodies[s_url] : "\x89PNG tile " + s_url;
  n = s_answer.size();
  return (const uint8_t*)s_answer.data();
}
static void fetchRelease() {}
static void fetchAbandon() {}
static const char* fetchError() { return ""; }
}  // namespace lvport

#include "../../examples/companion_radio/ui-lvgl/CardFile.h"
#include "../../examples/companion_radio/ui-lvgl/map/MapLayers.h"

namespace mapview {
static std::string s_dir;
static bool s_trails_on = false;
static const int TRAILS_MAX_Z = 18;
#define TRAILS_ROOT (mapview::s_dir + "/trails").c_str()
static const char* const TRAILS_URL = "trails/{z}/{x}/{y}";
static bool isJpeg(const uint8_t*, size_t) { return false; }
static bool isNoTilePicture(const uint8_t*, size_t) { return false; }
static int pngHasInk(const uint8_t* d, size_t n) {
  const std::string s((const char*)d, n);
  return s.find("damaged") != std::string::npos ? -1 : s.find("empty") == std::string::npos;
}
struct LiveCache {
  static void tilePath(char* out, size_t n, int z, int x, int y, uint8_t) { snprintf(out, n, "%s/live/%d/%d/%d.png", s_dir.c_str(), z, x, y); }
  void add(int, int, int, uint32_t, uint8_t) {}
} s_live_cache;
}  // namespace mapview

#include "../../examples/companion_radio/ui-lvgl/map/TileDownloader.h"

using namespace mapview;

namespace {

const TileArea AREA = { 19.0, 49.0, 21.0, 51.0, 8, 11 };

class TileDownload : public ::testing::Test {
protected:
  std::string root;
  void SetUp() override {
    char p[] = "/tmp/tilesXXXXXX";
    s_dir = mkdtemp(p);
    root = s_dir + "/maps";
    lvport::s_wifi_allowed = true;
    lvport::s_net_state = lvport::NET_UP;
    lvport::s_net_end = 0;
    lvport::s_asked.clear();
    lvport::s_broken.clear();
    lvport::s_bodies.clear();
    FILE* f = nullptr;
    makeParents((root + "/source.txt").c_str());
    f = fopen((root + "/source.txt").c_str(), "w");
    fputs("base/{z}/{x}/{y}\n", f);
    fclose(f);
  }
  void TearDown() override { if (s_dir.rfind("/tmp/tiles", 0) == 0) system(("rm -r " + s_dir).c_str()); }
  // The loop run until the job ends, or this many tiles have been asked for.
  static void run(TileDownloader& d, size_t asked = SIZE_MAX) {
    for (int i = 0; i < 200000 && d.active() && lvport::s_asked.size() < asked; i++) { d.loop(); s_ms += 100; }
  }
  std::string job() const {
    char b[200] = "";
    if (FILE* f = fopen((root + "/.job").c_str(), "r")) { if (!fgets(b, sizeof(b), f)) b[0] = '\0'; fclose(f); }
    return b;
  }
  static long size(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 ? (long)st.st_size : -1; }
};

TEST_F(TileDownload, ARefreshCutShortGoesOnFromThere) {
  const uint32_t all = countTiles(AREA);
  ASSERT_GT(all, 150u);
  { TileDownloader d(root.c_str()); ASSERT_TRUE(d.start(AREA, "", "", false, 0)); run(d); ASSERT_EQ(d.state(), TileDownloader::DONE) << d.message(); }
  EXPECT_EQ(lvport::s_asked.size(), all);
  EXPECT_EQ(job(), "");

  lvport::s_asked.clear();
  { TileDownloader d(root.c_str()); ASSERT_TRUE(d.start(AREA, "", "", true, 0)); run(d, 100); }   // the power goes
  const std::set<std::string> before(lvport::s_asked.begin(), lvport::s_asked.end());
  EXPECT_EQ(before.size(), 100u);

  lvport::s_asked.clear();
  TileDownloader d(root.c_str());
  ASSERT_TRUE(d.resume("", ""));
  run(d);
  ASSERT_EQ(d.state(), TileDownloader::DONE) << d.message();
  EXPECT_LE(lvport::s_asked.size(), all - 64);        // not from the start again
  std::set<std::string> seen = before;
  seen.insert(lvport::s_asked.begin(), lvport::s_asked.end());
  EXPECT_EQ(seen.size(), all);                        // and none left out
}

TEST_F(TileDownload, ACancelledRefreshGoesBackToTheFirstFailure) {
  { TileDownloader d(root.c_str()); d.start(AREA, "", "", false, 0); run(d); }
  lvport::s_asked.clear();
  std::string bad;
  {
    TileDownloader d(root.c_str());
    d.start(AREA, "", "", true, 0);
    run(d, 30);
    bad = lvport::s_asked.back();
    lvport::s_broken.insert(bad);
    run(d, 120);
    d.cancel();
  }
  lvport::s_broken.clear();
  lvport::s_asked.clear();
  TileDownloader d(root.c_str());
  ASSERT_TRUE(d.resume("", ""));
  run(d);
  ASSERT_FALSE(lvport::s_asked.empty());
  EXPECT_EQ(lvport::s_asked.front(), bad);
}

TEST_F(TileDownload, AResumedJobKeepsItsTrails) {
  s_trails_on = false;
  { TileDownloader d(root.c_str()); d.start(AREA, "", "", false, 1); run(d, 5); d.cancel(); }
  lvport::s_asked.clear();
  TileDownloader d(root.c_str());
  ASSERT_TRUE(d.resume("", ""));
  run(d);
  EXPECT_EQ(d.total(), 2 * countTiles(AREA));
  EXPECT_NE(size(s_dir + "/trails/8/141/86.png"), -1);
}

TEST_F(TileDownload, AJobOfAnOlderVersionResumes) {
  FILE* f = fopen((root + "/.job").c_str(), "w");
  fputs("19.000000 49.000000 21.000000 51.000000 8 9\n", f);
  fclose(f);
  s_trails_on = true;
  TileDownloader d(root.c_str());
  ASSERT_TRUE(d.resume("", ""));
  run(d);
  EXPECT_EQ(d.state(), TileDownloader::DONE);
  s_trails_on = false;
}

TEST_F(TileDownload, ADamagedTrailsTileIsNotAnEmptyOne) {
  TileArea one = { 20.0, 50.0, 20.01, 50.01, 8, 8 };
  int x, y, x1, y1;
  tileRange(one, 8, x, y, x1, y1);
  char at[40];
  snprintf(at, sizeof(at), "/8/%d/%d", x, y);
  const std::string file = s_dir + "/trails" + at + ".png";
  lvport::s_bodies["trails" + std::string(at)] = "\x89PNG damaged";
  { TileDownloader d(root.c_str()); d.start(one, "", "", false, 1); run(d); EXPECT_EQ(d.failed(), 1u); }
  EXPECT_EQ(size(file), -1);
  lvport::s_bodies["trails" + std::string(at)] = "\x89PNG empty";
  { TileDownloader d(root.c_str()); d.start(one, "", "", false, 1); run(d); EXPECT_EQ(d.failed(), 0u); }
  EXPECT_EQ(size(file), 0);
}

TEST_F(TileDownload, LiveTilesUseNetReleaseCallbackAndHonourWifiAllowed) {
  static int release_calls = 0;
  release_calls = 0;
  TileDownloader d(root.c_str());
  d.setNetRelease([]() { release_calls++; });

  // Disabling WiFi mid-session disarms live tiles via releaseNet() without direct netEnd().
  d.liveBegin("TestNet", "secret");
  ASSERT_TRUE(d.liveOn());
  d.liveRequest(8, 141, 86, 0);
  d.loop();   // LV_IDLE -> LV_CONNECTING
  EXPECT_TRUE(d.liveNet());
  d.loop();   // LV_CONNECTING -> LV_UP
  EXPECT_TRUE(d.liveNet());
  lvport::s_wifi_allowed = false;
  d.loop();
  EXPECT_FALSE(d.liveOn());
  EXPECT_FALSE(d.liveNet());
  EXPECT_EQ(lvport::s_net_end, 0);
  EXPECT_GE(release_calls, 1);

  // Three consecutive live tile failures enter LV_BACKOFF: liveNet() becomes false and releaseNet() runs.
  lvport::s_wifi_allowed = true;
  release_calls = 0;
  lvport::s_broken.insert("base/8/141/87");
  lvport::s_broken.insert("base/8/141/88");
  lvport::s_broken.insert("base/8/141/89");
  d.liveBegin("TestNet", "secret");
  d.liveRequest(8, 141, 87, 0);
  d.liveRequest(8, 141, 88, 0);
  d.liveRequest(8, 141, 89, 0);
  for (int i = 0; i < 20 && release_calls == 0; i++) { d.loop(); s_ms += 100; }
  EXPECT_GE(release_calls, 1);
  EXPECT_FALSE(d.liveNet());
  EXPECT_EQ(lvport::s_net_end, 0);
  d.liveEnd();

  // Link drop while LV_UP with empty queue releases WiFi via releaseNet() instead of leaking WIFI_STA.
  release_calls = 0;
  lvport::s_net_state = lvport::NET_UP;
  d.liveBegin("TestNet", "secret");
  d.liveRequest(8, 141, 90, 0);
  d.loop();   // LV_IDLE -> LV_CONNECTING
  d.loop();   // LV_CONNECTING -> LV_UP
  d.loop();   // fetch 8/141/90
  d.loop();   // finish fetch -> queue empty, still LV_UP
  ASSERT_TRUE(d.liveNet());
  lvport::s_net_state = lvport::NET_FAILED;
  d.loop();   // link drop -> LV_IDLE + releaseNet()
  EXPECT_FALSE(d.liveNet());
  EXPECT_GE(release_calls, 1);
  EXPECT_EQ(lvport::s_net_end, 0);
  d.liveEnd();

  // setWifiBusy() defers live-tile connection while another WiFi user owns the link.
  static bool wifi_busy = true;
  wifi_busy = true;
  d.setWifiBusy([]() { return wifi_busy; });
  lvport::s_net_state = lvport::NET_UP;
  d.liveBegin("TestNet", "secret");
  d.liveRequest(8, 141, 91, 0);
  d.loop();
  d.loop();
  EXPECT_FALSE(d.liveNet());
  wifi_busy = false;
  d.loop();
  EXPECT_TRUE(d.liveNet());
  // Failed TileDownloader::start() validation does not clear liveNet() or leak WiFi.
  TileArea bad_zoom = { 19.0, 49.0, 21.0, 51.0, 20, 19 };
  EXPECT_FALSE(d.start(bad_zoom, "TestNet", "secret", false, 0));
  EXPECT_TRUE(d.liveNet());
  d.liveEnd();
}

}  // namespace

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
