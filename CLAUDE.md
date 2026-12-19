# CLAUDE.md

Notes for Claude Code (and humans) working on **WLED SD GIF Player**, a WLED 16 usermod that plays GIFs from an SD card on a 2D LED matrix. The README is for users; this file is for changing the code.

## Working style

- If the user asks a question (how something works, whether something is feasible, what would happen if...), answer it. Don't edit code or build unless they ask for a change.
- After any code change, run `test/run.sh` and the ESP32 compile check (below). Add checks to `test/sim.cpp` for new behaviour.
- Keep `README.md` short and user-facing. Put design details here.
- Status: compiled against WLED v16.0.1 and tested in the PC simulation. **Not yet run on real hardware.** Update this line once it is.

## Layout

| Path | What |
|---|---|
| `wled_sd_gif.cpp` | The whole usermod (namespace `sdgif`, registered with `REGISTER_USERMOD`) |
| `library.json` | `name` must equal the name used in WLED's `custom_usermods`; `srcFilter` keeps `test/` out of the firmware |
| `platformio_override.ini.example` | Example WLED env |
| `test/run.sh` | Builds and runs the PC simulation (ASan + UBSan), writes `test/build/sheet.png` with the panel frames |
| `test/sim.cpp` | The checks (`CHECK(cond, "text")`); includes `../wled_sd_gif.cpp` directly |
| `test/fake/` | Mocks: `wled.h` (WLED, Arduino, ArduinoJson, AsyncWebServer subset), `SD_MMC.h` (the card is a host folder), `freertos/`, `soc/` |
| `test/make_test_card.py` | Generates the test card (good and broken GIFs, disposal cases, an empty folder, 3000 tiny GIFs) |

## Build and test

- **Firmware:** built inside a WLED 16 source tree, added via `custom_usermods` (see the example). Target env: `waveshare_esp32s3_32MB_hub75`, which is Arduino-ESP32 2.0.x (Tasmota) on ESP-IDF 4.4. The code must compile as **gnu++11** with **`-fno-exceptions`**: no C++14 features (no init-captures, no generic lambdas).
- **PC test:** `cd test && ./run.sh`. It needs g++, git (clones AnimatedGIF 1.4.7), python3 and Pillow. The script exits non-zero on any failure. Run with `VERBOSE=1` to see the usermod's debug prints. Build output goes to `test/build/` (git-ignored, recreated every run).
- **Using a new WLED, Arduino or IDF call:** add it to the mocks in `test/fake/`, close to how the real one behaves (return values and errno).

## How it works

**Hardware.** The card runs on the SD/MMC host in 1-bit mode at 20 MHz, with up to 4 open files. The Waveshare pins are CLK 1, CMD 44, D0 17 and D3 14. D3 is only pulled up so the card starts in SD mode. The defaults come from WLED's `UM_SD_*` flags. HUB75 on that board uses 4, 5, 6, 7, 15, 16, 18, 8, 3, 42, 9, 40, 2 and 41, and pins are reserved with `PinManager` as `UM_SdCard`. The card must be FAT32 (no exFAT in IDF 4.4). Names come back in code page 437.

**Everything runs from `loop()` in slices.** At most `SLICE_MS` (6 ms) of card work per call. There are also count caps (`SCAN_PER_STEP`, `SAVE_PER_STEP`, `LOAD_PER_STEP`), and those caps are what actually slice the work in the PC test, where `millis()` doesn't move within a call. Never add blocking loops. Loading the next GIF (`loaderStep`) has priority over background jobs (`jobStep`).

**States.** `enum class St` covers Disabled, Starting, BadPins, PinConflict, NoCard, CardError, NoFolder, Loading, Scanning, NoGifs and Ready. `drawState()` shows them on the panel, using the 3×5 Tom Thumb font: ASCII only, uppercase, about 32 characters on 128 px. `stateText()` gives the same for the Info page.

