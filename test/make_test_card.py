#!/usr/bin/env python3
"""Builds the fake SD card for the host simulation: good GIFs, broken ones, junk, subfolders,
transparency / disposal 2 / disposal 3 / partial-frame cases.  Usage: make_test_card.py <dir>"""
import glob, os, shutil, sys, struct
from PIL import Image, ImageDraw

root = sys.argv[1] if len(sys.argv) > 1 else 'card'
for old in [root] + glob.glob(root + '.*'):                  # a clean card every run (and no old snapshots)
    if os.path.isdir(old): shutil.rmtree(old)
    elif os.path.exists(old): os.remove(old)
for d in ['gifs', 'gifs/sub', 'gifs/sub/deeper', 'empty', 'bad', 'sprite', 'disp3', 'many']:
    os.makedirs(f'{root}/{d}', exist_ok=True)

# --- minimal GIF89a writer with exact frame rectangles (Pillow re-encodes deltas, which hides disposal bugs)
def lzw(indices, min_bits):
    clear = 1 << min_bits; eoi = clear + 1; out = []; buf = 0; nb = 0
    def emit(code, size):
        nonlocal buf, nb
        buf |= code << nb; nb += size
        while nb >= 8: out.append(buf & 255); buf >>= 8; nb -= 8
    size = min_bits + 1; table = {(i,): i for i in range(clear)}; nxt = eoi + 1
    emit(clear, size); w = ()
    for p in indices:
        wc = w + (p,)
        if wc in table: w = wc; continue
        emit(table[w], size)
        if nxt < 4096:
            table[wc] = nxt; nxt += 1
            if nxt > (1 << size) and size < 12: size += 1
        else:
            emit(clear, size); table = {(i,): i for i in range(clear)}; nxt = eoi + 1; size = min_bits + 1
        w = (p,)
    if w: emit(table[w], size)
    emit(eoi, size)
    if nb: out.append(buf & 255)
    return bytes(out)

def raw_gif(path, W, H, palette, frames):
    bits = 1
    while (1 << bits) < len(palette): bits += 1
    pal = b''.join(bytes(c) for c in palette) + b'\0' * 3 * ((1 << bits) - len(palette))
    b = bytearray(b'GIF89a' + struct.pack('<HHBBB', W, H, 0x80 | ((bits - 1) << 4) | (bits - 1), 0, 0) + pal)
    b += b'\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00'
    for (x, y, w, h, px, delay, disp, tr) in frames:
        b += b'\x21\xf9\x04' + bytes([(disp << 2) | (1 if tr is not None else 0)]) + struct.pack('<H', delay // 10) + bytes([tr or 0]) + b'\x00'
        b += b'\x2c' + struct.pack('<HHHHB', x, y, w, h, 0)
        mb = max(2, bits); data = lzw(px, mb); b += bytes([mb])
        for i in range(0, len(data), 255): ch = data[i:i + 255]; b += bytes([len(ch)]) + ch
        b += b'\x00'
    b += b'\x3b'
    open(path, 'wb').write(b)

# 1) full-panel animation, 12 frames x 80 ms
frames = []
for i in range(12):
    im = Image.new('RGB', (128, 32), (0, 0, 40)); d = ImageDraw.Draw(im)
    d.rectangle([i * 10, 4, i * 10 + 12, 27], fill=(255, 0, 0))
    for k in range(i + 1): d.rectangle([2 + k * 5, 29, 4 + k * 5, 31], fill=(0, 255, 0))
    frames.append(im)
frames[0].save(f'{root}/gifs/anim_128x32.gif', save_all=True, append_images=frames[1:], duration=80, loop=0)

# 2) 32x32 ball on a transparent background, disposal 2: no trail expected
fr = []
for i in range(8):
    im = Image.new('P', (32, 32), 0); im.putpalette([0, 0, 0, 255, 255, 0, 0, 128, 255] + [0, 0, 0] * 253)
    d = ImageDraw.Draw(im); d.ellipse([i * 3, 8, i * 3 + 10, 18], fill=1); d.rectangle([0, 28, 31, 31], fill=2)
    fr.append(im)
for dst in ('sprite', 'gifs'):
    fr[0].save(f'{root}/{dst}/sprite_32x32.gif', save_all=True, append_images=fr[1:], duration=100, loop=0,
               transparency=0, disposal=2, optimize=False)

# 3) still 64x16 (Fit upscales x2)
im = Image.new('RGB', (64, 16), (30, 30, 30)); d = ImageDraw.Draw(im)
d.rectangle([0, 0, 63, 15], outline=(255, 255, 255)); d.line([0, 0, 63, 15], fill=(255, 0, 255)); d.line([0, 15, 63, 0], fill=(0, 255, 255))
im.save(f'{root}/gifs/still_64x16.gif')

# 4-7) broken / junk / subfolders
open(f'{root}/gifs/not_a_gif.gif', 'w').write('hello, I am text\n' * 4)
Image.new('RGB', (400, 40), (255, 0, 0)).save(f'{root}/gifs/huge_400x40.gif')
open(f'{root}/gifs/._anim_128x32.gif', 'wb').write(b'\0' * 4096)            # macOS junk: must be ignored
open(f'{root}/gifs/readme.txt', 'w').write('x')
im = Image.new('RGB', (128, 32), (0, 60, 0)); ImageDraw.Draw(im).rectangle([40, 8, 88, 24], fill=(255, 255, 255))
im.save(f'{root}/gifs/sub/deep_white_box.GIF')
Image.new('RGB', (128, 32), (60, 0, 60)).save(f'{root}/gifs/sub/deeper/level3.gif')

# 8) partial frames (Pillow stores only the changed rectangle)
fr = []; base = Image.new('RGB', (96, 24), (0, 0, 80))
for i in range(6):
    im = base.copy(); ImageDraw.Draw(im).rectangle([10 + i * 12, 6, 20 + i * 12, 16], fill=(255, 128, 0)); fr.append(im)
fr[0].save(f'{root}/gifs/partial_96x24.gif', save_all=True, append_images=fr[1:], duration=120, loop=0, optimize=True)

# 9) disposal 3 / 2 with small frame rectangles: frame 2 must not show frame 1's red box
P = [(0, 0, 255), (255, 0, 0), (0, 255, 0), (0, 0, 0)]
f0 = (0, 0, 32, 16, [0] * 512, 300, 1, None)
f2 = (20, 4, 8, 8, [2] * 64, 3000, 1, None)
raw_gif(f'{root}/disp3/disp3.gif', 32, 16, P, [f0, (2, 2, 8, 8, [1] * 64, 300, 3, None), f2])
raw_gif(f'{root}/disp3/disp2.gif', 32, 16, P, [f0, (2, 2, 8, 8, [1] * 64, 300, 2, None), f2])

# folder with only broken files
open(f'{root}/bad/a.gif', 'w').write('nope')
Image.new('RGB', (400, 10)).save(f'{root}/bad/wide.gif')
# a big folder: 3000 tiny GIFs (hard links to one file), so scanning and saving the list take several steps
Image.new('RGB', (8, 8), (0, 90, 90)).save(f'{root}/many/f0000.gif')
for i in range(1, 3000): os.link(f'{root}/many/f0000.gif', f'{root}/many/f{i:04d}.gif')
print(f'test card ready in {root}')
