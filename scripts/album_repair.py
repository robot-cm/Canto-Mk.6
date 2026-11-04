#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file album_repair.py
@brief Repair Album asset placement WITHOUT touching the images.

Background
----------
The Album app (com.cantomk6.album) looks for pre-encoded assets in hidden
folders NEXT TO each image file:

    <img dir>/.thumb/<base>.bin      RGB565 thumbnail, fitted to <=240 px
    <img dir>/.tiles/<base>/meta.txt "orig_w orig_h tile cols rows"
    <img dir>/.tiles/<base>/tile_<c>_<r>.bin

A previous "organise into sub-folders" step moved the images into
sub-directories (e.g. cyberpunk2077_1/, cyberpunk2077_2/) but left the
.thumb/.tiles folders in the parent directory, so the app can no longer find
them (its lookup is strictly same-directory).

What this script does
---------------------
- Scans for images recursively (png/jpg/jpeg/bmp), preserving whatever
  sub-directory layout is already there.
- DOES NOT copy, resize, or re-encode any image. The pixels are only read to
  produce the pre-encoded RGB565 assets. Image files are byte-for-byte
  untouched.
- Regenerates .thumb/ and .tiles/ in the image's own directory, exactly
  matching the Album app's contract.
- Optionally deletes stale .thumb/.tiles folders that sit in directories that
  no longer contain their images (--prune), otherwise just reports them.

This differs from album_optimize.py (which normalizes size/dimension and
copies/renames the image itself). Use this when the images are already the
final ones and only the asset placement is broken.

Usage:
    python3 scripts/album_repair.py -i <album dir>
    python3 scripts/album_repair.py -i <album dir> --zoom 4.0 --prune
    python3 scripts/album_repair.py -i <album dir> --dry-run

Requires: Pillow. Optional: numpy (faster RGB565 packing).

Keep in sync with src/apps/album/cos_album.c:
    ALBUM_IMG_MAX      150  (fit box px)
    ALBUM_VIEW         240  (viewport px)
    ALBUM_TILE_PITCH_MAX 1024
    ALBUM_ENC_SIDE_MAX 8192
    meta.txt parsed as: sscanf("%d %d %d %d %d", ow, oh, ts, cols, rows)
    tile files: tile_<c>_<r>.bin, c in [0,cols), r in [0,rows), both zero-based