**Lists.**
- Lists are held in `List` structs: paths relative to the card root in a PSRAM pool, sorted with `pathCmp` (case-insensitive, ties broken by case).
- `lib` is the list being played. `fresh` is built by a scan or read from the saved list, then swapped in with `installFresh()`. That keeps the current round: GIFs already shown stay shown, and alphabetical order carries on.
- `listGen` changes whenever `lib` changes, and invalidates any stored index (`Gif.idx` plus `gen`).
- `skipWhy[]` holds a `Why` code per file, so broken files are skipped until the list changes.
- Play order is a shuffle bag (`order`, `orderPos`, `pickNext`).

**Saved list and card writes** are the core guarantee, so keep them:
- Saved lists live in `/.sdgif/index-a.txt` and `index-b.txt`. The first line is a fixed 55-byte header with `gen`, `count` and a CRC-32 of the rest. Then come `folder=`, `subfolders=`, `full=`, and the paths.
- A save writes the *other* file with an `SDGIF-PENDING` header first, then the paths, then rewrites the header in place. An interrupted save leaves an invalid file and the previous list intact.
- **`saveStep()` is the only code that writes to the card**, and `writeOps` counts every open-for-write. It runs only when a scan found the list differs from the saved one, or there is none. Boot with an unchanged card, and playback, never write; the tests check this byte for byte. `saveList = false` means no writes at all. Don't add writes elsewhere (state, stats, logs).
- **Change detection** reads the folder: at every boot the usermod plays from the saved list and scans in the background (`wantBgScan`). It deliberately does *not* use FAT32's FSInfo free-cluster count, because Windows doesn't keep it up to date. A listed file that's missing (`fileMissing`, ENOENT) is just skipped. Other open errors count toward a card check (`recheckCard`, a remount).
- Scans treat a `readdir` NULL with `errno` set as a read error and drop the partial list (`scanFailed`). After `MAX_IO_ERRORS` the state is `CardError`.

**Threads.** WLED's web server runs in another task. `loop()` holds `ioLock` (a FreeRTOS mutex) while it works (see `work()`). These take it too:
- `onUpdateBegin()`, called from the OTA handler
- `readFromConfig()`, called when the settings are saved
- the list download `fillDownload()`, which uses a zero-wait take and returns `RESPONSE_TRY_AGAIN` if busy

The effect function (`mode_sd_gif`) runs in the loop task but *outside* the lock (from `strip.service()`). It may set skip codes and swap GIF buffers, but must never free or reallocate `lib`, `skipWhy` or `order`. Anything that does must be in `loop()`.

**Memory.**
- PSRAM (`p_malloc`) holds the lists, the GIF files (current and next) and the canvas.
- SD transfers go through internal DMA-capable buffers (`allocIoBuf`), because the SD host can't DMA into PSRAM.
- The decoder is a placement-new `AnimatedGIF` in `d_malloc` memory. Use AnimatedGIF directly, not WLED's `GifDecoder` wrapper: its static callbacks are per template instance.
- Everything except the list is freed after 5 s without the effect (`releasePlayer`).

**Web/UI.**
- The settings key is `"SD GIF Player"`, with fields from `addToConfig`. Hints and the Download button come from `appendConfigData`, using `addInfo` HTML.
- `GET /sdgif/list` serves the in-memory list as chunked text, needs `correctPIN`, and never touches the card.
- JSON state: `{"SDGIF":{"next":true}}` and `{"SDGIF":{"rescan":true}}`.
- Effect metadata is `_data_FX_MODE_SD_GIF`.

## Conventions

- Plain-English comments, short, explaining *why*. No `TODO` litter.
- Keep everything in namespace `sdgif`; the only globals outside it are the usermod instance and the registration.
- New card or network behaviour comes with a test: a power cut can be simulated by copying the card folder mid-save (see `sim.cpp`), and a pulled card by replacing the card folder with a file (`pullCard()`).
- Version in `library.json`: bump the minor version for features and the patch version for fixes.
