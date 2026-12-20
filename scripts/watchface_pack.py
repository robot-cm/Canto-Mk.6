#!/usr/bin/env python3
"""Create a Canto Mk.6 watchface image pack.

Reads photos, center-crops each to 1:1, resizes to a small square (default
240x240 to match the round screen) and compresses them into palette PNGs to
keep SD usage and LVGL decode memory low. Writes a manifest.json so the
watchface carousel can find the images in order.

Pack layout on the SD card:
    /sdcard/watchface/<pack>/manifest.json
    /sdcard/watchface/<pack>/img_001.png ...

Usage:
    # one or more images
    python3 scripts/watchface_pack.py photos/a.jpg photos/b.png -o /sdcard/watchface/MyPack
    # an entire folder (non-image files are ignored)
    python3 scripts/watchface_pack.py photos/ -o /sdcard/watchface/MyPack --name "My Pack"
    # full-colour PNG instead of 256-colour palette
    python3 scripts/watchface_pack.py photos/ -o out --colors 0
"""
import argparse
import json
import re
from pathlib import Path

from PIL import Image, ImageOps

IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".webp", ".bmp"}


def collect_inputs(items):
    files = []
    for it in items:
        p = Path(it)
        if p.is_dir():
            for f in sorted(p.iterdir()):
                if f.is_file() and f.suffix.lower() in IMAGE_EXTS:
                    files.append(f)
        elif p.is_file() and p.suffix.lower() in IMAGE_EXTS:
            files.append(p)
        else:
            print(f"SKIP {it}: not an image file or folder")
    return files


def crop_square(im):
    """Center-crop to 1:1."""
    w, h = im.size
    side = min(w, h)
    left = (w - side) // 2
    top = (h - side) // 2
    return im.crop((left, top, left + side, top + side))


def main():
    ap = argparse.ArgumentParser(description="Build a 1:1 watchface image pack")
    ap.add_argument("inputs", nargs="+", help="image files and/or folders")
    ap.add_argument("-o", "--out", required=True, help="output pack folder")
    ap.add_argument("--size", type=int, default=240,
                    help="output square size in pixels (default 240)")
    ap.add_argument("--colors", type=int, default=256,
                    help="palette colours, 0 = full colour (default 256)")
    ap.add_argument("--name", default=None,
                    help="pack display name (default: output folder name)")
    args = ap.parse_args()

    files = collect_inputs(args.inputs)
    if not files:
        raise SystemExit("no input images found")

    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)

    images = []
    total_in = total_out = 0
    for idx, src in enumerate(files, 1):
        try:
            im = Image.open(src)
            im = ImageOps.exif_transpose(im)
        except Exception as e:
            print(f"SKIP {src}: {e}")
            continue

        if im.mode in ("RGBA", "LA") or (im.mode == "P" and "transparency" in im.info):
            im = im.convert("RGBA")
        else:
            im = im.convert("RGB")

        im = crop_square(im)
        if im.size != (args.size, args.size):
            im = im.resize((args.size, args.size), Image.LANCZOS)

        if args.colors > 0:
            im = im.convert("RGB").quantize(colors=args.colors, method=Image.MEDIANCUT)

        out_name = f"img_{idx:03d}.png"
        out_path = out_dir / out_name
        im.save(out_path, "PNG", optimize=True, compress_level=9)

        total_in += src.stat().st_size
        total_out += out_path.stat().st_size
        images.append(out_name)
        print(f"{src.name} -> {out_name} ({out_path.stat().st_size} B)")

    manifest = {
        "name": args.name if args.name else out_dir.name,
        "images": images,
    }
    (out_dir / "manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )

    print(f"pack: {out_dir}  images={len(images)}  "
          f"size {total_in} -> {total_out} B")


if __name__ == "__main__":
    main()