"""

import argparse
import os
import struct
import sys

from PIL import Image

try:
    import numpy as np
    HAVE_NUMPY = True
except ImportError:
    np = None
    HAVE_NUMPY = False

EXTS = (".png", ".jpg", ".jpeg", ".bmp")

LV_MAGIC = 0x19
CF_RGB565 = 0x12            # LV_COLOR_FORMAT_RGB565
LV_BIN_HEADER = 12

THUMB_MAX = 240             # thumbnail fit box (px)
TILE_DEFAULT = 256          # tile edge (px)
FIT_BOX_PX = 150            # ALBUM_IMG_MAX
VIEW_PX = 240               # ALBUM_VIEW
ZOOM_DEFAULT = 4.0
ENC_MIN = 512               # quality floor for the pre-encode long edge
BUDGET_DEFAULT = 1.2        # max pre-encode bytes vs the image file size


def _rgb565_blob(im):
    """RGB image -> raw RGB565 little-endian bytes (R5<<11|G6<<5|B5)."""
    im = im.convert("RGB")
    if HAVE_NUMPY:
        a = np.asarray(im, dtype=np.uint16)
        v = ((a[..., 0] & 0xF8) << 8) | ((a[..., 1] & 0xFC) << 3) | (a[..., 2] >> 3)
        return v.astype("<u2", copy=False).tobytes()
    w, h = im.size
    raw = im.tobytes()
    data = bytearray(w * h * 2)
    off = 0
    for r, g, b in struct.iter_unpack("BBB", raw):
        v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        data[off] = v & 0xFF
        data[off + 1] = v >> 8
        off += 2
    return bytes(data)


def _save_bin(im, out):
    w, h = im.size
    header = struct.pack("<BBHHHHH", LV_MAGIC, CF_RGB565, 0, w, h, w * 2, 0)
    with open(out, "wb") as f:
        f.write(header)
        f.write(_rgb565_blob(im))


def _tiles_bytes(w, h, tile):
    cols = (w + tile - 1) // tile
    rows = (h + tile - 1) // tile
    n = 0
    for c in range(cols):
        tw = min(tile, w - c * tile)
        for r in range(rows):
            th = min(tile, h - r * tile)
            n += LV_BIN_HEADER + tw * th * 2
    return n


def _thumb_bytes(w, h):
    tw, th = w, h
    if tw > THUMB_MAX or th > THUMB_MAX:
        r = THUMB_MAX / float(max(tw, th))
        tw, th = max(1, int(tw * r)), max(1, int(th * r))
    return LV_BIN_HEADER + tw * th * 2


def _enc_size(w, h, budget_bytes, enc_max, tile):
    """Largest pre-encode size that fits the budget AND the zoom cap."""
    if enc_max and max(w, h) > enc_max:
        r = enc_max / float(max(w, h))
        w, h = max(1, int(w * r)), max(1, int(h * r))

    def cost(a, b):
        return _tiles_bytes(a, b, tile) + _thumb_bytes(a, b)

    lo = min(ENC_MIN, max(w, h))
    if cost(w, h) <= budget_bytes:
        return w, h
    while True:
        long = max(w, h)
        if long <= lo:
            return w, h
        step = max(0.88, lo / float(long))
        w2, h2 = max(1, int(w * step)), max(1, int(h * step))
        if (w2, h2) == (w, h):
            return w, h
        if max(w2, h2) <= lo or cost(w2, h2) <= budget_bytes:
            return w2, h2
        w, h = w2, h2


def _gen_thumb(im, out):
    w, h = im.size
    if w > THUMB_MAX or h > THUMB_MAX:
        r = THUMB_MAX / float(max(w, h))
        im = im.resize((max(1, int(w * r)), max(1, int(h * r))), Image.LANCZOS)
    _save_bin(im, out)


def _gen_tiles(im, out_dir, tile):
    w, h = im.size
    cols = (w + tile - 1) // tile
    rows = (h + tile - 1) // tile
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "meta.txt"), "w") as f:
        f.write("%d %d %d %d %d\n" % (w, h, tile, cols, rows))
    pix = _rgb565_blob(im)
    stride = w * 2
    for c in range(cols):
        x0 = c * tile
        x1 = min(x0 + tile, w)
        for r in range(rows):
            y0 = r * tile
            y1 = min(y0 + tile, h)
            tw, th = x1 - x0, y1 - y0
            tbytes = b"".join(
                pix[y * stride + x0 * 2:y * stride + x1 * 2]
                for y in range(y0, y1))
            header = struct.pack("<BBHHHHH", LV_MAGIC, CF_RGB565, 0, tw, th,
                                 tw * 2, 0)
            with open(os.path.join(out_dir, "tile_%d_%d.bin" % (c, r)),
                      "wb") as f:
                f.write(header)
                f.write(tbytes)


def collect_images(root):
    found = []
    for dirpath, _dirnames, filenames in os.walk(root):
        # never descend into our own output folders
        if os.path.basename(dirpath) in (".thumb", ".tiles"):
            _dirnames[:] = []
            continue
        for fn in sorted(filenames):
            if fn.lower().endswith(EXTS):
                found.append(os.path.join(dirpath, fn))
    return found


def repair_one(img_path, zoom, budget_ratio, tile, dry_run):
    """Regenerate .thumb/.tiles next to img_path. Returns (status, detail)."""
    base = os.path.splitext(os.path.basename(img_path))[0]
    img_dir = os.path.dirname(img_path)
    try:
        im = Image.open(img_path)
        im.load()
    except Exception as e:
        return ("failed", "decode: %s" % e)

    src_size = os.path.getsize(img_path)
    enc_max = int(round(FIT_BOX_PX * zoom))
    budget = max(1, int(src_size * budget_ratio))

    # Pre-encode resolution: bounded by zoom cap and byte budget, never
    # upscaled past the real image size.
    w, h = im.size
    enc_w, enc_h = _enc_size(w, h, budget, enc_max, tile)
    if (enc_w, enc_h) != (w, h):
        enc_im = im.resize((enc_w, enc_h), Image.LANCZOS)
    else:
        enc_im = im

    if dry_run:
        z = max(enc_w, enc_h) / float(FIT_BOX_PX)
        return ("ok", "would encode %dx%d (%.1fx zoom)" % (enc_w, enc_h, z))

    tdir = os.path.join(img_dir, ".thumb")
    os.makedirs(tdir, exist_ok=True)
    _gen_thumb(enc_im, os.path.join(tdir, base + ".bin"))
    _gen_tiles(enc_im, os.path.join(img_dir, ".tiles", base), tile)

    z = max(enc_w, enc_h) / float(FIT_BOX_PX)
    return ("ok", "%dx%d -> enc %dx%d (%.1fx zoom)"
            % (w, h, enc_w, enc_h, z))


def find_stale_assets(root):
    """List .thumb/.tiles dirs whose parent dir has no matching images."""
    stale = []
    for dirpath, _dirnames, filenames in os.walk(root):
        base = os.path.basename(dirpath)
        if base in (".thumb", ".tiles"):
            parent = os.path.dirname(dirpath)
            # any image directly in parent?
            has_img = any(fn.lower().endswith(EXTS)
                          for fn in os.listdir(parent)
                          if os.path.isfile(os.path.join(parent, fn)))
            if not has_img:
                stale.append(dirpath)
    return stale


def main():
    ap = argparse.ArgumentParser(
        description="Repair Album .thumb/.tiles placement in place, without "
                    "re-encoding or moving the images.")
    ap.add_argument("-i", "--input", required=True,
                    help="album directory to repair in place")
    ap.add_argument("--zoom", type=float, default=ZOOM_DEFAULT,
                    help="double-tap magnification target (default %.1f)"
                         % ZOOM_DEFAULT)
    ap.add_argument("--budget", type=float, default=BUDGET_DEFAULT,
                    help="max pre-encode bytes as a ratio of image size "
                         "(default %.1f)" % BUDGET_DEFAULT)
    ap.add_argument("--tile-size", type=int, default=TILE_DEFAULT,
                    help="tile edge px (default %d)" % TILE_DEFAULT)
    ap.add_argument("--prune", action="store_true",
                    help="delete stale .thumb/.tiles folders that no longer "
                         "sit beside their images")
    ap.add_argument("--dry-run", action="store_true",
                    help="report what would be generated, write nothing")
    args = ap.parse_args()

    root = os.path.abspath(args.input)
    if not os.path.isdir(root):
        print("ERROR: not a directory: %s" % root, file=sys.stderr)
        return 1

    images = collect_images(root)
    if not images:
        print("No images found under %s" % root)
        return 0

    print("images: %d  (zoom %.1fx, budget %.1fx, tile %d, %s)"
          % (len(images), args.zoom, args.budget, args.tile_size,
             "dry-run" if args.dry_run else "writing"))

    n_ok = n_fail = 0
    for p in images:
        status, detail = repair_one(p, args.zoom, args.budget,
                                    args.tile_size, args.dry_run)
        if status == "ok":
            n_ok += 1
        else:
            n_fail += 1
        print("[%s] %s  (%s)" % (status, os.path.relpath(p, root), detail))

    stale = find_stale_assets(root) if not args.dry_run else []
    print("----")
    print("ok: %d   failed: %d   total: %d" % (n_ok, n_fail, len(images)))

    if stale:
        print("stale asset folders (no matching image beside them):")
        for s in stale:
            print("  %s" % os.path.relpath(s, root))
        if args.prune:
            import shutil
            for s in stale:
                shutil.rmtree(s, ignore_errors=True)
                print("  pruned %s" % os.path.relpath(s, root))
        else:
            print("re-run with --prune to delete them")
    return 0 if n_fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
