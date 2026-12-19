# WLED SD GIF Player

A [WLED](https://github.com/wled/WLED) 16.x usermod that plays GIFs from an SD card on an LED matrix, on its own: no PC or phone sending anything.

<img width="536" height="561" alt="imagen" src="https://github.com/user-attachments/assets/66487c85-e7c8-4edf-823c-41e819b5e5d6" />

Made for the **Waveshare ESP32-S3-RGB-Matrix** (128×32 HUB75), whose TF slot gives the default pins. Any ESP32 or ESP32-S3 with an SD/MMC slot and PSRAM can use it.

## Features

- **SD GIF effect**: plays every GIF in a folder of the card, subfolders included, shuffled (each GIF once per round) or alphabetically.
- **Starts straight away, even with thousands of GIFs**: the list of GIFs is kept on the card, and changes made on a PC are picked up in the background.
- **Careful with the card**: it only writes when the GIFs have changed, and a save cut short by a power loss is harmless. It never writes to flash.
- **Smooth playback**: each GIF is read into PSRAM while the previous one plays, then decoded from RAM. Transparency, all disposal methods and four scaling modes are supported.
- **Clear errors**: the panel and WLED's Info page say why nothing is playing (no card, folder missing, no GIFs, pin conflict...).
- **Downloadable list**: from the settings page, with the reason for every GIF it can't play.

## Install

Build WLED 16 from source with the usermod added to your env in `platformio_override.ini`:

```ini
[env:sd_gif]
extends = env:waveshare_esp32s3_32MB_hub75
custom_usermods =
  Internal_Temperature
  audioreactive = https://github.com/MoonModules/WLED-AudioReactive-Usermod#171c0bbc2bc47e2c11ae203dd00beed82865df2b
  WLED-SD-GIF-Player = https://github.com/albpara/WLED-SD-GIF-Player
```

`custom_usermods` replaces the list of the env it extends, so keep the ones it had. Don't add WLED's `sd_card` usermod too: both would claim the same pins. See [`platformio_override.ini.example`](platformio_override.ini.example) for a local copy and other pins.

## The card

- **FAT32.** Cards of 64 GB and larger come as exFAT, which isn't supported.
- Put the GIFs in **`/gifs`** (configurable). Subfolders are fine.
- Best at the panel's size. The largest canvas the decoder accepts is 320×320.
- Use plain ASCII file names.

To add GIFs, copy them on a PC and put the card back. The usermod creates `/.sdgif` for its saved list; leave it there.

## Use

Pick the **SD GIF** effect on a 2D segment.

| Control | Meaning |
|---|---|
| Speed | 128 = as made, 0 = ¼, 255 ≈ 4× |
| Loops | Complete loops before the next GIF (0 = don't wait for the end) |
| Min. / Max. seconds | Time on screen (Max 0 = no limit). To play each GIF exactly once: Loops 1, Min 0, Max 0. |
| Scaling | 1:1, Fit (integer upscale), Fill, Stretch |
| Shuffle | Random order, each GIF once per round. Off = alphabetical. |
| Show name | File name for 3 s at the start |
| Colors | Text, Background (letterbox and transparent pixels) |

**Config → Usermods → SD GIF Player:**

| Setting | Meaning | Default |
|---|---|---|
| Folder | Folder on the card (`/` = whole card) | `/gifs` |
| Subfolders | Include folders inside it (4 levels) | on |
| Save list | Keep the GIF list on the card. Off = never write to the card. | on |
| Max GIF KB | Bigger files are skipped | 1024 |
| Pins | CLK, CMD, D0, D3 | 1, 44, 17, 14 |

The **Download GIF list** button on the same page saves `sdgif-list.txt`. It lists every GIF as the ESP32 sees it, which one is playing, and why any GIF is skipped (not a GIF, too big, canvas too large, missing...).

JSON API: `{"SDGIF":{"next":true}}` skips to the next GIF. `{"SDGIF":{"rescan":true}}` reads the card again.

## How it treats the card

At boot it reads the saved list (`/.sdgif/index-a.txt` or `index-b.txt`) and starts playing straight away. Then it checks the folder in the background, reading only.

- **The GIFs are the same:** nothing is written.
- **They changed** (added, deleted or renamed on a PC): the new list is saved, without restarting the current round.

Each save goes to the other of the two files and is only marked as valid once it's complete. If the power is lost or the card is pulled out during a save, the previous list is still used.

It reads the folder rather than the card's free-space counter because Windows doesn't keep that counter up to date.

## Panel messages

| Message | Meaning |
|---|---|
| `NO SD CARD` | Not mounted: no card, not FAT32 or wrong pins. Retries every 15 s while shown. |
| `SD CARD ERROR` | The card mounts but can't be read |
| `FOLDER NOT FOUND` / `NO GIFS FOUND IN` | Check the *Folder* setting |
| `NO PLAYABLE GIFS` | Every file failed: download the list to see why |
| `SD PIN CONFLICT` / `BAD SD PIN SETUP` | An SD pin is used by something else, or invalid |
| `READING GIF LIST...` / `SCANNING SD CARD...` | Starting up (scanning only the first time) |

## Development

`test/run.sh` runs the usermod on a PC against mocks of the WLED, Arduino and ESP-IDF calls it uses, with a generated test card. It needs g++, git, python3 and Pillow, and runs with AddressSanitizer and UBSan. It checks playback, timing, errors, card removal, the saved list (including power cuts during a save), the list download and memory leaks. Notes for contributors (and Claude Code) are in [`CLAUDE.md`](CLAUDE.md).

## Credits

- GIF decoding: [AnimatedGIF](https://github.com/bitbank2/AnimatedGIF) by Larry Bank (Apache 2.0), which WLED already includes.
- Message font: Tom Thumb by Brian Swetland and Robey Pointer (MIT, also released as CC0).
