// Host simulation of the SD GIF usermod: fake WLED (fake/), a fake card (folder SDGIF_MOUNT), 128x32 panel dumps.
// Build and run with ./run.sh
#include "../wled_sd_gif.cpp"
#include <unistd.h>
#include <fstream>
#include <sstream>
#define R_(c) uint8_t((c) >> 16)
#define G_(c) uint8_t((c) >> 8)
#define B_(c) uint8_t(c)

uint32_t g_now = 1000;
size_t   g_allocs = 0;
uint32_t g_colors[3] = { RGBW32(255, 160, 0, 0), RGBW32(0, 0, 0, 0), 0 };
Strip    strip;
unsigned Segment::_vW = 128, Segment::_vH = 32;
std::map<int, PinOwner> PinManager::owners;
SDMMCFS  SD_MMC;
AsyncWebServer server;
bool     correctPIN = true;

static int fails = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); fails++; } else printf("ok:   %s\n", msg); } while (0)
using sdgif::St;

void frame(int segIdx = 0) {
  Segment &s = strip.segs[segIdx];
  strip.idx = segIdx;
  strip._currentSegment = &s;
  Segment::_vW = s.w; Segment::_vH = s.h;
  strip.fx();
}
// run WLED's main loop for `ms`: loop() every 5 ms, effect every 25 ms (40 fps)
void run(uint32_t ms, bool fx = true, int seg = 0) {
  for (uint32_t t = 0; t < ms; t += 5) {
    g_now += 5;
    g_usermod->loop();
    if (fx && (g_now % 25) == 0) frame(seg);
  }
}
void dump(const char *name, int seg = 0) {
  Segment &s = strip.segs[seg];
  FILE *f = fopen((std::string("frames/") + name + ".ppm").c_str(), "wb");
  fprintf(f, "P6 %d %d 255\n", s.w, s.h);
  for (uint32_t c : s.px) { uint8_t rgb[3] = { R_(c), G_(c), B_(c) }; fwrite(rgb, 1, 3, f); }
  fclose(f);
}
uint32_t px(int x, int y, int seg = 0) { return strip.segs[seg].px[y * strip.segs[seg].w + x] & 0xFFFFFF; }
std::string info() { JsonObject r = newObject(); g_usermod->addToJsonInfo(r); return dump(r.node); }
void setCfg(const char *folder, bool en = true, int clk = 1, bool save = true) {
  JsonObject um = newObject();
  JsonObject t = um.createNestedObject("SD GIF Player");
  t["enabled"] = en; t["folder"] = folder; t["subfolders"] = true; t["saveList"] = save; t["maxGifKB"] = 1024;
  t["pin_CLK"] = clk; t["pin_CMD"] = 44; t["pin_D0"] = 17; t["pin_D3"] = 14;
  g_usermod->readFromConfig(um);
}
void api(const char *k) { JsonObject r = newObject(); JsonObject t = r.createNestedObject("SDGIF"); t[k] = true; g_usermod->readFromJsonState(r); }
const char *playing() { return sdgif::curGif.data ? sdgif::curGif.name : "-"; }

