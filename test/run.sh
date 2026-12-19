#!/bin/bash
# Host simulation of the usermod, no ESP32 needed: fake WLED (fake/), a fake SD card built by
# make_test_card.py, the real AnimatedGIF decoder, and a 128x32 virtual panel dumped to build/sheet.png.
# Needs g++, git, python3 with Pillow (pip install pillow).
set -e
cd "$(dirname "$0")"
B="$PWD/build"
mkdir -p "$B/frames"
if [ ! -d "$B/AnimatedGIF" ]; then
  git clone -q --depth 1 --branch 1.4.7 https://github.com/bitbank2/AnimatedGIF.git "$B/AnimatedGIF"   # the version WLED pins (^1.4.7)
fi
sed -i 's/#define MAX_WIDTH 2048/#define MAX_WIDTH 320/' "$B/AnimatedGIF/src/AnimatedGIF.h"   # same canvas limit as on the ESP32
python3 make_test_card.py "$B/card"
g++ -std=gnu++17 -O1 -g -fsanitize=address,undefined -D__LINUX__ -DARDUINO_ARCH_ESP32 -DWLED_ENABLE_GIF \
    -DSDGIF_MOUNT="\"$B/card\"" -Wall -Wextra -Wno-unused-parameter \
    -Ifake -I"$B/AnimatedGIF/src" sim.cpp "$B/AnimatedGIF/src/AnimatedGIF.cpp" -o "$B/sim"
(cd "$B" && ./sim)
python3 sheet.py "$B/frames" "$B/sheet.png" > /dev/null && echo "panel frames: $B/sheet.png"
