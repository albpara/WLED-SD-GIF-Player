// WLED SD GIF Player: a WLED 16 usermod that plays GIFs from an SD card on a 2D matrix, on its own.
// Made for the Waveshare ESP32-S3-RGB-Matrix (its TF slot gives the default pins); any ESP32 / ESP32-S3
// with an SD/MMC host and PSRAM can use it.
//
// Everything lives in this usermod, nothing in WLED's core or in the stock sd_card usermod is touched:
//
//  - Mounts the card itself (SD/MMC host, 1-bit mode, pins configurable in the usermod settings).
//  - Keeps the list of GIFs in PSRAM. It comes from a scan of a configurable folder (optionally with
//    subfolders), or at boot from the list an earlier scan saved on the card (folder /.sdgif), so a big
//    collection isn't scanned every time.
//  - Notices GIFs added, deleted or renamed on a PC: it plays from the saved list straight away and checks
//    the folder in the background (reading only). Only if the GIFs really changed is the new list saved.
//    (The card's "free space" field in FAT32's FSInfo would be cheaper, but Windows doesn't keep it up to date.)
//  - Writes to the card only to save that list, right after a scan that found changes. Booting with an
//    up-to-date list, playback and everything else only read, so pulling the card or the power out is
//    harmless then. Saves alternate between two files, so an interrupted save leaves the previous list
//    intact. "Save list" off in the settings: the usermod never writes to the card at all.
//  - Loads one GIF at a time from the card into PSRAM, in small slices from loop(), and preloads
//    the next one while the current one plays, so switching is instant. Nothing is written to flash.
//  - Adds an "SD GIF" effect that decodes from RAM (bitbank2 AnimatedGIF, which WLED already ships)
//    into its own canvas and scales it onto the segment.
//  - Shows on the panel why nothing is playing (no card, folder missing, no GIFs, ...) and reports
//    the same on WLED's Info page.
//
// JSON API: {"SDGIF":{"next":true}} skips to the next GIF, {"SDGIF":{"rescan":true}} remounts the card
// and scans the folder again (in the background if a list is playing).
// GET /sdgif/list (button in the usermod settings): the list in memory as a text file, for troubleshooting.

#include "wled.h"

#include "soc/soc_caps.h"
#if !defined(ARDUINO_ARCH_ESP32) || !defined(SOC_SDMMC_HOST_SUPPORTED)
  #error "WLED SD GIF Player needs an ESP32 with an SD/MMC host (ESP32-S3 or classic ESP32)"
#endif
#ifndef WLED_ENABLE_GIF
  #error "WLED SD GIF Player needs WLED's GIF support (WLED_ENABLE_GIF, set for all ESP32 builds)"
#endif

#include <new>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <SD_MMC.h>
#include <AnimatedGIF.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// ------------------------------------------------------------------------------------------------ default pins
// The Waveshare ESP32-S3-RGB-Matrix wires its TF slot as CLK 1, CMD 44, D0 17, D3 14.
// WLED's waveshare_esp32s3_32MB_hub75 env already defines them in SPI terms (UM_SD_*), which map
// onto SD-mode lines as SCK = CLK, MOSI = CMD, MISO = D0, CS = D3. Override with -D SDGIF_PIN_xxx=n.
#ifndef SDGIF_PIN_CLK
  #ifdef UM_SD_CLOCK
    #define SDGIF_PIN_CLK UM_SD_CLOCK
  #else
    #define SDGIF_PIN_CLK 1
  #endif
#endif
#ifndef SDGIF_PIN_CMD
  #ifdef UM_SD_PICO
    #define SDGIF_PIN_CMD UM_SD_PICO
  #else
    #define SDGIF_PIN_CMD 44
  #endif
#endif
#ifndef SDGIF_PIN_D0
  #ifdef UM_SD_POCI
    #define SDGIF_PIN_D0 UM_SD_POCI
  #else
    #define SDGIF_PIN_D0 17
  #endif
#endif
#ifndef SDGIF_PIN_D3
  #ifdef UM_SD_SELECT
    #define SDGIF_PIN_D3 UM_SD_SELECT
  #else
    #define SDGIF_PIN_D3 14
  #endif
#endif

#ifndef SDGIF_MOUNT
  #define SDGIF_MOUNT "/sdcard"
#endif

namespace sdgif {

// ------------------------------------------------------------------------------------------------ constants
constexpr char     SD_MOUNT[]       = SDGIF_MOUNT;  // VFS mount point of the card
constexpr size_t   SD_MOUNT_LEN     = sizeof(SD_MOUNT) - 1;
constexpr char     LIST_DIR[]       = "/.sdgif";      // saved lists, on the card (index-a.txt, index-b.txt)
constexpr uint8_t  MAX_DIR_DEPTH    = 5;            // folder + 4 levels of subfolders
constexpr size_t   MAX_PATH_LEN     = 256;
constexpr uint32_t MAX_GIFS         = 65535;
constexpr uint16_t MAX_CANVAS       = MAX_WIDTH;    // AnimatedGIF's limit (320); used for the height too
constexpr uint32_t OWNER_TIMEOUT_MS = 1000;         // another segment may take over the player after this
constexpr uint32_t IDLE_RELEASE_MS  = 5000;         // effect unused this long: free decoder and buffers
constexpr uint32_t RETRY_MS         = 15000;        // retry mounting / scanning while the effect shows an error
constexpr uint32_t SLICE_MS         = 6;            // SD work per loop() call
constexpr size_t   READ_CHUNK       = 8192;
constexpr size_t   WRITE_CHUNK      = 4096;         // saving the list: written in whole sectors
constexpr uint32_t SCAN_PER_STEP    = 256;          // at most this many folder entries per loop() call
constexpr uint32_t SAVE_PER_STEP    = 512;          // paths written per loop() call
constexpr uint8_t  LOAD_PER_STEP    = 4;            // READ_CHUNKs of the saved list per loop() call
constexpr uint8_t  MAX_IO_ERRORS    = 3;            // read errors in a row before giving up on the card
constexpr uint32_t NAME_SHOW_MS     = 3000;
constexpr uint32_t LOADING_MSG_MS   = 600;          // show "loading" only if the first GIF takes longer
constexpr uint32_t CANVAS_EMPTY     = 0xFF000000;   // canvas marker: GIF pixels always have W = 0
constexpr uint8_t  NO_OWNER         = 255;
constexpr uint8_t  NO_SLOT          = 255;

constexpr uint32_t COL_ERROR = RGBW32(255, 40, 0, 0);

// ------------------------------------------------------------------------------------------------ 3x5 font
// Tom Thumb by Robey Pointer (public domain), as packed in WLED's font_tom_thumb_6px.h:
// ASCII 32..126, 3x6 cells, 18 bits per glyph, row by row, MSB first.
const uint8_t TOM_THUMB[] PROGMEM = {
  0x00,0x00,0x00, 0x49,0x04,0x00, 0xB4,0x00,0x00, 0xBE,0xFA,0x00, 0x79,0xE4,0x00, 0x85,0x42,0x00, 0xDB,0xD6,0x00, 0x48,0x00,0x00,  // 32-39
  0x52,0x44,0x00, 0x89,0x28,0x00, 0xAA,0x80,0x00, 0x0B,0xA0,0x00, 0x00,0x28,0x00, 0x03,0x80,0x00, 0x00,0x04,0x00, 0x25,0x48,0x00,  // 40-47
  0x76,0xDC,0x00, 0x59,0x24,0x00, 0xC5,0x4E,0x00, 0xC5,0x1C,0x00, 0xB7,0x92,0x00, 0xF3,0x1C,0x00, 0x73,0xDE,0x00, 0xE5,0x48,0x00,  // 48-55
  0xF7,0xDE,0x00, 0xF7,0x9C,0x00, 0x08,0x20,0x00, 0x08,0x28,0x00, 0x2A,0x22,0x00, 0x1C,0x70,0x00, 0x88,0xA8,0x00, 0xE5,0x04,0x00,  // 56-63
  0x57,0xC6,0x00, 0x57,0xDA,0x00, 0xD7,0x5C,0x00, 0x72,0x46,0x00, 0xD6,0xDC,0x00, 0xF3,0xCE,0x00, 0xF3,0xC8,0x00, 0x73,0xD6,0x00,  // 64-71
  0xB7,0xDA,0x00, 0xE9,0x2E,0x00, 0x24,0xD4,0x00, 0xB7,0x5A,0x00, 0x92,0x4E,0x00, 0xBF,0xDA,0x00, 0xBF,0xFA,0x00, 0x56,0xD4,0x00,  // 72-79
  0xD7,0x48,0x00, 0x56,0xF6,0x00, 0xD7,0xEA,0x00, 0x71,0x1C,0x00, 0xE9,0x24,0x00, 0xB6,0xD6,0x00, 0xB6,0xA4,0x00, 0xB7,0xFA,0x00,  // 80-87
  0xB5,0x5A,0x00, 0xB5,0x24,0x00, 0xE5,0x4E,0x00, 0xF2,0x4E,0x00, 0x11,0x10,0x00, 0xE4,0x9E,0x00, 0x54,0x00,0x00, 0x00,0x0E,0x00,  // 88-95
  0x88,0x00,0x00, 0x19,0xDE,0x00, 0x9A,0xDC,0x00, 0x0E,0x46,0x00, 0x2E,0xD6,0x00, 0x0E,0xE6,0x00, 0x2B,0xA4,0x00, 0x0E,0xF2,0x80,  // 96-103
  0x9A,0xDA,0x00, 0x41,0x24,0x00, 0x20,0x9A,0x80, 0x97,0x6A,0x00, 0xC9,0x2E,0x00, 0x1F,0xFA,0x00, 0x1A,0xDA,0x00, 0x0A,0xD4,0x00,  // 104-111
  0x1A,0xDD,0x00, 0x0E,0xD6,0x40, 0x0E,0x48,0x00, 0x0F,0x3C,0x00, 0x5D,0x26,0x00, 0x16,0xD6,0x00, 0x16,0xF4,0x00, 0x17,0xFE,0x00,  // 112-119
  0x15,0x2A,0x00, 0x16,0xB2,0x80, 0x1D,0xEE,0x00, 0x6A,0x26,0x00, 0x48,0x24,0x00, 0xC8,0xAC,0x00, 0x78,0x00,0x00,                  // 120-126
};
constexpr int GLYPH_ADVANCE = 4;   // 3 px + 1 px spacing
constexpr int TEXT_H        = 6;

// ------------------------------------------------------------------------------------------------ settings
struct Config {
  bool     enabled    = true;
  bool     subfolders = true;
  bool     saveList   = true;    // keep the list on the card; off = never write to the card
  uint16_t maxKB      = 1024;
  int8_t   pinClk     = SDGIF_PIN_CLK;
  int8_t   pinCmd     = SDGIF_PIN_CMD;
  int8_t   pinD0      = SDGIF_PIN_D0;
  int8_t   pinD3      = SDGIF_PIN_D3;
  char     folder[64] = "/gifs";
};

Config cfg;                     // in use (main loop only)
Config cfgNew;                  // written by readFromConfig(), which can run in the web server task
volatile bool cfgDirty  = false;
volatile bool reqRescan = false;
volatile bool reqNext   = false;
volatile bool otaBusy   = false;

// ------------------------------------------------------------------------------------------------ state
enum class St : uint8_t { Disabled, Starting, BadPins, PinConflict, NoCard, CardError, NoFolder, Loading, Scanning, NoGifs, Ready };

St               state         = St::Starting;
bool             mounted       = false;
bool             pinsHeld      = false;
managed_pin_type heldPins[4];
uint32_t         lastStartTry  = 0;
uint64_t         cardBytes     = 0;
char             detail[48]    = "";   // extra text for BadPins / PinConflict
char             lastSkip[96]  = "";
uint32_t         failStreak    = 0;    // failures in a row, any reason (gives up when >= lib.count)
uint8_t          openFails     = 0;    // consecutive open() failures, triggers a card check
uint8_t          ioErrors      = 0;    // scans that hit a read error, in a row
bool             forceScan     = false;// next start: scan, don't use the saved list

// loop() and the OTA hook hold this while they work; the list download (web server task) reads the list
// only when it can take it. Everything else that changes the list runs inside loop().
SemaphoreHandle_t ioLock = nullptr;

// ------------------------------------------------------------------------------------------------ helpers
template <typename T>
bool growArray(T *&arr, uint32_t &cap, uint32_t need, uint32_t initial) {
  if (need <= cap) return true;
  uint32_t nc = cap ? cap : (initial ? initial : 1);
  while (nc < need) nc *= 2;
  T *n = static_cast<T *>(p_malloc(size_t(nc) * sizeof(T)));
  if (!n) return false;
  if (arr) { memcpy(n, arr, size_t(cap) * sizeof(T)); p_free(arr); }
  arr = n;
  cap = nc;
  return true;
}

template <typename T>
void freeArray(T *&arr, uint32_t &cap) {
  if (arr) p_free(arr);
  arr = nullptr;
  cap = 0;
}

inline bool getBit(const uint32_t *b, uint32_t i) { return (b[i >> 5] >> (i & 31)) & 1; }
inline void setBit(uint32_t *b, uint32_t i)       { b[i >> 5] |= 1u << (i & 31); }

// "/gifs/sub/Some Name.gif" -> "Some Name"
void baseName(const char *path, char *out, size_t outLen) {
  const char *b = strrchr(path, '/');
  b = b ? b + 1 : path;
  size_t n = strlen(b);
  if (n > 4 && strcasecmp(b + n - 4, ".gif") == 0) n -= 4;
  if (n >= outLen) n = outLen - 1;
  memcpy(out, b, n);
  out[n] = '\0';
}

void normalizeFolder(char *f, size_t len) {
  char tmp[64];
  size_t j = 0;
  const char *s = f;
  while (*s == ' ') s++;
  if (*s != '/' && *s != '\\') tmp[j++] = '/';
  for (; *s && j < sizeof(tmp) - 1; s++) tmp[j++] = (*s == '\\') ? '/' : *s;
  while (j > 1 && (tmp[j - 1] == '/' || tmp[j - 1] == ' ')) j--;   // no trailing slash (except "/")
  tmp[j] = '\0';
  strlcpy(f, tmp, len);
}

// CRC-32 (the zip/PNG one, so a PC can check a saved list with any CRC tool), 16-entry table
uint32_t crc32Update(uint32_t crc, const uint8_t *p, size_t n) {
  static const uint32_t T[16] = { 0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
                                  0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C };
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    crc = (crc >> 4) ^ T[crc & 15];
    crc = (crc >> 4) ^ T[crc & 15];
  }
  return ~crc;
}

