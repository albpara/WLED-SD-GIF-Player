// Host mock of arduino-esp32's SD_MMC: the "card" is the folder SDGIF_MOUNT points to.
// Pulling the card is simulated by replacing the folder with a plain file (every access then fails
// with ENOTDIR, like an I/O error, and unlike "file not found").
#pragma once
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <dirent.h>
#include <sys/stat.h>
#define FILE_READ "r"
#define SDMMC_FREQ_DEFAULT 20000
struct File {
  FILE *f = nullptr; bool dir = false; size_t sz = 0;
  explicit operator bool() const { return f || dir; }
  bool isDirectory() { return dir; }
  size_t size() { return sz; }
  size_t read(uint8_t *b, size_t n) { return f ? fread(b, 1, n, f) : 0; }
  void close() { if (f) fclose(f); f = nullptr; dir = false; }
};
struct SDMMCFS {
  std::string mp; bool isMounted = false; int begins = 0;
  bool setPins(int, int, int) { return true; }
  bool begin(const char *mountpoint, bool oneBit, bool format, int, uint8_t) {
    struct stat st; mp = mountpoint; begins++;
    isMounted = oneBit && !format && stat((mp + "/").c_str(), &st) == 0;   // 1-bit mode, never format
    return isMounted;
  }
  void end() { isMounted = false; }
  uint64_t cardSize() { return 15931539456ULL; }
  File open(const char *p, const char *) {
    File r; std::string full = mp + p; struct stat st;
    if (!isMounted || stat(full.c_str(), &st)) return r;
    if (S_ISDIR(st.st_mode)) { r.dir = true; return r; }
    r.f = fopen(full.c_str(), "rb"); r.sz = st.st_size; return r;
  }
};
extern SDMMCFS SD_MMC;