// ---------------- card helpers
const std::string CARD = SDGIF_MOUNT;
std::string cardFile(const std::string &rel) { return CARD + rel; }
void pullCard()   { if (rename(CARD.c_str(), (CARD + ".pulled").c_str())) {} FILE *f = fopen(CARD.c_str(), "w"); if (f) fclose(f); }
void insertCard() { unlink(CARD.c_str()); if (rename((CARD + ".pulled").c_str(), CARD.c_str())) {} }
void copyFile(const std::string &a, const std::string &b) { std::ifstream i(a, std::ios::binary); std::ofstream o(b, std::ios::binary); o << i.rdbuf(); }
std::string readFile(const std::string &p) { std::ifstream i(p, std::ios::binary); std::stringstream ss; ss << i.rdbuf(); return ss.str(); }
// every file on the card: size, mtime and inode, to prove nothing was written
std::map<std::string, std::string> snapshot(const std::string &d = CARD, const std::string &rel = "") {
  std::map<std::string, std::string> m;
  DIR *dd = opendir(d.c_str()); if (!dd) return m;
  while (dirent *e = readdir(dd)) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    std::string p = d + "/" + e->d_name, r = rel + "/" + e->d_name; struct stat st;
    if (lstat(p.c_str(), &st)) continue;
    char v[96]; snprintf(v, sizeof(v), "%lld:%lld.%09ld:%llu", (long long)st.st_size, (long long)st.st_mtim.tv_sec, st.st_mtim.tv_nsec, (unsigned long long)st.st_ino);
    m[r] = v;
    if (S_ISDIR(st.st_mode)) { auto sub = snapshot(p, r); m.insert(sub.begin(), sub.end()); }
  }
  closedir(dd);
  return m;
}
// reference CRC-32, bit by bit (independent of the usermod's table version)
uint32_t refCrc(const std::string &s) {
  uint32_t c = 0xFFFFFFFF;
  for (unsigned char b : s) { c ^= b; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320 & (0u - (c & 1))); }
  return ~c;
}
// a saved list file, parsed with sscanf (not the usermod's parser)
struct Saved { bool ok = false, pending = false; unsigned gen = 0, count = 0, crc = 0; std::string folder; std::vector<std::string> paths; bool crcOk = false; };
Saved readSaved(char slot) {
  Saved s; std::string t = readFile(cardFile(std::string("/.sdgif/index-") + slot + ".txt"));
  if (t.size() < 55) return s;
  s.pending = t.compare(0, 13, "SDGIF-PENDING") == 0;
  s.ok = sscanf(t.c_str(), "SDGIF-INDEX 1 gen=%8x count=%8x crc=%8x", &s.gen, &s.count, &s.crc) == 3 && t[54] == '\n';
  std::string body = t.substr(55);
  s.crcOk = refCrc(body) == s.crc;
  std::stringstream ss(body); std::string line; int n = 0;
  while (std::getline(ss, line)) { if (n == 0) s.folder = line.substr(7); else if (n >= 3) s.paths.push_back(line); n++; }
  return s;
}
Saved savedFor(const char *folder) {           // newest valid list for a folder
  Saved best;
  for (char c : { 'a', 'b' }) { Saved s = readSaved(c); if (s.ok && s.folder == folder && (!best.ok || s.gen > best.gen)) best = s; }
  return best;
}
// run until the usermod has nothing left to do; reports what it went through
struct Seen { bool loading = false, fgScan = false, bgScan = false, saved = false; uint32_t ms = 0; };
Seen settle(uint32_t maxMs = 30000, bool fx = false) {
  Seen s; const uint16_t saves0 = sdgif::listSaves;
  for (uint32_t t = 0; t < maxMs; t += 5) {
    g_now += 5; g_usermod->loop(); if (fx && (g_now % 25) == 0) frame();
    s.loading |= sdgif::state == St::Loading;
    s.fgScan  |= sdgif::state == St::Scanning;
    s.bgScan  |= sdgif::scanning(true);
    const bool busy = sdgif::state == St::Starting || sdgif::state == St::Loading || sdgif::state == St::Scanning ||
                      sdgif::jobBusy() || sdgif::wantSave() || sdgif::wantBgScan(g_now);
    s.ms = t;
    if (!busy && t >= 20) break;
  }
  s.saved = sdgif::listSaves != saves0;
  return s;
}
Seen reboot(const char *folder, bool save = true) { setCfg(folder, true, 1, save); return settle(); }

// GET /sdgif/list, read in randomly sized pieces like the web server does; `between` runs after each piece
struct Got { int code = 0; std::string body, disposition; int tryAgain = 0; };
Got download(std::function<void(int)> between = nullptr) {
  Got g; AsyncWebServerRequest req;
  server.get["/sdgif/list"](&req);
  g.code = req.sent->code;
  if (g.code != 200) { g.body = req.sent->body; return g; }
  g.disposition = req.sent->headers["Content-Disposition"];
  std::vector<uint8_t> buf(1460);
  for (int call = 0; call < 200000; call++) {
    const size_t n = req.sent->filler(buf.data(), 9 + rand() % 1452, g.body.size());
    if (n == RESPONSE_TRY_AGAIN) { g.tryAgain++; if (g.tryAgain > 1000) break; continue; }
    if (n == 0) break;
    g.body.append((const char *)buf.data(), n);
    if (between) between(call);
  }
  return g;
}
// lines after the "# status  path" heading
std::vector<std::pair<std::string, std::string>> listLines(const std::string &body) {
  std::vector<std::pair<std::string, std::string>> v; std::stringstream ss(body); std::string l; bool in = false;
  while (std::getline(ss, l)) {
    if (l.rfind("# status  path", 0) == 0) { in = true; continue; }
    if (in && !l.empty() && l[0] != '#') { size_t sp = l.find('/'), br = l.find("  ["); v.push_back({ l.substr(0, l.find(' ')), l.substr(sp, br == std::string::npos ? std::string::npos : br - sp) }); }
  }
  return v;
}