// SD transfers: internal RAM if possible (the SD host can't DMA into PSRAM), else PSRAM (the driver bounces it)
uint8_t *allocIoBuf(size_t n, bool &dma) {
  uint8_t *b = static_cast<uint8_t *>(heap_caps_malloc(n, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  dma = b != nullptr;
  if (!b) b = static_cast<uint8_t *>(p_malloc(n));
  return b;
}
void freeIoBuf(uint8_t *&b, bool dma) {
  if (b) { if (dma) heap_caps_free(b); else p_free(b); }
  b = nullptr;
}

// ------------------------------------------------------------------------------------------------ file lists
// paths relative to the card root ("/gifs/sub/a.gif"), sorted case-insensitively
struct List {
  char     *pool  = nullptr;  uint32_t used  = 0, poolCap = 0;
  uint32_t *offs  = nullptr;  uint32_t count = 0, offsCap = 0;    // offsets into pool
  bool      full  = false;                                        // stopped at MAX_GIFS (or out of PSRAM)

  const char *at(uint32_t i) const { return pool + offs[i]; }
  bool add(const char *rel) {
    if (count >= MAX_GIFS) return false;
    const uint32_t len = strlen(rel) + 1;
    if (!growArray(pool, poolCap, used + len, 16384)) return false;
    if (!growArray(offs, offsCap, count + 1, 256))    return false;
    memcpy(pool + used, rel, len);
    offs[count++] = used;
    used += len;
    return true;
  }
  void clear() {
    freeArray(pool, poolCap);
    freeArray(offs, offsCap);
    used = count = 0;
    full = false;
  }
};

// total order: case-insensitive like FAT, ties (only possible off FAT) broken by case
int pathCmp(const char *a, const char *b) {
  const int c = strcasecmp(a, b);
  return c ? c : strcmp(a, b);
}

const char *sortPool = nullptr;
int compareOffs(const void *a, const void *b) {
  return pathCmp(sortPool + *static_cast<const uint32_t *>(a), sortPool + *static_cast<const uint32_t *>(b));
}
void sortList(List &l) {
  if (l.count < 2) return;
  sortPool = l.pool;
  qsort(l.offs, l.count, sizeof(uint32_t), compareOffs);
}

bool sameList(const List &a, const List &b) {
  if (a.count != b.count || a.full != b.full) return false;
  for (uint32_t i = 0; i < a.count; i++) if (strcmp(a.at(i), b.at(i)) != 0) return false;
  return true;
}

// first entry that sorts after p
uint32_t upperBound(const List &l, const char *p) {
  uint32_t lo = 0, hi = l.count;
  while (lo < hi) {
    const uint32_t m = (lo + hi) / 2;
    if (pathCmp(l.at(m), p) <= 0) lo = m + 1; else hi = m;
  }
  return lo;
}

List      lib;      // the list being played
List      fresh;    // being built by a scan or read from the saved list; replaces lib when complete
uint32_t *order    = nullptr;  uint32_t orderCap = 0, orderPos = 0;    // play order (shuffled or sorted)
bool      orderValid   = false;
bool      orderShuffle = true;
bool      shuffleWanted = true;   // effect checkbox
uint32_t  lastPicked = UINT32_MAX;
// why a file can't be played: kept per file until the list changes, so it isn't read again (and the list
// download can say why)
enum class Why : uint8_t { None, Missing, CantOpen, NotGif, TooBig, Canvas, ReadError, Decode };
const char *whyText(uint8_t w) {
  static const char *const t[] = { "", "not on the card", "can't open", "not a GIF", "bigger than Max GIF KB",
                                   "canvas bigger than 320x320", "read error", "can't decode" };
  return w < sizeof(t) / sizeof(t[0]) ? t[w] : "?";
}
uint8_t  *skipWhy  = nullptr;  uint32_t skipCap = 0, badCount = 0;    // a Why per file (None = fine so far)
uint16_t  listGen  = 0;                                                // bumped whenever lib changes

void resetBad() {
  freeArray(skipWhy, skipCap);
  badCount = 0;
  if (lib.count && growArray(skipWhy, skipCap, lib.count, lib.count)) memset(skipWhy, 0, skipCap);
}

void freeLibrary() {
  lib.clear();
  freeArray(order, orderCap); orderPos = 0;
  freeArray(skipWhy, skipCap); badCount = 0;
  orderValid = false;
  lastPicked = UINT32_MAX;
  listGen++;
}

inline bool isBad(uint32_t i) { return skipWhy && i < lib.count && skipWhy[i]; }
void markBad(uint32_t i, Why w) {
  if (!skipWhy || i >= lib.count || isBad(i) || w == Why::None) return;
  skipWhy[i] = uint8_t(w);
  badCount++;
}
inline uint32_t playableCount() { return lib.count - badCount; }
inline bool     nonePlayable()  { return lib.count && (badCount >= lib.count || failStreak >= lib.count); }

bool buildOrder(bool shuffle) {
  if (!growArray(order, orderCap, lib.count, 256)) return false;
  for (uint32_t i = 0; i < lib.count; i++) order[i] = i;
  if (shuffle && lib.count > 1) {
    for (uint32_t i = lib.count - 1; i > 0; i--) {
      const uint32_t j = hw_random(i + 1);
      const uint32_t t = order[i]; order[i] = order[j]; order[j] = t;
    }
    if (order[0] == lastPicked) {                     // never the same GIF twice in a row
      const uint32_t j = 1 + hw_random(lib.count - 1);
      const uint32_t t = order[0]; order[0] = order[j]; order[j] = t;
    }
  }
  orderPos     = 0;
  orderShuffle = shuffle;
  orderValid   = true;
  return true;
}

// next file to play: a shuffle bag (every GIF once per round) or alphabetical order
uint32_t pickNext() {
  if (!lib.count || badCount >= lib.count) return UINT32_MAX;
  for (uint32_t tries = 0; tries <= 2 * lib.count; tries++) {
    if (!orderValid || orderShuffle != shuffleWanted) {
      if (!buildOrder(shuffleWanted)) return UINT32_MAX;
      if (!shuffleWanted && lastPicked < lib.count) { // continue after the last one instead of restarting
        for (uint32_t i = 0; i < lib.count; i++) if (order[i] == lastPicked) { orderPos = i + 1; break; }
      }
    }
    if (orderPos >= lib.count) {
      if (orderShuffle) { if (!buildOrder(true)) return UINT32_MAX; }
      else orderPos = 0;
    }
    const uint32_t i = order[orderPos++];
    if (isBad(i)) continue;                           // known broken: don't read it again
    lastPicked = i;
    return i;
  }
  return UINT32_MAX;
}

// `fresh` becomes the list being played. keepRound: the GIFs already shown in this round stay shown
// (new files join the rest of the round), and alphabetical order carries on after the last one.
void installFresh(bool keepRound) {
  uint32_t *newOrder = nullptr, newCap = 0, newPos = 0, newLast = UINT32_MAX;
  bool      haveOrder = false;
  const bool shuffled = orderShuffle;
  if (keepRound && orderValid && lib.count && fresh.count) {
    uint32_t *was = nullptr, wasCap = 0, *now = nullptr, nowCap = 0;
    const uint32_t ow = (lib.count + 31) / 32, nw = (fresh.count + 31) / 32;
    if (growArray(was, wasCap, ow, ow) && growArray(now, nowCap, nw, nw) && growArray(newOrder, newCap, fresh.count, fresh.count)) {
      memset(was, 0, size_t(wasCap) * sizeof(uint32_t));
      memset(now, 0, size_t(nowCap) * sizeof(uint32_t));
      for (uint32_t k = 0; k < orderPos && k < lib.count; k++) setBit(was, order[k]);
      // both lists are sorted: walk them together to map old files onto new ones
      uint32_t i = 0, j = 0, played = 0;
      while (i < lib.count && j < fresh.count) {
        const int c = pathCmp(lib.at(i), fresh.at(j));
        if (c == 0) {
          if (getBit(was, i)) { setBit(now, j); played++; }
          if (i == lastPicked) newLast = j;
          i++; j++;
        } else if (c < 0) i++;
        else j++;
      }
      if (shuffled) {
        uint32_t a = 0, b = played;                   // played ones first, then the rest of the round, shuffled
        for (uint32_t k = 0; k < fresh.count; k++) newOrder[getBit(now, k) ? a++ : b++] = k;
        for (uint32_t k = fresh.count - 1; k > played; k--) {
          const uint32_t r = played + hw_random(k - played + 1);
          const uint32_t t = newOrder[k]; newOrder[k] = newOrder[r]; newOrder[r] = t;
        }
        newPos = played;
      } else {
        for (uint32_t k = 0; k < fresh.count; k++) newOrder[k] = k;
        newPos = lastPicked < lib.count ? upperBound(fresh, lib.at(lastPicked)) : 0;
      }
      haveOrder = true;
    }
    freeArray(was, wasCap);
    freeArray(now, nowCap);
  }
  lib.clear();
  lib   = fresh;
  fresh = List();
  freeArray(order, orderCap);
  if (haveOrder) { order = newOrder; orderCap = newCap; orderPos = newPos; orderValid = true; orderShuffle = shuffled; }
  else           { freeArray(newOrder, newCap); orderPos = 0; orderValid = false; }
  lastPicked = newLast;
  resetBad();                                         // files may have been replaced: give them a new chance
  failStreak = 0;
  listGen++;
}

// ------------------------------------------------------------------------------------------------ saved list
// /.sdgif/index-a.txt and index-b.txt, used in turn. Each is plain text:
//   SDGIF-INDEX 1 gen=........ count=........ crc=........
//   folder=/gifs
//   subfolders=1
//   full=0
//   /gifs/a.gif
//   ...
// The first line has a fixed length, so it can be rewritten in place without the file growing.
// gen: higher = newer. crc: CRC-32 of everything after the first line.
// A save first writes "SDGIF-PENDING ..." as the first line and replaces it once the paths are complete.
constexpr char   HDR_MAGIC[]   = "SDGIF-INDEX 1";
constexpr char   HDR_PENDING[] = "SDGIF-PENDING";
static_assert(sizeof(HDR_MAGIC) == sizeof(HDR_PENDING), "same length");
constexpr size_t HDR_LEN = (sizeof(HDR_MAGIC) - 1) + 5 + 8 + 7 + 8 + 5 + 8 + 1;   // 55

struct SlotHdr {
  bool     valid = false;
  uint32_t gen = 0, count = 0, crc = 0;
  bool same(const SlotHdr &o) const { return valid == o.valid && gen == o.gen && count == o.count && crc == o.crc; }
};

SlotHdr  hdr[2];                    // first lines of both files, read when the card was mounted
uint8_t  curSlot         = NO_SLOT; // file that holds the list for the current settings
bool     savedMatchesLib = false;   // its paths are exactly lib
bool     fromCard        = false;   // lib was read from the card at start
bool     libVerified     = false;   // a scan confirmed lib since the card was mounted
bool     listChanged     = false;   // ...and found it different from what was there
bool     bgTried         = false;
uint32_t lastBgTry       = 0;
bool     saveFailed      = false;   // don't try again until the card is mounted again
char     saveErr[40]     = "";
uint16_t listSaves       = 0;       // completed saves since boot (Info page)
uint32_t writeOps        = 0;       // files opened for writing since boot: every write goes through saveStep()

void slotPath(uint8_t s, char *out, size_t n) {
  snprintf(out, n, "%s%s/index-%c.txt", SD_MOUNT, LIST_DIR, 'a' + s);
}

char *putStr(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
char *putHex(char *p, uint64_t v, int digits) {
  for (int i = digits - 1; i >= 0; i--) { p[i] = "0123456789abcdef"[v & 15]; v >>= 4; }
  return p + digits;
}
// exactly HDR_LEN bytes, no terminator
void buildHeader(char *h, bool pending, uint32_t gen, uint32_t count, uint32_t crc) {
  char *p = putStr(h, pending ? HDR_PENDING : HDR_MAGIC);
  p = putStr(p, " gen=");   p = putHex(p, gen, 8);
  p = putStr(p, " count="); p = putHex(p, count, 8);
  p = putStr(p, " crc=");   p = putHex(p, crc, 8);
  *p = '\n';
}

bool getStr(const char *&p, const char *s) {
  for (; *s; s++, p++) if (*p != *s) return false;
  return true;
}
bool getHex(const char *&p, int digits, uint64_t &v) {
  v = 0;
  for (int i = 0; i < digits; i++, p++) {
    const char c = *p;
    int d;
    if (c >= '0' && c <= '9')      d = c - '0';
    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
    else return false;
    v = (v << 4) | uint64_t(d);
  }
  return true;
}
// h: HDR_LEN bytes plus a terminator
bool parseHeader(const char *h, SlotHdr &o) {
  uint64_t gen = 0, count = 0, crc = 0;
  const char *p = h;
  const bool ok = getStr(p, HDR_MAGIC) && getStr(p, " gen=") && getHex(p, 8, gen) && getStr(p, " count=") && getHex(p, 8, count)
               && getStr(p, " crc=") && getHex(p, 8, crc) && *p == '\n';
  o = SlotHdr();
  if (!ok || count > MAX_GIFS) return false;
  o.valid = true;
  o.gen   = uint32_t(gen);
  o.count = uint32_t(count);
  o.crc   = uint32_t(crc);
  return true;
}

void readSlotHeaders() {
  for (uint8_t s = 0; s < 2; s++) {
    hdr[s] = SlotHdr();
    char path[MAX_PATH_LEN];
    slotPath(s, path, sizeof(path));
    const int fd = open(path, O_RDONLY);
    if (fd < 0) continue;
    char h[HDR_LEN + 1];
    const ssize_t n = read(fd, h, HDR_LEN);
    close(fd);
    if (n != ssize_t(HDR_LEN)) continue;
    h[HDR_LEN] = '\0';
    parseHeader(h, hdr[s]);
  }
}

// ------------------------------------------------------------------------------------------------ card
void releasePins() {
  if (pinsHeld) PinManager::deallocateMultiplePins(heldPins, 4, PinOwner::UM_SdCard);
  pinsHeld = false;
}

bool reservePins() {
  if (pinsHeld) return true;
  const int8_t pins[4] = { cfg.pinClk, cfg.pinCmd, cfg.pinD0, cfg.pinD3 };
  if (pins[0] < 0 || pins[1] < 0 || pins[2] < 0) {
    state = St::BadPins;
    strlcpy(detail, "SET CLK, CMD AND D0", sizeof(detail));
    return false;
  }
  for (int i = 0; i < 4; i++) {
    if (pins[i] < 0) continue;
    for (int j = 0; j < i; j++) if (pins[j] == pins[i]) {
      state = St::BadPins;
      snprintf(detail, sizeof(detail), "GPIO %d SET TWICE", pins[i]);
      return false;
    }
    if (!PinManager::isPinOk(pins[i], true)) {
      state = St::BadPins;
      snprintf(detail, sizeof(detail), "GPIO %d NOT USABLE", pins[i]);
      return false;
    }
    if (PinManager::isPinAllocated(pins[i])) {
      state = St::PinConflict;
      snprintf(detail, sizeof(detail), "GPIO %d USED BY %s", pins[i], PinManager::getPinOwnerName(pins[i]));
      return false;
    }
  }
  for (int i = 0; i < 4; i++) heldPins[i] = { pins[i], true };
  if (!PinManager::allocateMultiplePins(heldPins, 4, PinOwner::UM_SdCard)) {
    state = St::PinConflict;
    strlcpy(detail, "SD PINS ALREADY IN USE", sizeof(detail));
    return false;
  }
  pinsHeld = true;
  if (cfg.pinD3 >= 0) pinMode(cfg.pinD3, INPUT_PULLUP);   // DAT3 high at power-up selects SD (not SPI) mode
  return true;
}

bool mountCard() {
  if (mounted) return true;
  if (!reservePins()) return false;
  if (!SD_MMC.setPins(cfg.pinClk, cfg.pinCmd, cfg.pinD0)) {
    state = St::BadPins;
    strlcpy(detail, "PINS NOT SUPPORTED BY SD HOST", sizeof(detail));
    return false;
  }
  // 1-bit mode, 20 MHz (plenty for GIFs, tolerant of the board's wiring), 4 open files, never format
  if (!SD_MMC.begin(SD_MOUNT, true, false, SDMMC_FREQ_DEFAULT, 4)) {
    state = St::NoCard;
    return false;
  }
  mounted    = true;
  cardBytes  = SD_MMC.cardSize();
  saveFailed = false;
  saveErr[0] = '\0';
  DEBUG_PRINTF_P(PSTR("SD GIF: card mounted, %u MB\n"), (unsigned)(cardBytes >> 20));
  return true;
}

void unmountCard() {
  if (mounted) SD_MMC.end();
  mounted   = false;
  cardBytes = 0;
}

bool cardRootOk() {
  char rootPath[SD_MOUNT_LEN + 2];
  snprintf(rootPath, sizeof(rootPath), "%s/", SD_MOUNT);
  DIR *r = opendir(rootPath);
  if (r) closedir(r);
  return r != nullptr;
}

// defined further down
void dropQueued();
void dropLibrary();
void cardGone();
bool recheckCard();

// ------------------------------------------------------------------------------------------------ folder scan
// Builds `fresh`. In the foreground (nothing to play yet) or in the background (lib keeps playing).
struct Scan {
  bool     bg    = false;
  uint8_t  depth = 0;                 // number of open directories
  DIR     *dir[MAX_DIR_DEPTH];
  uint16_t len[MAX_DIR_DEPTH];        // length of `path` for each open directory
  char     path[MAX_PATH_LEN];        // full VFS path, starting with SD_MOUNT
} scan;

inline bool scanning(bool bg) { return scan.depth && scan.bg == bg; }

void closeScan() {
  while (scan.depth) closedir(scan.dir[--scan.depth]);
}

void startScan(bool background) {
  closeScan();
  fresh.clear();
  scan.bg = background;
  if (!background) {
    failStreak  = 0;
    openFails   = 0;
    lastSkip[0] = '\0';
  }

  const bool root = (strcmp(cfg.folder, "/") == 0);
  if (root) snprintf(scan.path, sizeof(scan.path), "%s/", SD_MOUNT);   // opendir("/sdcard/") lists the card root
  else      snprintf(scan.path, sizeof(scan.path), "%s%s", SD_MOUNT, cfg.folder);
  DIR *d = opendir(scan.path);
  if (!d) {
    if (cardRootOk()) { dropLibrary(); state = St::NoFolder; lastStartTry = millis(); }   // card fine, folder not there
    else cardGone();
    return;
  }
  scan.dir[0] = d;
  scan.len[0] = root ? SD_MOUNT_LEN : strlen(scan.path);
  scan.depth  = 1;
  if (!background) state = St::Scanning;
}

// a read error while scanning: don't use (or save) a list that may be incomplete
void scanFailed() {
  closeScan();
  fresh.clear();
  DEBUG_PRINTF_P(PSTR("SD GIF: read error while scanning\n"));
  if (++ioErrors >= MAX_IO_ERRORS) {
    dropLibrary();
    unmountCard();
    state = St::CardError;
    lastStartTry = millis();
    return;
  }
  if (recheckCard() && state != St::Ready) state = St::Starting;   // background: lib keeps playing, retried later
}

void finishScan() {
  closeScan();
  sortList(fresh);
  ioErrors = 0;
  listChanged = !sameList(lib, fresh);
  if (!listChanged) fresh.clear();                    // nothing changed: the list and the round stay as they are
  else { installFresh(scan.bg); savedMatchesLib = false; }
  libVerified = true;
  state = lib.count ? St::Ready : St::NoGifs;
  if (state == St::NoGifs) { dropQueued(); lastStartTry = millis(); }
  DEBUG_PRINTF_P(PSTR("SD GIF: %u GIFs in %s%s\n"), (unsigned)lib.count, cfg.folder, lib.full ? " (list full)" : "");
}

void scanStep(uint32_t budgetMs) {
  if (!scan.depth) return;
  const uint32_t t0 = millis();
  for (uint32_t k = 0; scan.depth && k < SCAN_PER_STEP && millis() - t0 < budgetMs; k++) {
    DIR *d = scan.dir[scan.depth - 1];
    errno = 0;
    struct dirent *e = readdir(d);
    if (!e) {
      if (errno) { scanFailed(); return; }            // a read error, not the end of the folder
      closedir(d);
      scan.depth--;
      continue;
    }

    const char *n = e->d_name;
    if (n[0] == '.') continue;                        // ".", "..", hidden files, macOS "._name.gif", our /.sdgif
    const uint16_t base = scan.len[scan.depth - 1];
    const size_t   nl   = strlen(n);
    if (base + 1 + nl >= MAX_PATH_LEN) continue;      // path too long
    scan.path[base] = '/';
    memcpy(scan.path + base + 1, n, nl + 1);

    bool isDir = (e->d_type == DT_DIR);
    if (e->d_type == DT_UNKNOWN) {
      struct stat st;
      isDir = (stat(scan.path, &st) == 0) && S_ISDIR(st.st_mode);
    }
    if (isDir) {
      if (cfg.subfolders && scan.depth < MAX_DIR_DEPTH && strcasecmp(n, "System Volume Information") != 0) {
        errno = 0;
        DIR *sub = opendir(scan.path);
        if (sub) {
          scan.dir[scan.depth] = sub;
          scan.len[scan.depth] = base + 1 + nl;
          scan.depth++;
        } else if (errno != ENOENT) { scanFailed(); return; }
      }
    } else if (nl > 4 && strcasecmp(n + nl - 4, ".gif") == 0) {
      if (!fresh.add(scan.path + SD_MOUNT_LEN)) {      // list full (or out of PSRAM): play what we have
        fresh.full = true;
        closeScan();
      }
    }
  }
  if (!scan.depth) finishScan();
}

// ------------------------------------------------------------------------------------------------ reading the saved list
struct Reader {
  int      fd    = -1;
  uint8_t  slot  = NO_SLOT;
  uint8_t  tried = 0;                 // bit per file already tried since the card was mounted
  uint8_t *buf   = nullptr;
  bool     bufDma = false;
  char     line[MAX_PATH_LEN];
  uint16_t len   = 0;
  bool     tooLong = false;
  uint32_t lines = 0, crc = 0;
} rd;

void readerClose() {
  if (rd.fd >= 0) close(rd.fd);
  rd.fd = -1;
  freeIoBuf(rd.buf, rd.bufDma);
}

// the newest file not tried yet; false: none left
bool readerOpenNext() {
  readerClose();
  fresh.clear();
  int best = -1;
  for (int s = 0; s < 2; s++)
    if (hdr[s].valid && !(rd.tried & (1 << s)) && (best < 0 || hdr[s].gen > hdr[best].gen)) best = s;
  if (best < 0) return false;
  rd.tried |= uint8_t(1 << best);
  char path[MAX_PATH_LEN];
  slotPath(uint8_t(best), path, sizeof(path));
  rd.fd = open(path, O_RDONLY);
  if (rd.fd < 0 || lseek(rd.fd, off_t(HDR_LEN), SEEK_SET) != off_t(HDR_LEN)) return readerOpenNext();
  rd.buf = allocIoBuf(READ_CHUNK, rd.bufDma);
  if (!rd.buf) { readerClose(); return false; }
  rd.slot    = uint8_t(best);
  rd.len     = 0;
  rd.tooLong = false;
  rd.lines   = 0;
  rd.crc     = 0;
  return true;
}

// one line of the file; false: not a list for the current settings (or damaged)
bool takeLine(const char *s) {
  char want[80];
  switch (rd.lines++) {
    case 0: snprintf(want, sizeof(want), "folder=%s", cfg.folder); return strcmp(s, want) == 0;
    case 1: return strcmp(s, cfg.subfolders ? "subfolders=1" : "subfolders=0") == 0;
    case 2: fresh.full = (strcmp(s, "full=1") == 0); return fresh.full || strcmp(s, "full=0") == 0;
    default: break;
  }
  const size_t fl = (strcmp(cfg.folder, "/") == 0) ? 0 : strlen(cfg.folder);
  const size_t n  = strlen(s);
  if (n < fl + 6 || strncmp(s, cfg.folder, fl) != 0 || s[fl] != '/' || strcasecmp(s + n - 4, ".gif") != 0) return false;
  if (fresh.count && pathCmp(fresh.at(fresh.count - 1), s) >= 0) return false;   // sorted, no duplicates
  return fresh.add(s);
}

void listLoaded(uint8_t s) {
  installFresh(false);                                // lib was empty
  curSlot         = s;
  savedMatchesLib = true;
  fromCard        = true;
  libVerified     = false;                            // checked against the folder in the background
  ioErrors        = 0;
  DEBUG_PRINTF_P(PSTR("SD GIF: %u GIFs from the saved list\n"), (unsigned)lib.count);
  if (lib.count) state = St::Ready;                   // play now
  else startScan(false);                              // an empty folder is quick to look at again
}

void readerDone(bool eof) {
  const uint8_t s  = rd.slot;
  const bool    ok = eof && rd.len == 0 && rd.lines >= 3 && fresh.count == hdr[s].count && rd.crc == hdr[s].crc;
  readerClose();
  if (ok) { listLoaded(s); return; }
  DEBUG_PRINTF_P(PSTR("SD GIF: saved list %c not usable\n"), 'a' + s);
  fresh.clear();
  if (!readerOpenNext()) startScan(false);
}

void readerStep(uint32_t budgetMs) {
  const uint32_t t0 = millis();
  for (uint8_t k = 0; k < LOAD_PER_STEP && millis() - t0 < budgetMs; k++) {
    const ssize_t n = read(rd.fd, rd.buf, READ_CHUNK);
    if (n <= 0) { readerDone(n == 0); return; }
    rd.crc = crc32Update(rd.crc, rd.buf, size_t(n));
    for (ssize_t i = 0; i < n; i++) {
      const char c = char(rd.buf[i]);
      if (c != '\n') {
        if (rd.len < MAX_PATH_LEN - 1) rd.line[rd.len++] = c;
        else rd.tooLong = true;
        continue;
      }
      rd.line[rd.len] = '\0';
      if (rd.tooLong || !takeLine(rd.line)) { readerDone(false); return; }
      rd.len = 0;
    }
  }
}

// ------------------------------------------------------------------------------------------------ saving the list
// The only code that writes to the card. A save goes to the other file, so the current one stays intact
// until the new one is complete; its first line is written last, in place.
struct Saver {
  bool     busy   = false;
  bool     opened = false;            // the file was opened for writing: if the save stops, don't trust it
  uint8_t  slot   = NO_SLOT;
  int      fd     = -1;
  uint32_t gen = 0, next = 0, crc = 0;
  uint8_t *buf    = nullptr;
  bool     bufDma = false;
  size_t   fill   = 0;
} sv;

void saveEnd(bool ok) {
  if (sv.fd >= 0) close(sv.fd);
  sv.fd = -1;
  freeIoBuf(sv.buf, sv.bufDma);
  if (!ok && sv.opened) {
    hdr[sv.slot].valid = false;
    if (curSlot == sv.slot) { curSlot = NO_SLOT; savedMatchesLib = false; }
  }
  sv.busy = false;
}

void saveFail(int err) {
  strlcpy(saveErr, strerror(err ? err : EIO), sizeof(saveErr));
  saveFailed = true;
  DEBUG_PRINTF_P(PSTR("SD GIF: couldn't save the list: %s\n"), saveErr);
  saveEnd(false);
}

void saveAbort() { if (sv.busy) saveEnd(false); }

bool saveFlush() {
  size_t off = 0;
  while (off < sv.fill) {
    const ssize_t w = write(sv.fd, sv.buf + off, sv.fill - off);
    if (w <= 0) { saveFail(w < 0 ? errno : ENOSPC); return false; }
    off += size_t(w);
  }
  sv.fill = 0;
  return true;
}

bool saveAppend(const char *s, size_t n) {
  sv.crc = crc32Update(sv.crc, reinterpret_cast<const uint8_t *>(s), n);
  while (n) {
    if (sv.fill == WRITE_CHUNK && !saveFlush()) return false;
    const size_t k = min(WRITE_CHUNK - sv.fill, n);
    memcpy(sv.buf + sv.fill, s, k);
    sv.fill += k;
    s += k;
    n -= k;
  }
  return true;
}

void startSave() {
  sv = Saver();
  sv.busy = true;
  sv.gen  = max(hdr[0].valid ? hdr[0].gen : 0u, hdr[1].valid ? hdr[1].gen : 0u) + 1;
  if (curSlot != NO_SLOT) sv.slot = 1 - curSlot;      // keep the current file until the new one is complete
  else if (!hdr[0].valid) sv.slot = 0;
  else if (!hdr[1].valid) sv.slot = 1;
  else sv.slot = (hdr[0].gen <= hdr[1].gen) ? 0 : 1;  // both hold other folders' lists: replace the older
}

void saveStep(uint32_t budgetMs) {
  const uint32_t t0 = millis();
  char path[MAX_PATH_LEN];
  slotPath(sv.slot, path, sizeof(path));

  if (!sv.opened) {                                   // start the file: a placeholder first line, then the settings
    sv.buf = allocIoBuf(WRITE_CHUNK, sv.bufDma);
    if (!sv.buf) { saveFail(ENOMEM); return; }
    char dir[SD_MOUNT_LEN + sizeof(LIST_DIR)];
    snprintf(dir, sizeof(dir), "%s%s", SD_MOUNT, LIST_DIR);
    writeOps++;
    mkdir(dir, 0777);                                 // already there: nothing is written
    sv.fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (sv.fd < 0) { saveFail(errno); return; }
    sv.opened = true;
    buildHeader(reinterpret_cast<char *>(sv.buf), true, 0, 0, 0);
    sv.fill = HDR_LEN;                                // not part of the CRC
    char head[96];
    const int n = snprintf(head, sizeof(head), "folder=%s\nsubfolders=%c\nfull=%c\n",
                           cfg.folder, cfg.subfolders ? '1' : '0', lib.full ? '1' : '0');
    if (!saveAppend(head, size_t(n))) return;
  }

  if (sv.fd >= 0) {                                   // the paths, a slice at a time
    for (uint32_t k = 0; k < SAVE_PER_STEP && sv.next < lib.count && millis() - t0 < budgetMs; k++) {
      const char *p = lib.at(sv.next++);
      if (!saveAppend(p, strlen(p)) || !saveAppend("\n", 1)) return;
    }
    if (sv.next < lib.count) return;
    if (!saveFlush()) return;
    const int fd = sv.fd;
    sv.fd = -1;
    if (close(fd) != 0) { saveFail(errno); return; }
    freeIoBuf(sv.buf, sv.bufDma);
    return;                                           // the first line next time
  }

  // the real first line, in place of the placeholder (same length): from now on the file counts
  char h[HDR_LEN];
  buildHeader(h, false, sv.gen, sv.next, sv.crc);
  writeOps++;
  const int fd = open(path, O_RDWR);
  if (fd < 0) { saveFail(errno); return; }
  const bool wrote = write(fd, h, HDR_LEN) == ssize_t(HDR_LEN);
  const int  werr  = errno;
  if (close(fd) != 0 || !wrote) { saveFail(wrote ? errno : werr); return; }
  SlotHdr &d = hdr[sv.slot];
  d.valid = true;
  d.gen   = sv.gen;
  d.count = sv.next;
  d.crc   = sv.crc;
  curSlot         = sv.slot;
  savedMatchesLib = true;
  listSaves++;
  DEBUG_PRINTF_P(PSTR("SD GIF: list saved (%u GIFs, index-%c)\n"), (unsigned)sv.next, 'a' + sv.slot);
  saveEnd(true);
}

// ------------------------------------------------------------------------------------------------ library
void abortJobs() {
  closeScan();
  fresh.clear();
  readerClose();
  saveAbort();
}

// forget the list (and what was queued from it)
void dropLibrary() {
  abortJobs();
  dropQueued();
  freeLibrary();
  savedMatchesLib = false;
  fromCard        = false;
  libVerified     = false;
  listChanged     = false;
}

void cardGone() {
  dropLibrary();
  unmountCard();
  state = St::NoCard;
  lastStartTry = millis();
}

// remount and see whether the card is still there (after I/O errors, or on request). The list keeps
// playing, and the folder is checked again in the background: it may even be another card now.
bool recheckCard() {
  abortJobs();
  dropQueued();
  unmountCard();
  if (!mountCard()) { cardGone(); return false; }
  const SlotHdr had = curSlot != NO_SLOT ? hdr[curSlot] : SlotHdr();
  readSlotHeaders();
  if (curSlot != NO_SLOT && !hdr[curSlot].same(had)) { curSlot = NO_SLOT; savedMatchesLib = false; }
  if (!lib.count) { state = St::Starting; return true; }   // nothing to keep: start over
  libVerified = false;
  bgTried     = false;
  return true;
}

// the card is mounted: use the saved list if there is one for these settings, else scan
void beginLibrary() {
  dropLibrary();
  curSlot = NO_SLOT;
  bgTried = false;
  readSlotHeaders();
  rd.tried = 0;
  const bool force = forceScan;
  forceScan = false;
  if (!force && readerOpenNext()) { state = St::Loading; return; }
  startScan(false);
}

// a list read from the card is checked against the folder once per mount (retried after read errors)
bool wantBgScan(uint32_t now) {
  return state == St::Ready && !libVerified && (!bgTried || now - lastBgTry >= RETRY_MS);
}

bool wantSave() {
  return cfg.saveList && !saveFailed && libVerified && (state == St::Ready || state == St::NoGifs) &&
         (!savedMatchesLib || curSlot == NO_SLOT);
}

inline bool jobBusy() { return scanning(true) || sv.busy; }

// background work while a list plays: check the folder, save a new list
void jobStep(uint32_t now) {
  if (scanning(true))  { scanStep(SLICE_MS); return; }
  if (sv.busy)         { saveStep(SLICE_MS); return; }
  if (wantBgScan(now)) { bgTried = true; lastBgTry = now; startScan(true); return; }
  if (wantSave())      { startSave(); saveStep(SLICE_MS); }
}

// ------------------------------------------------------------------------------------------------ GIF buffers
struct Gif {
  uint8_t *data = nullptr;
  uint32_t size = 0;
  uint32_t idx  = UINT32_MAX;          // position in the file list...
  uint16_t gen  = 0;                   // ...of this list generation
  uint16_t w = 0, h = 0;
  char     name[48] = "";
};

void freeGif(Gif &g) {
  if (g.data) p_free(g.data);
  g = Gif();
}

// a file failed: remember why. Broken files are left out until the list changes; Why::None (out of
// memory) only counts as a failure, the file gets another chance later.
void noteSkip(const Gif &g, Why w, const char *reason) {
  snprintf(lastSkip, sizeof(lastSkip), "%s: %s", g.name, reason);
  failStreak++;
  if (g.gen == listGen) markBad(g.idx, w);
  DEBUG_PRINTF_P(PSTR("SD GIF: skipped %s\n"), lastSkip);
}

// "GIF87a"/"GIF89a" and the logical screen size
bool readHeader(const uint8_t *b, uint32_t len, uint16_t &w, uint16_t &h) {
  if (len < 10 || (memcmp(b, "GIF87a", 6) != 0 && memcmp(b, "GIF89a", 6) != 0)) return false;
  w = b[6] | (b[7] << 8);
  h = b[8] | (b[9] << 8);
  return true;
}

// open() failed: is the file really not there (list out of date), or is the card in trouble?
bool fileMissing(const char *rel) {
  char full[SD_MOUNT_LEN + MAX_PATH_LEN];
  snprintf(full, sizeof(full), "%s%s", SD_MOUNT, rel);
  struct stat st;
  errno = 0;
  return stat(full, &st) != 0 && errno == ENOENT;
}

// ------------------------------------------------------------------------------------------------ loader
// Reads the next GIF into PSRAM a slice at a time, so WLED keeps rendering and serving the UI.
struct Loader {
  bool     busy = false;
  File     f;
  Gif      g;
  uint32_t got = 0;
  uint8_t *dma = nullptr;            // internal RAM bounce buffer: the SD host can't DMA into PSRAM
} ld;

Gif  nextGif;
bool nextReady = false;

void loaderAbort() {
  if (ld.f) ld.f.close();
  freeGif(ld.g);
  if (ld.dma) heap_caps_free(ld.dma);
  ld.dma  = nullptr;
  ld.got  = 0;
  ld.busy = false;
}

void dropQueued() {
  loaderAbort();
  freeGif(nextGif);
  nextReady = false;
}

void loaderFail(Why w, const char *reason) {
  noteSkip(ld.g, w, reason);
  loaderAbort();
}

bool loaderBegin() {
  const uint32_t idx = pickNext();
  if (idx == UINT32_MAX) return false;
  const char *rel = lib.at(idx);
  ld.g = Gif();
  ld.g.idx = idx;
  ld.g.gen = listGen;
  baseName(rel, ld.g.name, sizeof(ld.g.name));

  ld.f = SD_MMC.open(rel, FILE_READ);
  if (!ld.f || ld.f.isDirectory()) {
    if (ld.f) ld.f.close();
    if (fileMissing(rel)) {                           // deleted or renamed on a PC: the background check fixes the list
      openFails = 0;
      noteSkip(ld.g, Why::Missing, "not on the card");
      return false;
    }
    noteSkip(ld.g, Why::CantOpen, "can't open");
    if (++openFails >= 3) {                           // several in a row: is the card still there?
      openFails = 0;
      recheckCard();
    }
    return false;
  }
  openFails = 0;

  const uint32_t size = ld.f.size();
  if (size < 32) { ld.f.close(); noteSkip(ld.g, Why::NotGif, "not a GIF"); return false; }
  if (size > uint32_t(cfg.maxKB) * 1024u) {
    char why[40];
    snprintf(why, sizeof(why), "too big (%u KB)", (unsigned)(size >> 10));
    ld.f.close();
    noteSkip(ld.g, Why::TooBig, why);
    return false;
  }
  ld.g.data = static_cast<uint8_t *>(p_malloc(size));
  if (!ld.g.data) { ld.f.close(); noteSkip(ld.g, Why::None, "not enough PSRAM"); return false; }
  ld.g.size = size;
  ld.got    = 0;
  ld.dma    = static_cast<uint8_t *>(heap_caps_malloc(READ_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  ld.busy   = true;
  return true;
}

void loaderStep(uint32_t budgetMs) {
  const uint32_t t0 = millis();
  if (!ld.busy) {
    // try a few files per call, so a run of bad files doesn't stall the queue
    for (int tries = 0; tries < 4 && !ld.busy; tries++) {
      if (state != St::Ready || nonePlayable()) return;
      if (!loaderBegin() && millis() - t0 >= budgetMs) return;
    }
    if (!ld.busy) return;
  }

  while (ld.got < ld.g.size && millis() - t0 < budgetMs) {
    const size_t want = min(READ_CHUNK, size_t(ld.g.size - ld.got));
    size_t n;
    if (ld.dma) {
      n = ld.f.read(ld.dma, want);
      if (n) memcpy(ld.g.data + ld.got, ld.dma, n);
    } else {
      n = ld.f.read(ld.g.data + ld.got, want);
    }
    if (n == 0) {
      loaderFail(Why::ReadError, "read error");
      recheckCard();
      return;
    }
    const bool hadHeader = ld.got >= 10;
    ld.got += n;
    if (!hadHeader && ld.got >= 10) {                 // reject non-GIFs and huge canvases early
      uint16_t w, h;
      if (!readHeader(ld.g.data, ld.got, w, h)) { loaderFail(Why::NotGif, "not a GIF"); return; }
      if (!w || !h || w > MAX_CANVAS || h > MAX_CANVAS) {
        char why[40];
        snprintf(why, sizeof(why), "canvas %ux%u (max %u)", unsigned(w), unsigned(h), unsigned(MAX_CANVAS));
        loaderFail(Why::Canvas, why);
        return;
      }
      ld.g.w = w;
      ld.g.h = h;
    }
  }

  if (ld.got >= ld.g.size) {
    ld.f.close();
    if (ld.dma) heap_caps_free(ld.dma);
    ld.dma = nullptr;
    nextGif = ld.g;                                      // hand the buffer over
    ld.g = Gif();
    ld.busy   = false;
    nextReady = true;
  }
}

// ------------------------------------------------------------------------------------------------ player
AnimatedGIF *gif = nullptr;
Gif          curGif;
uint32_t    *canvas = nullptr;  uint32_t canvasCap = 0;
uint32_t    *backup = nullptr;  uint32_t backupCap = 0;   // for disposal method 3 (restore previous)
uint16_t     cw = 0, ch = 0;
uint32_t     shownAt = 0, nextAt = 0, waitSince = 0;
uint16_t     loops = 0, framesInLoop = 0;
bool         isStatic = false, broken = false, noMemory = false;
// GIF frame disposal
bool         frameStart = false;
uint8_t      prevDisposal = 0;
int16_t      prevX = 0, prevY = 0, prevW = 0, prevH = 0;
// effect ownership
uint8_t      ownerSeg = NO_OWNER;
uint32_t     ownerSeen = 0, lastUse = 0;

void releasePlayer() {
  if (gif) { gif->~AnimatedGIF(); d_free(gif); gif = nullptr; }
  freeArray(canvas, canvasCap);
  freeArray(backup, backupCap);
  freeGif(curGif);
  freeGif(nextGif);
  nextReady = false;
  loaderAbort();
  ownerSeg   = NO_OWNER;
  noMemory   = false;
  failStreak = 0;                                     // give every file a new chance next time
  waitSince  = 0;
}

inline uint32_t rgb(const uint8_t *pal, uint8_t i) {
  const uint8_t *e = pal + i * 3;
  return RGBW32(e[0], e[1], e[2], 0);
}

void canvasRect(int x, int y, int w, int h, int &x0, int &y0, int &x1, int &y1) {
  x0 = max(0, x);  y0 = max(0, y);
  x1 = min(int(cw), x + w);  y1 = min(int(ch), y + h);
}

// the decoder calls this once per line; the first line of a frame handles the previous frame's disposal
void gifDraw(GIFDRAW *d) {
  if (!canvas) return;
  if (frameStart) {
    frameStart = false;
    int x0, y0, x1, y1;
    if (prevDisposal == 2) {                          // restore to background: transparent
      canvasRect(prevX, prevY, prevW, prevH, x0, y0, x1, y1);
      for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) canvas[y * cw + x] = CANVAS_EMPTY;
    } else if (prevDisposal == 3 && backup) {         // restore what was there before
      canvasRect(prevX, prevY, prevW, prevH, x0, y0, x1, y1);
      if (x1 > x0) for (int y = y0; y < y1; y++) memcpy(canvas + y * cw + x0, backup + y * cw + x0, (x1 - x0) * sizeof(uint32_t));
    }
    prevDisposal = d->ucDisposalMethod;
    prevX = d->iX;  prevY = d->iY;  prevW = d->iWidth;  prevH = d->iHeight;
    if (prevDisposal == 3) {
      if (growArray(backup, backupCap, uint32_t(cw) * ch, uint32_t(cw) * ch)) {
        canvasRect(prevX, prevY, prevW, prevH, x0, y0, x1, y1);
        if (x1 > x0) for (int y = y0; y < y1; y++) memcpy(backup + y * cw + x0, canvas + y * cw + x0, (x1 - x0) * sizeof(uint32_t));
      } else prevDisposal = 0;
    }
  }

  const int y = d->iY + d->y;
  if (y < 0 || y >= ch) return;
  const int x0 = d->iX;
  if (x0 >= cw) return;
  const int w = min(d->iWidth, int(cw) - x0);
  const uint8_t *s   = d->pPixels;
  const uint8_t *pal = d->pPalette24;                 // begin(GIF_PALETTE_RGB888): 3 bytes per entry
  uint32_t *row = canvas + y * cw + x0;
  if (d->ucHasTransparency) {
    const uint8_t t = d->ucTransparent;
    for (int i = 0; i < w; i++) if (s[i] != t) row[i] = rgb(pal, s[i]);
  } else {
    for (int i = 0; i < w; i++) row[i] = rgb(pal, s[i]);
  }
}

bool ensureDecoder() {
  if (gif) return true;
  void *mem = d_malloc(sizeof(AnimatedGIF));         // ~24 KB: internal RAM if there is room, else PSRAM
  if (!mem) return false;
  gif = new (mem) AnimatedGIF();
  return true;
}

// open a loaded GIF in the decoder and reset the canvas
bool startGif(Gif &g, const char *&why) {
  why = nullptr;
  if (!ensureDecoder()) { noMemory = true; why = "no memory for decoder"; return false; }
  if (!growArray(canvas, canvasCap, uint32_t(g.w) * g.h, uint32_t(g.w) * g.h)) {
    noMemory = true; why = "no memory for canvas"; return false;
  }
  gif->begin(GIF_PALETTE_RGB888);
  if (!gif->open(g.data, g.size, gifDraw)) { why = "can't decode"; return false; }
  cw = gif->getCanvasWidth();
  ch = gif->getCanvasHeight();
  if (!cw || !ch || cw > MAX_CANVAS || ch > MAX_CANVAS || uint32_t(cw) * ch > canvasCap) { why = "bad canvas size"; return false; }
  for (uint32_t i = 0, n = uint32_t(cw) * ch; i < n; i++) canvas[i] = CANVAS_EMPTY;
  prevDisposal = 0;
  loops = framesInLoop = 0;
  isStatic = broken = noMemory = false;
  shownAt = nextAt = millis();
  return true;
}

// show the preloaded GIF; if it can't be decoded, keep (restart) the current one
void switchToNext() {
  if (!nextReady) return;
  const char *why;
  if (startGif(nextGif, why)) {
    freeGif(curGif);
    curGif = nextGif;
    nextGif = Gif();
    nextReady  = false;
    failStreak = 0;
    waitSince  = 0;
    return;
  }
  noteSkip(nextGif, noMemory ? Why::None : Why::Decode, why);
  freeGif(nextGif);
  nextReady = false;
  if (curGif.data && !startGif(curGif, why)) freeGif(curGif);
}

void dropCurrent() {
  freeGif(curGif);
  cw = ch = 0;
}

void decodeFrame(uint32_t now, float delayScale) {
  frameStart = true;
  int delayMs = 0;
  int rc = gif->playFrame(false, &delayMs, nullptr);
  if (rc >= 0 && gif->getLastError() == GIF_SUCCESS) framesInLoop++;
  if (rc < 0) {
    if (!loops && !framesInLoop) {                    // not even one frame: unusable
      broken = true;
      noteSkip(curGif, Why::Decode, "decode error");
      return;
    }
    rc = 0;                                           // damaged tail: play what decodes and loop
  }
  if (rc == 0) {                                      // that was the last frame
    if (!loops && framesInLoop <= 1) isStatic = true; // a still image: no need to decode it again
    loops++;
    framesInLoop = 0;
    if (!isStatic && !gif->open(curGif.data, curGif.size, gifDraw)) broken = true;
  }
  // keep the GIF's own pace: frames are due every delay ms, effect calls only come every ~25 ms.
  // Scheduling from the due time (not from "now") stops that rounding from slowing the GIF down.
  const uint32_t d = uint32_t(delayMs * delayScale);
  nextAt = (int32_t(now - nextAt) > int32_t(d)) ? now + d : nextAt + d;   // resync after a stall
}

bool libraryAvailable() {
  return state == St::Ready || state == St::Scanning || state == St::Loading || state == St::Starting;
}

bool needNext() {
  if (nextReady) return false;
  if (ld.busy)   return true;
  if (!lib.count || nonePlayable()) return false;
  return !curGif.data || playableCount() > 1;
}

// ------------------------------------------------------------------------------------------------ drawing
inline int textWidth(const char *s) {
  const int n = strlen(s);
  return n ? n * GLYPH_ADVANCE - 1 : 0;
}

void drawText(int x, int y, const char *s, uint32_t col) {
  for (; *s; s++, x += GLYPH_ADVANCE) {
    uint8_t c = uint8_t(*s);
    if (c < 32 || c > 126) c = '?';
    const uint8_t *g = TOM_THUMB + (c - 32) * 3;
    const uint32_t bits = (uint32_t(pgm_read_byte(g)) << 16) | (uint32_t(pgm_read_byte(g + 1)) << 8) | pgm_read_byte(g + 2);
    for (int r = 0; r < TEXT_H; r++)
      for (int k = 0; k < 3; k++)
        if ((bits >> (23 - (r * 3 + k))) & 1) SEGMENT.setPixelColorXY(x + k, y + r, col);
  }
}

// one or two centered lines; text wider than the segment is left-aligned and clipped
void drawMessage(int W, int H, const char *l1, uint32_t c1, const char *l2 = nullptr, uint32_t c2 = 0) {
  const bool two = l2 && *l2;
  const int  th  = two ? 2 * TEXT_H + 2 : TEXT_H;
  int y = max(0, (H - th) / 2);
  drawText(max(0, (W - textWidth(l1)) / 2), y, l1, c1);
  if (two) drawText(max(0, (W - textWidth(l2)) / 2), y + TEXT_H + 2, l2, c2);
}

// why nothing is playing
void drawState(int W, int H, uint32_t fg, uint32_t now) {
  char buf[48];
  switch (state) {
    case St::Disabled:    drawMessage(W, H, "SD GIF PLAYER IS OFF", COL_ERROR, "ENABLE IT IN USERMODS", fg); return;
    case St::Starting:    drawMessage(W, H, "STARTING SD CARD...", fg); return;
    case St::BadPins:     drawMessage(W, H, "BAD SD PIN SETUP", COL_ERROR, detail, fg); return;
    case St::PinConflict: drawMessage(W, H, "SD PIN CONFLICT", COL_ERROR, detail, fg); return;
    case St::NoCard:      drawMessage(W, H, "NO SD CARD", COL_ERROR, "INSERT A FAT32 CARD", fg); return;
    case St::CardError:   drawMessage(W, H, "SD CARD ERROR", COL_ERROR, "CAN'T READ THE CARD", fg); return;
    case St::NoFolder:    drawMessage(W, H, "FOLDER NOT FOUND", COL_ERROR, cfg.folder, fg); return;
    case St::NoGifs:      drawMessage(W, H, "NO GIFS FOUND IN", COL_ERROR, cfg.folder, fg); return;
    case St::Loading:
      snprintf(buf, sizeof(buf), "%u GIFS", (unsigned)fresh.count);
      drawMessage(W, H, "READING GIF LIST...", fg, buf, fg);
      return;
    case St::Scanning:
      snprintf(buf, sizeof(buf), "%u GIFS FOUND", (unsigned)fresh.count);
      drawMessage(W, H, "SCANNING SD CARD...", fg, buf, fg);
      return;
    case St::Ready:
      if (noMemory)                       { drawMessage(W, H, "NOT ENOUGH MEMORY", COL_ERROR, "TRY SMALLER GIFS", fg); return; }
      if (nonePlayable())                 { drawMessage(W, H, "NO PLAYABLE GIFS", COL_ERROR, lastSkip, fg); return; }
      if (now - waitSince >= LOADING_MSG_MS) drawMessage(W, H, "LOADING GIF...", fg);
      return;
  }
}

// draw the canvas onto the segment; 0 = 1:1 centered, 1 = fit, 2 = fill (crop), 3 = stretch
void blit(int W, int H, uint8_t scaling, uint32_t bg) {
  int dw = W, dh = H;
  switch (scaling) {
    case 0:
      dw = cw; dh = ch;
      break;
    case 1:
      if (cw <= W && ch <= H) {                       // integer upscale keeps pixel art crisp
        const int s = min(W / cw, H / ch);
        dw = cw * s; dh = ch * s;
      } else if (cw * H > ch * W) { dw = W; dh = max(1, ch * W / cw); }
      else                        { dh = H; dw = max(1, cw * H / ch); }
      break;
    case 2:
      if (cw * H > ch * W) { dh = H; dw = max(1, cw * H / ch); }
      else                 { dw = W; dh = max(1, ch * W / cw); }
      break;
    default:
      break;
  }
  const int dx = (W - dw) / 2, dy = (H - dh) / 2;
  for (int y = 0; y < H; y++) {
    const int sy = y - dy;
    if (sy < 0 || sy >= dh) {
      for (int x = 0; x < W; x++) SEGMENT.setPixelColorXY(x, y, bg);
      continue;
    }
    const uint32_t *row = canvas + (sy * ch / dh) * cw;
    for (int x = 0; x < W; x++) {
      const int sx = x - dx;
      uint32_t c = bg;
      if (sx >= 0 && sx < dw) {
        c = row[sx * cw / dw];
        if (c & CANVAS_EMPTY) c = bg;
      }
      SEGMENT.setPixelColorXY(x, y, c);
    }
  }
}

void drawName(int W, int H, uint32_t fg) {
  const int y  = H - TEXT_H;
  const int bw = min(W, textWidth(curGif.name) + 2);
  for (int yy = max(0, y - 1); yy < H; yy++)
    for (int xx = 0; xx < bw; xx++) SEGMENT.setPixelColorXY(xx, yy, BLACK);
  drawText(1, y, curGif.name, fg);
}

// ------------------------------------------------------------------------------------------------ status texts
// what the Info page and the list download say
String stateText() {
  String s;
  switch (state) {
    case St::Disabled:    s = F("off"); break;
    case St::Starting:    s = F("starting"); break;
    case St::BadPins:     s = F("bad pin setup: ");  s += detail; break;
    case St::PinConflict: s = F("pin conflict: ");   s += detail; break;
    case St::NoCard:      s = F("no SD card"); break;
    case St::CardError:   s = F("card read errors, retrying"); break;
    case St::NoFolder:    s = F("folder not found: "); s += cfg.folder; break;
    case St::NoGifs:      s = F("no GIFs in ");      s += cfg.folder; break;
    case St::Loading:     s = F("reading the saved list, "); s += String(fresh.count); s += F(" GIFs so far"); break;
    case St::Scanning:    s = F("scanning, ");       s += String(fresh.count); s += F(" GIFs so far"); break;
    case St::Ready:
      s = String(lib.count); s += F(" GIFs in "); s += cfg.folder;
      if (lib.full) s += F(" (list full)");
      if (nonePlayable()) s += F(", none playable");
      break;
  }
  return s;
}

// where the list came from and what happened to it (empty: nothing to say)
String listText() {
  const __FlashStringHelper *t = nullptr;
  bool withErr = false;
  if (scanning(true))                      t = F("checking the folder for changes...");
  else if (sv.busy)                        t = F("saving the new list to the card...");
  else if (!libVerified)                   { if (fromCard) t = F("read from the card, checking it soon"); }
  else if (fromCard && !listChanged)       t = F("read from the card, folder unchanged");
  else if (!cfg.saveList)                  t = F("scanned (saving to the card is off)");
  else if (saveFailed)                     { t = F("scanned, couldn't save it: "); withErr = true; }
  else if (savedMatchesLib && curSlot != NO_SLOT) t = F("scanned, saved on the card");
  else                                     t = F("scanned");
  String s;
  if (t) s = t;
  if (withErr) s += saveErr;
  return s;
}

// ------------------------------------------------------------------------------------------------ list download
// GET /sdgif/list: the list in memory as plain text, one GIF per line with its status, after a heading
// with the same status as the Info page. It runs in the web server's task and reads the list only while it
// holds ioLock (so loop() can't change it meanwhile), a slice per call: big lists don't need a big buffer.
struct Download {
  uint8_t  phase = 0;                 // 0 start, 1 heading, 2 GIFs, 3 last line, 4 done
  uint16_t gen   = 0;                 // list generation when the download started
  uint32_t next  = 0;
  String   head;
  char     line[MAX_PATH_LEN + 48];   // status + path + reason
  size_t   len = 0, pos = 0;          // text waiting to go out (head in phase 1, else line), and how much went
};

String reportHead() {
  char t[160];
  String h = F("# WLED SD GIF Player: the GIF list as this ESP32 reads it from the card\n# status:      ");
  h += stateText();
  const String l = listText();
  if (l.c_str()[0]) { h += F("\n# list:        "); h += l; }
  snprintf(t, sizeof(t), "\n# settings:    folder %s, subfolders %s, save list %s, max %u KB per GIF\n",
           cfg.folder, cfg.subfolders ? "on" : "off", cfg.saveList ? "on" : "off", unsigned(cfg.maxKB));
  h += t;
  for (uint8_t s = 0; s < 2; s++) {
    if (hdr[s].valid) snprintf(t, sizeof(t), "%s index-%c.txt: gen %u, %u GIFs%s\n", s ? "#             " : "# saved lists:",
                               'a' + s, unsigned(hdr[s].gen), unsigned(hdr[s].count),
                               curSlot != s ? "" : savedMatchesLib ? " (in use, same as below)" : " (in use)");
    else              snprintf(t, sizeof(t), "%s index-%c.txt: none\n", s ? "#             " : "# saved lists:", 'a' + s);
    h += t;
  }
  if (mounted) snprintf(t, sizeof(t), "# card:        %.1f GB, list saved %u times since boot\n", cardBytes / 1073741824.0, unsigned(listSaves));
  else         snprintf(t, sizeof(t), "# card:        not mounted\n");
  h += t;
  snprintf(t, sizeof(t), "# skipped:     %u GIFs in this list can't be played\n", unsigned(badCount));
  h += t;
  if (lastSkip[0]) { h += F("# last skip:   "); h += lastSkip; h += '\n'; }
  h += F("#\n# status  path  [why it's skipped]\n");
  return h;
}

// one slice of the download; 0 = finished
size_t fillDownload(Download &d, uint8_t *buf, size_t maxLen) {
  if (ioLock && xSemaphoreTake(ioLock, 0) != pdTRUE) return RESPONSE_TRY_AGAIN;   // loop() is busy: asked again shortly
  size_t n = 0;
  while (n < maxLen && d.phase < 4) {
    if (d.pos < d.len) {
      const char  *src = (d.phase == 1) ? d.head.c_str() : d.line;
      const size_t k   = min(maxLen - n, d.len - d.pos);
      memcpy(buf + n, src + d.pos, k);
      d.pos += k;
      n     += k;
      continue;
    }
    d.pos = d.len = 0;
    int w = 0;
    switch (d.phase) {
      case 0:
        d.head  = reportHead();
        d.gen   = listGen;
        d.len   = strlen(d.head.c_str());
        d.phase = 1;
        break;
      case 1:
        d.phase = 2;
        break;
      case 2:
        if (d.gen != listGen) {               // rescan or another card: the rest wouldn't match the start
          w = snprintf(d.line, sizeof(d.line), "# the list changed during the download: download it again\n");
          d.phase = 3;
        } else if (d.next >= lib.count) {
          w = snprintf(d.line, sizeof(d.line), "# end of list, %u GIFs\n", unsigned(lib.count));
          d.phase = 3;
        } else {
          const uint32_t i  = d.next++;
          const char    *st = (curGif.data && curGif.gen == listGen && curGif.idx == i)      ? "playing"
                            : (nextReady && nextGif.gen == listGen && nextGif.idx == i)       ? "next"
                            : isBad(i)                                                         ? "skipped"
                                                                                               : "ok";
          if (isBad(i)) w = snprintf(d.line, sizeof(d.line), "%-8s%s  [%s]\n", st, lib.at(i), whyText(skipWhy[i]));
          else          w = snprintf(d.line, sizeof(d.line), "%-8s%s\n", st, lib.at(i));
        }
        d.len = (w > 0) ? min(size_t(w), sizeof(d.line) - 1) : 0;
        break;
      default:
        d.phase = 4;
        break;
    }
  }
  if (ioLock) xSemaphoreGive(ioLock);
  return n;
}

void handleDownload(AsyncWebServerRequest *request) {
  if (!correctPIN) {                                  // same rule as WLED's settings pages
    request->send(401, "text/plain", "Locked: enter the settings PIN first");
    return;
  }
  if (!ioLock) { request->send(503, "text/plain", "Not available"); return; }
  Download d;
  AsyncWebServerResponse *r = request->beginChunkedResponse("text/plain",
    [d](uint8_t *buf, size_t maxLen, size_t) mutable -> size_t { return fillDownload(d, buf, maxLen); });
  r->addHeader("Content-Disposition", "attachment; filename=\"sdgif-list.txt\"");
  r->addHeader("Cache-Control", "no-store");
  request->send(r);
}

// ------------------------------------------------------------------------------------------------ effect
// Controls:
//   Speed         playback speed, 128 = as authored, 0 = 1/4, 255 = ~4x
//   Loops         complete loops before switching (0 = don't wait for the end of the animation)
//   Min. seconds  minimum time on screen
//   Max. seconds  cut long GIFs after this (0 = no limit)
//   Scaling       four steps: 1:1 centered, Fit (keep aspect, integer upscale), Fill (crop), Stretch
//   Shuffle       random order, every GIF once per round; off = alphabetical
//   Show name     file name for 3 s when a GIF starts
//   Colors        Text (messages, name), Background (letterbox and transparent pixels)
static void mode_sd_gif(void) {
  const int      W  = SEG_W, H = SEG_H;
  const uint32_t fg = SEGCOLOR(0), bg = SEGCOLOR(1);
  if (!SEGMENT.is2D()) { SEGMENT.fill(bg); return; }

  const uint8_t  scaling = SEGMENT.custom3 >> 3;
  const uint8_t  sid     = strip.getCurrSegmentId();
  const uint32_t now     = millis();

  // during a transition WLED also runs the old copy of the segment: show the last frame, don't decode
  if (&SEGMENT != &strip.getSegment(sid)) {
    if (curGif.data && canvas && cw && ch) blit(W, H, scaling, bg);
    else SEGMENT.fill(bg);
    return;
  }

  // one player: the first segment that runs the effect owns it
  if (ownerSeg != NO_OWNER && ownerSeg != sid && now - ownerSeen < OWNER_TIMEOUT_MS) {
    char buf[24];
    snprintf(buf, sizeof(buf), "ON SEGMENT %u", ownerSeg);
    SEGMENT.fill(bg);
    drawMessage(W, H, "SD GIF IN USE", COL_ERROR, buf, fg);
    return;
  }
  ownerSeg      = sid;
  ownerSeen     = now;
  lastUse       = now;
  shuffleWanted = SEGMENT.check1;

  if (!libraryAvailable()) {
    if (curGif.data) dropCurrent();                   // card gone, folder empty...: say so instead
  } else if (!curGif.data && nextReady) {
    switchToNext();
  }

  if (!curGif.data) {
    reqNext = false;
    if (!waitSince) waitSince = now;
    SEGMENT.fill(bg);
    drawState(W, H, fg, now);
    return;
  }

  // switch?
  const uint32_t elapsed = now - shownAt;
  const uint32_t minMs   = SEGMENT.custom1 * 1000u;
  const uint32_t maxMs   = SEGMENT.custom2 * 1000u;
  const bool     due     = int32_t(now - nextAt) >= 0;
  const bool     skip    = reqNext;
  const bool     done    = elapsed >= minMs && (SEGMENT.intensity == 0 || loops >= SEGMENT.intensity || isStatic);
  if (skip || broken || (maxMs && elapsed >= maxMs) || (done && due)) {
    if (nextReady) {
      switchToNext();
      reqNext = false;
    } else if (skip && playableCount() <= 1) {        // nothing else to show: restart this one
      const char *why;
      if (!startGif(curGif, why)) dropCurrent();
      reqNext = false;
    }
  }
  if (!curGif.data) { SEGMENT.fill(bg); return; }

  // next frame
  if (!broken && !isStatic && int32_t(now - nextAt) >= 0) {
    const float delayScale = exp2f((128.0f - SEGMENT.speed) / 64.0f);
    decodeFrame(now, delayScale);
  }

  blit(W, H, scaling, bg);
  if (SEGMENT.check2 && now - shownAt < NAME_SHOW_MS) drawName(W, H, fg);
}
static const char _data_FX_MODE_SD_GIF[] PROGMEM =
  "SD GIF@Speed,Loops,Min. seconds,Max. seconds,Scaling,Shuffle,Show name;Text,Background;;2;"
  "sx=128,ix=1,c1=10,c2=60,c3=12,o1=1,o2=0";

// ------------------------------------------------------------------------------------------------ usermod
class WLEDSDGifUsermod : public Usermod {
  static const char _name[];
  static const char _json[];

  // unmount, forget the list, and start again with the current settings
  void restart() {
    dropLibrary();
    dropCurrent();                                    // folder or card may have changed: start from the new list
    unmountCard();
    releasePins();
    failStreak = 0;
    openFails  = 0;
    ioErrors   = 0;
    detail[0]  = '\0';
    if (cfg.enabled) state = St::Starting;
    else { state = St::Disabled; releasePlayer(); }
  }

  void tryStart() {
    lastStartTry = millis();
    if (!mountCard()) return;
    beginLibrary();
  }

  // {"SDGIF":{"rescan":true}}: look at the card again. Playing: remount, rescan in the background.
  void rescan() {
    if (state == St::Disabled) return;
    if (state == St::Ready) {
      recheckCard();                                  // card gone: NoCard; otherwise checked while playing
      return;
    }
    restart();
    forceScan = true;                                 // nothing playing: scan now, don't trust the saved list
  }

public:
  void setup() override {
    ioLock = xSemaphoreCreateMutex();
    server.on("/sdgif/list", HTTP_GET, handleDownload);
    strip.addEffect(255, &mode_sd_gif, _data_FX_MODE_SD_GIF);
    if (cfgDirty) { cfgDirty = false; cfg = cfgNew; }
    restart();
    if (state == St::Starting) tryStart();            // mount at boot so the Info page shows the card
  }

  void loop() override {
    if (ioLock) xSemaphoreTake(ioLock, portMAX_DELAY);
    work();
    if (ioLock) xSemaphoreGive(ioLock);
  }

  void work() {
    if (cfgDirty)  { cfgDirty = false; cfg = cfgNew; restart(); }
    if (reqRescan) { reqRescan = false; rescan(); }
    if (otaBusy || state == St::Disabled) return;

    const uint32_t now   = millis();
    const bool     inUse = lastUse && now - lastUse < IDLE_RELEASE_MS;
    if (!inUse && (gif || canvas || curGif.data || nextGif.data || ld.busy)) releasePlayer();

    switch (state) {
      case St::Starting:
        tryStart();
        break;
      case St::NoCard:
        if (inUse && now - lastStartTry >= RETRY_MS) tryStart();   // card inserted
        break;
      case St::NoFolder:
      case St::CardError:
        if (inUse && now - lastStartTry >= RETRY_MS) { unmountCard(); tryStart(); }   // remount: maybe another card
        break;
      case St::Loading:
        readerStep(SLICE_MS);
        break;
      case St::Scanning:
        scanStep(SLICE_MS);
        break;
      case St::NoGifs:
        if (jobBusy() || wantSave()) jobStep(now);
        else if (inUse && now - lastStartTry >= RETRY_MS) { unmountCard(); tryStart(); }
        break;
      case St::Ready:
        if (inUse && needNext()) loaderStep(SLICE_MS);  // the next GIF first, background work in between
        else jobStep(now);
        break;
      default:                                        // BadPins / PinConflict: wait for new settings
        break;
    }
  }

  // called from the web server's task: wait for loop() to finish its current step
  void onUpdateBegin(bool init) override {
    if (ioLock) xSemaphoreTake(ioLock, portMAX_DELAY);
    otaBusy = init;
    if (init) {
      abortJobs();                                    // an unfinished save leaves the previous list in place
      loaderAbort();
      if (state == St::Scanning || state == St::Loading) state = St::Starting;
    }
    if (ioLock) xSemaphoreGive(ioLock);
  }

  void addToJsonInfo(JsonObject &root) override {
    JsonObject user = root["u"];
    if (user.isNull()) user = root.createNestedObject("u");

    String s = stateText();
    JsonArray a = user.createNestedArray(F("SD GIF"));
    a.add(s);

    const String l = listText();
    if (l.c_str()[0] && (state == St::Ready || state == St::NoGifs)) {
      JsonArray li = user.createNestedArray(F("SD GIF list"));
      li.add(l);
    }
    if (mounted) {
      JsonArray c = user.createNestedArray(F("SD card"));
      c.add(roundf(cardBytes / 107374182.4f) / 10.0f);  // GB, one decimal
      c.add(F(" GB"));
      JsonArray w = user.createNestedArray(F("SD card writes"));
      if (listSaves) { w.add(String(listSaves)); w.add(F(" list saves since boot")); }
      else           w.add(F("none since boot"));
    }
    if (curGif.data) {
      JsonArray p = user.createNestedArray(F("GIF playing"));
      p.add(String(curGif.name));
    }
    if (lastSkip[0]) {
      JsonArray k = user.createNestedArray(F("GIFs skipped"));
      k.add(badCount);
      String last = F(" (last: "); last += lastSkip; last += ')';
      k.add(last);
    }
  }

  void readFromJsonState(JsonObject &root) override {
    JsonObject top = root[FPSTR(_json)];
    if (top.isNull()) return;
    if (top[F("next")]   | false) reqNext   = true;
    if (top[F("rescan")] | false) reqRescan = true;
  }

  void addToConfig(JsonObject &root) override {
    JsonObject top = root.createNestedObject(FPSTR(_name));
    top[F("enabled")]    = cfgNew.enabled;
    top[F("folder")]     = cfgNew.folder;
    top[F("subfolders")] = cfgNew.subfolders;
    top[F("saveList")]   = cfgNew.saveList;
    top[F("maxGifKB")]   = cfgNew.maxKB;
    top[F("pin_CLK")]    = cfgNew.pinClk;
    top[F("pin_CMD")]    = cfgNew.pinCmd;
    top[F("pin_D0")]     = cfgNew.pinD0;
    top[F("pin_D3")]     = cfgNew.pinD3;
  }

  bool readFromConfig(JsonObject &root) override {
    JsonObject top = root[FPSTR(_name)];
    Config c;                                         // defaults for anything missing
    String folder;
    int    clk, cmd, d0, d3, maxKB;
    bool complete = !top.isNull();
    complete &= getJsonValue(top[F("enabled")],    c.enabled,    true);
    complete &= getJsonValue(top[F("folder")],     folder,       F("/gifs"));
    complete &= getJsonValue(top[F("subfolders")], c.subfolders, true);
    complete &= getJsonValue(top[F("saveList")],   c.saveList,   true);
    complete &= getJsonValue(top[F("maxGifKB")],   maxKB,        1024);
    complete &= getJsonValue(top[F("pin_CLK")],    clk,          SDGIF_PIN_CLK);
    complete &= getJsonValue(top[F("pin_CMD")],    cmd,          SDGIF_PIN_CMD);
    complete &= getJsonValue(top[F("pin_D0")],     d0,           SDGIF_PIN_D0);
    complete &= getJsonValue(top[F("pin_D3")],     d3,           SDGIF_PIN_D3);

    strlcpy(c.folder, folder.c_str(), sizeof(c.folder));
    normalizeFolder(c.folder, sizeof(c.folder));
    c.maxKB  = constrain(maxKB, 16, 8192);
    c.pinClk = constrain(clk, -1, 127);
    c.pinCmd = constrain(cmd, -1, 127);
    c.pinD0  = constrain(d0,  -1, 127);
    c.pinD3  = constrain(d3,  -1, 127);

    if (ioLock) xSemaphoreTake(ioLock, portMAX_DELAY);  // the web server's task, when settings are saved
    cfgNew   = c;
    cfgDirty = true;                                  // applied by loop(): remount, then saved list or scan
    if (ioLock) xSemaphoreGive(ioLock);
    return complete;
  }

  void appendConfigData(Print &s) override {
    s.print(F("addInfo('SD GIF Player:enabled',1,'<button type=\"button\" onclick=\"location.href=&quot;/sdgif/list&quot;\">Download GIF list</button>');"));
    s.print(F("addInfo('SD GIF Player:folder',1,'on the card, e.g. /gifs (/ = whole card)');"));
    s.print(F("addInfo('SD GIF Player:subfolders',1,'also play GIFs in folders inside it');"));
    s.print(F("addInfo('SD GIF Player:saveList',1,'keep the GIF list on the card (/.sdgif): plays at once after boot. Written only when the GIFs changed; off = never write to the card');"));
    s.print(F("addInfo('SD GIF Player:maxGifKB',1,'KB (bigger files are skipped)');"));
    s.print(F("addInfo('SD GIF Player:pin_D3',1,'-1 = not wired<br><i>defaults: Waveshare ESP32-S3-RGB-Matrix (CLK 1, CMD 44, D0 17, D3 14)</i>');"));
  }

  uint16_t getId() override { return USERMOD_ID_UNSPECIFIED; }
};

const char WLEDSDGifUsermod::_name[] PROGMEM = "SD GIF Player";
const char WLEDSDGifUsermod::_json[] PROGMEM = "SDGIF";

} // namespace sdgif

static sdgif::WLEDSDGifUsermod wled_sd_gif;
REGISTER_USERMOD(wled_sd_gif);