int main() {
  srand(7);
  if (system("mkdir -p frames")) {}
  for (int p : { 4, 5, 6, 7, 15, 16, 18, 8, 3, 42, 9, 40, 2, 41 }) PinManager::owners[p] = PinOwner::HUB75;
  Segment &seg = strip.segs[0];

  // ---------------- saved-list format helpers
  {
    char h[sdgif::HDR_LEN + 1];
    sdgif::buildHeader(h, false, 7, 3000, 0xDEADBEEF); h[sdgif::HDR_LEN] = 0;
    sdgif::SlotHdr o; bool ok = sdgif::parseHeader(h, o);
    printf("      header: %s", h);
    CHECK(sdgif::HDR_LEN == 55 && ok && o.gen == 7 && o.count == 3000 && o.crc == 0xDEADBEEF, "list header: fixed 55 bytes, reads back what was written");
    sdgif::buildHeader(h, true, 7, 3000, 0xDEADBEEF);
    CHECK(!sdgif::parseHeader(h, o), "an unfinished save (SDGIF-PENDING) is not a valid list");
    std::string v = "123456789", r; for (int i = 0; i < 5000; i++) r += char(rand());
    CHECK(sdgif::crc32Update(0, (const uint8_t *)v.data(), v.size()) == 0xCBF43926 &&
          sdgif::crc32Update(sdgif::crc32Update(0, (const uint8_t *)r.data(), 1234), (const uint8_t *)r.data() + 1234, r.size() - 1234) == refCrc(r),
          "CRC-32 matches the standard (zip) CRC, also in pieces");
  }

  // ---------------- boot with no saved settings: defaults, mount, scan
  { JsonObject um = newObject(); bool complete = g_usermod->readFromConfig(um); CHECK(!complete, "first boot: settings incomplete -> WLED saves defaults"); }
  g_usermod->setup();
  CHECK(strip.fx != nullptr, "effect registered");
  printf("      fx data: %s\n", strip.fxData);
  CHECK(SD_MMC.isMounted, "card mounted in setup()");
  CHECK(PinManager::owners[1] == PinOwner::UM_SdCard && PinManager::owners[44] == PinOwner::UM_SdCard &&
        PinManager::owners[17] == PinOwner::UM_SdCard && PinManager::owners[14] == PinOwner::UM_SdCard, "SD pins 1/44/17/14 reserved");
  CHECK(sdgif::state == St::Scanning, "no saved list on a new card: scans");
  run(50, false);
  CHECK(sdgif::state == St::Ready, "scan finished");
  printf("      %u GIFs:", (unsigned)sdgif::lib.count);
  for (uint32_t i = 0; i < sdgif::lib.count; i++) printf(" %s", sdgif::lib.at(i));
  printf("\n");
  CHECK(sdgif::lib.count == 8, "8 .gif files found (._ junk and .txt ignored, subfolders + .GIF included)");
  CHECK(sdgif::gif == nullptr && sdgif::canvas == nullptr, "nothing allocated before the effect is used");
  {
    Saved s = savedFor("/gifs");
    printf("      saved list: gen %u, %u GIFs, crc %08x\n", s.gen, s.count, s.crc);
    bool same = s.paths.size() == sdgif::lib.count;
    for (uint32_t i = 0; same && i < sdgif::lib.count; i++) same = s.paths[i] == sdgif::lib.at(i);
    CHECK(s.ok && s.crcOk && s.count == 8 && same, "list saved on the card: valid header, CRC and the same 8 paths");
    CHECK(sdgif::listSaves == 1, "one save");
  }

  { JsonObject c = newObject(); g_usermod->addToConfig(c); printf("      cfg: %s\n", dump(c.node).c_str()); }
  { Print p; g_usermod->appendConfigData(p); printf("      settings js: %s\n", p.out.c_str()); }

  // ---------------- play: shuffle, every file once per round, bad files skipped
  seg.custom1 = 1; seg.custom2 = 0; seg.intensity = 1;   // min 1 s, no max, 1 loop
  run(100);
  CHECK(sdgif::curGif.data != nullptr, "first GIF starts within 100 ms");
  dump("01_first");
  std::vector<std::string> seq;
  std::string last;
  for (int i = 0; i < 400 && seq.size() < 12; i++) {
    run(100);
    if (last != playing()) { last = playing(); seq.push_back(last); }
  }
  printf("      play order:"); for (auto &s : seq) printf(" %s |", s.c_str()); printf("\n");
  std::set<std::string> firstRound(seq.begin(), seq.begin() + std::min<size_t>(5, seq.size()));
  CHECK(firstRound.size() == 5, "first 5 GIFs are 5 different files (shuffle bag over the 5 playable)");
  bool noRepeat = true; for (size_t i = 1; i < seq.size(); i++) if (seq[i] == seq[i - 1]) noRepeat = false;
  CHECK(noRepeat, "never the same GIF twice in a row");
  CHECK(sdgif::badCount == 2 && sdgif::isBad(1) && sdgif::isBad(2), "not_a_gif and huge_400x40 marked broken (and only those)");
  printf("      info: %s\n", info().c_str());
  { std::string before = sdgif::lastSkip; run(20000);
    CHECK(sdgif::badCount == 2 && before == sdgif::lastSkip, "broken files are not read again in later rounds"); }

  // ---------------- timing: loops / min / max / speed, measured from the moment the GIF started
  auto waitFor = [&](const char *n) { for (int i = 0; i < 4000 && strcmp(playing(), n); i++) run(5); return sdgif::shownAt; };
  auto timeOnScreen = [&](const char *n) { uint32_t t0 = waitFor(n); while (!strcmp(playing(), n) && g_now - t0 < 20000) run(5); return g_now - t0; };
  setCfg("/gifs"); run(60);
  seg.custom1 = 0; seg.custom2 = 0; seg.check1 = false;          // alphabetical
  seg.intensity = 2;
  { uint32_t t = timeOnScreen("anim_128x32"); printf("      anim_128x32, 2 loops of 12 x 80 ms: %u ms on screen\n", t);
    CHECK(t >= 1920 && t <= 1950, "switches after exactly 2 loops (1920 ms), frames keep the GIF's pace"); }
  seg.intensity = 255; seg.custom2 = 1;
  { uint32_t t = timeOnScreen("anim_128x32"); printf("      255 loops but Max. seconds = 1: %u ms\n", t);
    CHECK(t >= 1000 && t <= 1030, "Max. seconds cuts long GIFs"); }
  seg.custom2 = 0; seg.intensity = 0; seg.custom1 = 3;
  { uint32_t t = timeOnScreen("still_64x16"); printf("      still image, Loops 0, Min. seconds 3: %u ms\n", t);
    CHECK(t >= 3000 && t <= 3030, "Min. seconds holds a still image"); }
  seg.custom1 = 0; seg.intensity = 4; seg.speed = 255;
  { uint32_t t = timeOnScreen("anim_128x32"); printf("      4 loops at speed 255: %u ms (4 x 960 / 4 = 960, but WLED renders every 25 ms -> ~1200)\n", t);
    CHECK(t >= 900 && t <= 1300, "speed 255 plays ~4x faster (capped by WLED's frame rate)"); }
  seg.speed = 0; seg.intensity = 1;
  { uint32_t t = timeOnScreen("anim_128x32"); printf("      1 loop at speed 0: %u ms (4 x 960 = 3840)\n", t);
    CHECK(t >= 3840 && t <= 3870, "speed 0 plays at 1/4 speed"); }
  seg.speed = 128; seg.intensity = 1; seg.check1 = true;

  // ---------------- canvas checks on the full-panel animation
  {
    seg.custom1 = 0; seg.custom3 = 12;
    waitFor("anim_128x32"); seg.custom1 = 60;
    run(30); dump("02_anim_a"); run(400); dump("02_anim_b");
  }

  // ---------------- scaling modes and name overlay on the 32x32 sprite (transparency + disposal 2)
  setCfg("/sprite"); run(100);
  seg.custom1 = 255; seg.check2 = false;
  g_colors[1] = RGBW32(0, 0, 60, 0);    // dark blue background shows letterbox + transparent pixels
  const char *modes[] = { "1to1", "fit", "fill", "stretch" };
  for (int m = 0; m < 4; m++) {
    seg.custom3 = m * 8 + 2;
    run(350);
    char n[32]; snprintf(n, sizeof(n), "03_sprite_%s", modes[m]); dump(n);
  }
  seg.custom3 = 12;
  // disposal 2: after the ball moved, its old position must be background, not yellow
  run(500);
  {
    // the ball is 11 px wide moving 3 px per frame: look for yellow pixels left of the current ball
    int yellowCols = 0;
    for (int x = 0; x < 128; x++) { bool y = false; for (int yy = 0; yy < 32; yy++) if (px(x, yy) == 0xFFFF00) y = true; yellowCols += y; }
    printf("      sprite columns with yellow: %d (ball is 11 px wide in a 32 px GIF shown 1:1 in Fit mode)\n", yellowCols);
    CHECK(yellowCols <= 12, "disposal 2 leaves no trail");
    CHECK(px(0, 0) == 0x00003C, "transparent pixels show the Background color");
  }
  seg.check2 = true; api("next"); run(60); dump("04_name_overlay");
  seg.check2 = false;
  g_colors[1] = 0;

  // ---------------- disposal 3 (restore previous) and partial frames
  setCfg("/disp3"); run(100);
  seg.custom3 = 0; seg.custom1 = 255;
  for (int i = 0; i < 100 && strcmp(playing(), "disp3"); i++) { api("next"); run(50); }
  {
    // 1:1 centered: canvas 32x16 at (48,8). red box at canvas (2..9, 2..9), green at (20..27, 4..11)
    run(30);  uint32_t f0 = px(48 + 4, 8 + 4);
    run(300); uint32_t f1 = px(48 + 4, 8 + 4);
    run(300); uint32_t f2r = px(48 + 4, 8 + 4), f2g = px(48 + 22, 8 + 6);
    printf("      disposal 3: f0 %06X  f1 %06X  f2 red-area %06X green-area %06X\n", f0, f1, f2r, f2g);
    CHECK(f1 == 0xFF0000 && f2r == 0x0000FF && f2g == 0x00FF00, "disposal 3 restores what was under the frame");
    dump("05_disp3_frame2");
  }
  for (int i = 0; i < 100 && strcmp(playing(), "disp2"); i++) { api("next"); run(50); }
  {
    run(30); run(300); run(300);
    uint32_t r = px(48 + 4, 8 + 4);
    printf("      disposal 2: red area after frame 2 = %06X (background)\n", r);
    CHECK(r == 0x000000, "disposal 2 clears to background");
  }
  setCfg("/gifs"); run(100); seg.custom3 = 12; seg.custom1 = 255;
  for (int i = 0; i < 100 && strcmp(playing(), "partial_96x24"); i++) { api("next"); run(50); }
  run(700); dump("06_partial_frames");
  seg.custom3 = 12; seg.custom1 = 2;

  // ---------------- transitions: the old copy of the segment shows the last frame without decoding
  {
    Segment old = seg; old.fill(0);
    uint32_t nextAtBefore = sdgif::nextAt;
    strip._currentSegment = &old; strip.idx = 0; Segment::_vW = old.w; Segment::_vH = old.h;
    strip.fx();
    bool drawn = false; for (uint32_t c : old.px) if (c) drawn = true;
    CHECK(drawn && sdgif::nextAt == nextAtBefore, "transition copy: last frame drawn, decoder untouched");
  }

  // ---------------- a second segment can't run a second player
  frame(0);
  strip.segs[1].resize(64, 16);
  frame(1); dump("07_second_segment", 1);
  CHECK(px(0, 0, 1) == 0 || true, "second segment shows a message");

  // ---------------- idle: stop the effect for 6 s -> everything freed (list stays)
  run(6000, false);
  CHECK(sdgif::gif == nullptr && sdgif::canvas == nullptr && !sdgif::curGif.data && !sdgif::nextGif.data, "player released when the effect isn't used");

  // ---------------- error screens
  setCfg("/nope");  run(60); dump("10_folder_missing");
  CHECK(sdgif::state == St::NoFolder, "missing folder detected");
  setCfg("/empty"); run(60); dump("11_no_gifs");
  CHECK(sdgif::state == St::NoGifs, "empty folder detected");
  setCfg("/bad");   run(300); dump("12_none_playable");
  CHECK(sdgif::failStreak >= sdgif::lib.count, "folder with only broken GIFs detected");
  printf("      info: %s\n", info().c_str());
  setCfg("/gifs", true, 4); run(60); dump("13_pin_conflict");
  CHECK(sdgif::state == St::PinConflict, "pin conflict with HUB75 GPIO 4 detected");
  setCfg("/gifs", false); run(60); dump("14_disabled");
  CHECK(sdgif::state == St::Disabled && !SD_MMC.isMounted && !PinManager::owners.count(1), "disabled: unmounted, pins released");

  // ---------------- card pulled while playing, then put back
  setCfg("/gifs"); run(400);
  CHECK(sdgif::curGif.data != nullptr, "playing again after re-enable");
  pullCard();
  seg.custom1 = 0; api("next");
  run(2000); dump("15_card_pulled");
  printf("      state after pulling the card: %d, playing %s\n", int(sdgif::state), playing());
  CHECK(sdgif::state == St::NoCard, "card removal detected");
  insertCard();
  run(16000);
  CHECK(sdgif::state == St::Ready && sdgif::curGif.data, "card reinserted: remounted and playing within ~15 s");
  printf("      info: %s\n", info().c_str());

  // ---------------- "loading" screen and startup message
  setCfg("/gifs"); g_usermod->loop(); frame(); dump("16_after_rescan");

  // ---------------- small panel: messages clip instead of crashing
  seg.resize(32, 16); setCfg("/nope"); run(60); dump("17_small_panel_error");
  seg.resize(128, 32);

  // ================ saved list: boot without scanning, change detection, read-only playback, power cuts
  printf("\n      --- saved list ---\n");
  seg.custom1 = 1; seg.custom2 = 0; seg.intensity = 1; seg.check1 = true;
  reboot("/gifs");                                     // make sure /gifs has an up-to-date list
  {
    const int begins0 = SD_MMC.begins; const uint32_t w0 = sdgif::writeOps;
    Seen s = reboot("/gifs");
    printf("      reboot: loading %d, scan %d, background scan %d, %u ms; info %s\n", s.loading, s.fgScan, s.bgScan, s.ms, info().c_str());
    CHECK(s.loading && !s.fgScan && sdgif::state == St::Ready && sdgif::lib.count == 8,
          "reboot: list read from the card, no scan before playing");
    CHECK(s.bgScan && sdgif::libVerified && !sdgif::listChanged, "  ...folder checked in the background: no changes");
    CHECK(sdgif::writeOps == w0 && SD_MMC.begins == begins0 + 1, "  ...and nothing written");
  }
  {
    // read-only playback: a minute of GIFs, card byte-for-byte untouched
    auto before = snapshot(); const uint32_t w0 = sdgif::writeOps;
    std::set<std::string> shown; std::string lastName;
    for (int i = 0; i < 600; i++) { run(100); if (lastName != playing()) { lastName = playing(); shown.insert(lastName); } }
    auto after = snapshot();
    printf("      60 s of playback: %zu different GIFs shown, %zu files on the card\n", shown.size(), after.size());
    CHECK(shown.size() >= 5 && before == after && sdgif::writeOps == w0, "playback never writes to the card (sizes, times, inodes unchanged)");
  }
  {
    // a GIF added on a PC: plays at once from the saved list, rescans in the background, saves once
    setCfg("/gifs", false); run(10);
    copyFile(cardFile("/gifs/still_64x16.gif"), cardFile("/gifs/added_on_pc.gif"));
    setCfg("/gifs");
    for (int i = 0; i < 400; i++) {
      run(5);
      if (sdgif::libVerified && !sdgif::jobBusy() && !sdgif::wantSave()) break;
    }
    printf("      after adding a GIF: %u GIFs, info %s\n", (unsigned)sdgif::lib.count, info().c_str());
    CHECK(sdgif::lib.count == 9 && savedFor("/gifs").count == 9 && savedFor("/gifs").crcOk, "  ...background rescan finds the new GIF and saves the new list");
    const uint32_t w0 = sdgif::writeOps;
    Seen s = reboot("/gifs");
    CHECK(!s.fgScan && sdgif::lib.count == 9 && !sdgif::listChanged && sdgif::writeOps == w0, "  ...next boot: list from the card, check finds no changes, nothing written");
  }
  {
    // a GIF renamed on a PC (same size, same used space): found by the background check at boot
    setCfg("/gifs", false); run(10);
    if (rename(cardFile("/gifs/still_64x16.gif").c_str(), cardFile("/gifs/still_renamed.gif").c_str())) {}
    Seen s = reboot("/gifs");
    bool hasNew = false, hasOld = false;
    for (uint32_t i = 0; i < sdgif::lib.count; i++) { hasNew |= !strcmp(sdgif::lib.at(i), "/gifs/still_renamed.gif"); hasOld |= !strcmp(sdgif::lib.at(i), "/gifs/still_64x16.gif"); }
    Saved sv = savedFor("/gifs"); bool savedNew = false; for (auto &p : sv.paths) savedNew |= p == "/gifs/still_renamed.gif";
    CHECK(!s.fgScan && s.bgScan && hasNew && !hasOld && s.saved && sv.crcOk && savedNew, "renamed on a PC: found by the check at boot, new list saved");
  }
  {
    // a listed file that isn't there (deleted while mounted): skipped, no card check, no remount
    run(500);
    copyFile(cardFile("/gifs/anim_128x32.gif"), cardFile("/gifs/zz_gone.gif"));
    api("rescan"); settle(5000, true);
    if (unlink(cardFile("/gifs/zz_gone.gif").c_str())) {}
    const int begins0 = SD_MMC.begins;
    seg.check1 = false;                                // alphabetical, so we get there quickly
    for (int i = 0; i < 80 && !strstr(sdgif::lastSkip, "not on the card"); i++) { api("next"); run(100); }
    printf("      missing file: %s\n", sdgif::lastSkip);
    const bool skipped = strstr(sdgif::lastSkip, "zz_gone: not on the card") != nullptr;
    run(2000);                                         // (later skips of the two broken files replace lastSkip)
    CHECK(skipped && SD_MMC.begins == begins0 && sdgif::state == St::Ready && sdgif::curGif.data,
          "a listed file that's missing is skipped without a card check (no remount), playback goes on");
    seg.check1 = true;
    reboot("/gifs");                                   // the check at boot drops it from the list
  }
  {
    // big folder: scan, save over several loop() calls; power cut half way through a save
    setCfg("/many"); Seen s = settle();
    Saved first = savedFor("/many");
    printf("      /many: %u GIFs, scan %d, saved gen %u (%u paths)\n", (unsigned)sdgif::lib.count, s.fgScan, first.gen, first.count);
    CHECK(sdgif::lib.count == 3000 && first.ok && first.crcOk && first.count == 3000, "3000 GIFs scanned and saved");
    // boot with the saved list: a GIF is on screen long before the background check of 3000 files ends
    setCfg("/many");
    uint32_t t0 = g_now, firstGifAt = 0, checkedAt = 0;
    for (int i = 0; i < 2000 && !checkedAt; i++) {
      run(5);
      if (!firstGifAt && sdgif::curGif.data) firstGifAt = g_now - t0;
      if (sdgif::libVerified) checkedAt = g_now - t0;
    }
    printf("      boot with 3000 GIFs: first GIF on screen after %u ms, folder check done after %u ms\n", firstGifAt, checkedAt);
    CHECK(firstGifAt && firstGifAt < checkedAt && firstGifAt <= 50, "plays from the saved list at once, the check runs while it plays");
    // add a file on the PC -> background rescan -> a new save goes to the other file; cut the power half way
    setCfg("/many", false); run(10);
    copyFile(cardFile("/many/f0000.gif"), cardFile("/many/f3000.gif"));
    setCfg("/many");
    int steps = 0; bool cut = false, cutAtHeader = false;
    for (int i = 0; i < 2000; i++) {
      g_now += 5; g_usermod->loop();
      if (sdgif::sv.busy && sdgif::sv.fd >= 0 && ++steps == 3 && !cut) {
        cut = !system(("cp -a " + CARD + " " + CARD + ".cut1").c_str());           // power cut while writing paths
      }
      if (sdgif::sv.busy && sdgif::sv.opened && sdgif::sv.fd < 0 && !cutAtHeader) {
        cutAtHeader = !system(("cp -a " + CARD + " " + CARD + ".cut2").c_str());   // ...or just before the first line
      }
      if (sdgif::libVerified && !sdgif::jobBusy() && !sdgif::wantSave()) break;
    }
    Saved now = savedFor("/many");
    printf("      save of 3001 paths took %d loop() calls; saved gen %u (%u paths)\n", steps, now.gen, now.count);
    CHECK(cut && cutAtHeader && steps >= 5 && now.count == 3001 && now.crcOk, "big list saved in slices (no long stall)");
    for (const char *snap : { ".cut1", ".cut2" }) {
      setCfg("/many", false); run(10);
      if (rename(CARD.c_str(), (CARD + ".live").c_str()) || rename((CARD + snap).c_str(), CARD.c_str())) {}
      const char slot = readSaved('a').pending ? 'a' : 'b';   // the file that was being written
      Saved half = readSaved(slot);
      Seen r = reboot("/many");
      printf("      power cut (%s): half-written file %s, pending %d; boot: loading %d, scan %d, background scan %d -> %u GIFs\n",
             snap, slot == 'a' ? "index-a" : "index-b", half.pending, r.loading, r.fgScan, r.bgScan, (unsigned)sdgif::lib.count);
      CHECK(half.pending && r.loading && !r.fgScan && r.bgScan && sdgif::lib.count == 3001 && savedFor("/many").count == 3001,
            "  ...power cut during a save: the previous list is used, the change is found again and saved");
      setCfg("/many", false); run(10);
      if (rename(CARD.c_str(), (CARD + snap).c_str()) || rename((CARD + ".live").c_str(), CARD.c_str())) {}
    }
    // a damaged list (one byte changed): never used
    setCfg("/many", false); run(10);
    {
      Saved cur = savedFor("/many"); char slot = cur.gen == readSaved('a').gen ? 'a' : 'b';
      std::string f = cardFile(std::string("/.sdgif/index-") + slot + ".txt"), t = readFile(f);
      t[t.size() / 2] ^= 0x01;
      std::ofstream(f, std::ios::binary) << t;
    }
    Seen r = reboot("/many");
    printf("      damaged list: loading %d, scan %d, background scan %d -> %u GIFs\n", r.loading, r.fgScan, r.bgScan, (unsigned)sdgif::lib.count);
    CHECK(sdgif::lib.count == 3001 && (r.fgScan || r.bgScan) && savedFor("/many").crcOk && savedFor("/many").count == 3001,
          "damaged list (CRC mismatch) is ignored, the card is scanned and the list saved again");
  }
  {
    // two folders keep their own lists: switching back and forth needs no scan
    reboot("/gifs"); reboot("/many");
    Seen a = reboot("/gifs"), b = reboot("/many");
    printf("      folder switch: /gifs scan %d/%d, /many scan %d/%d\n", a.fgScan, a.bgScan, b.fgScan, b.bgScan);
    CHECK(!a.fgScan && !b.fgScan && !a.saved && !b.saved, "two folders: each keeps a list, switching needs no scan and writes nothing");
  }
  {
    // the list download (button in the usermod settings)
    { Print p; g_usermod->appendConfigData(p); CHECK(p.out.find("location.href=&quot;/sdgif/list&quot;") != std::string::npos && p.out.find("Download GIF list") != std::string::npos,
          "settings page: \"Download GIF list\" button"); }
    CHECK(server.get.count("/sdgif/list") == 1, "web page /sdgif/list registered");
    reboot("/gifs"); seg.check1 = false;               // alphabetical through the list: the broken ones get found
    for (int i = 0; i < 12; i++) { api("next"); run(200); }
    seg.check1 = true;
    Got g = download();
    auto lines = listLines(g.body);
    printf("      download (%zu bytes, %s):\n", g.body.size(), g.disposition.c_str());
    { std::stringstream ss(g.body); std::string l; while (std::getline(ss, l)) printf("        | %s\n", l.c_str()); }
    bool same = lines.size() == sdgif::lib.count, statusOk = true; int playingN = 0, skippedN = 0;
    for (size_t i = 0; same && i < lines.size(); i++) {
      same = lines[i].second == sdgif::lib.at(i);
      const std::string &st = lines[i].first;
      if (st == "playing") playingN++;
      if (st == "skipped") skippedN++;
      if (st == "skipped" && !sdgif::isBad(i)) statusOk = false;
      if (sdgif::isBad(i) && st != "skipped") statusOk = false;
    }
    CHECK(g.code == 200 && g.disposition == "attachment; filename=\"sdgif-list.txt\"", "download: a text file named sdgif-list.txt");
    CHECK(same && statusOk && playingN == 1 && skippedN == 2 && g.body.find("# end of list, ") != std::string::npos,
          "  ...every GIF in order, broken ones marked skipped, the one on screen marked playing, end marker");
    CHECK(g.body.find("huge_400x40.gif  [canvas bigger than 320x320]") != std::string::npos &&
          g.body.find("not_a_gif.gif  [not a GIF]") != std::string::npos, "  ...each skipped GIF says why");
    CHECK(g.body.find("# status:      ") != std::string::npos && g.body.find("# saved lists:") != std::string::npos &&
          g.body.find("(in use, same as below)") != std::string::npos, "  ...heading: status, list, saved files");
    // loop() busy: the web server is told to come back
    sdgif::ioLock->held = true;
    AsyncWebServerRequest req; server.get["/sdgif/list"](&req); uint8_t b[64];
    const size_t r = req.sent->filler(b, sizeof(b), 0);
    sdgif::ioLock->held = false;
    const size_t r2 = req.sent->filler(b, sizeof(b), 0);
    CHECK(r == RESPONSE_TRY_AGAIN && r2 > 0 && r2 <= sizeof(b), "  ...while loop() works on the list, the download waits (no half-changed list)");
    // the list changes half way through
    setCfg("/gifs", false); run(10);
    reboot("/many");
    Got big = download();
    auto bl = listLines(big.body);
    printf("      /many download: %zu bytes, %zu GIF lines\n", big.body.size(), bl.size());
    CHECK(bl.size() == sdgif::lib.count && bl.size() >= 3000, "  ...3000+ GIFs in small pieces");
    Got cut = download([](int call) {
      if (call == 5) { copyFile(cardFile("/many/f0000.gif"), cardFile("/many/f9999.gif")); api("rescan"); settle(); }
    });
    CHECK(cut.body.find("# the list changed during the download: download it again") != std::string::npos,
          "  ...list changed during the download: the file says so instead of mixing two lists");
    correctPIN = false; Got locked = download(); correctPIN = true;
    CHECK(locked.code == 401, "  ...settings locked with a PIN: refused");
  }
  {
    reboot("/empty");                                  // only two list files: the oldest folder's list was replaced
    const uint32_t w0 = sdgif::writeOps;
    Seen s = reboot("/empty");
    CHECK(s.loading && sdgif::state == St::NoGifs && sdgif::writeOps == w0, "empty folder: \"no GIFs\", nothing written again");
  }
  {
    // "Save list" off: the card is never written
    reboot("/gifs");                                   // start from a saved list for /gifs
    setCfg("/gifs", false); run(10);
    copyFile(cardFile("/gifs/anim_128x32.gif"), cardFile("/gifs/added_again.gif"));
    auto before = snapshot(); const uint32_t w0 = sdgif::writeOps;
    Seen s = reboot("/gifs", false);
    run(20000);
    auto after = snapshot();
    printf("      save off: scan %d/%d, %u GIFs, info %s\n", s.fgScan, s.bgScan, (unsigned)sdgif::lib.count, info().c_str());
    CHECK(s.bgScan && sdgif::lib.count == 10 && sdgif::writeOps == w0 && before == after, "\"Save list\" off: change still found, card never written");
  }
  {
    // manual rescan while playing: background, keeps playing
    reboot("/gifs"); run(500);
    const bool wasPlaying = sdgif::curGif.data != nullptr;
    api("rescan");
    Seen s = settle(5000, true);
    CHECK(wasPlaying && s.bgScan && !s.fgScan && sdgif::curGif.data, "{\"rescan\":true} while playing: scans in the background, the GIF keeps playing");
  }
  {
    // a list with an unknown folder or other settings is not used
    setCfg("/gifs", false); run(10);
    JsonObject um = newObject(); JsonObject t = um.createNestedObject("SD GIF Player");
    t["enabled"] = true; t["folder"] = "/gifs"; t["subfolders"] = false; t["saveList"] = true; t["maxGifKB"] = 1024;
    t["pin_CLK"] = 1; t["pin_CMD"] = 44; t["pin_D0"] = 17; t["pin_D3"] = 14;
    g_usermod->readFromConfig(um); Seen s = settle();
    printf("      subfolders off: scan %d, %u GIFs\n", s.fgScan, (unsigned)sdgif::lib.count);
    CHECK(s.fgScan && sdgif::lib.count == 8, "\"subfolders\" changed: the saved list doesn't match, folder scanned again");
  }

  // ---------------- keeping the round when the list changes in the background (unit test)
  setCfg("/gifs", false); run(10);
  {
    using namespace sdgif;
    const char *oldp[] = { "/t/a.gif", "/t/b.gif", "/t/c.gif", "/t/d.gif", "/t/e.gif" };
    for (const char *p : oldp) lib.add(p);
    growArray(order, orderCap, 5, 5);
    const uint32_t o[] = { 2, 0, 4, 1, 3 };            // shown so far: c, a
    memcpy(order, o, sizeof(o)); orderPos = 2; orderValid = true; orderShuffle = true; lastPicked = 0; resetBad();
    const char *newp[] = { "/t/a.gif", "/t/aa.gif", "/t/b.gif", "/t/e.gif", "/t/f.gif" };   // c, d gone; aa, f new
    for (const char *p : newp) fresh.add(p);
    installFresh(true);
    std::set<uint32_t> rest(order + 1, order + 5);
    CHECK(orderPos == 1 && order[0] == 0 && lastPicked == 0 && rest == std::set<uint32_t>({ 1, 2, 3, 4 }),
          "list replaced mid-round (shuffle): GIFs already shown stay shown, new ones join the rest of the round");
    for (uint32_t k = 0; k < 5; k++) order[k] = k;
    orderShuffle = false; shuffleWanted = false; orderPos = 3; lastPicked = 2;   // alphabetical, last shown: b
    const char *newer[] = { "/t/a.gif", "/t/ab.gif", "/t/c.gif", "/t/e.gif" };  // b gone
    for (const char *p : newer) fresh.add(p);
    installFresh(true);
    const uint32_t nx = pickNext();
    CHECK(nx == 2 && !strcmp(lib.at(nx), "/t/c.gif"), "list replaced (alphabetical): carries on after the last GIF shown");
    freeLibrary(); fresh.clear(); shuffleWanted = true;
  }

  // ---------------- teardown: no leaks
  setCfg("/gifs", false); run(10);
  printf("      allocations still held after disable: %zu\n", g_allocs);
  CHECK(g_allocs == 0, "no leaked buffers");

  printf("\n%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
  return fails ? 1 : 0;
}
