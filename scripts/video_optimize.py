#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file video_optimize.py
@brief Turn ordinary videos into the streamed "clip" packages the Video app
       (com.cantomk6.videos) plays on the 240x240 round panel.

Why pre-encode: the firmware has no video decoder. Each frame is baked into a
4bpp palette-indexed image, so playback is just a sequential SD read.

Why segmented: a minutes-long clip is tens of MB. One file would force either a
huge allocation or a seek per frame. The clip is split into segments of
SEG_FRAMES frames; the device keeps two resident (one drawn, one prefetched),
so memory is constant regardless of clip length and SD reads stay sequential.

Why 4bpp: 240x135 is ~16 KB per frame vs ~65 KB at RGB565 -- 4x denser. Each
segment carries its OWN 16-colour palette, so colour adapts to the content of
that segment instead of being fixed for the whole clip.

Audio is dropped entirely (`-an`): the device has no speaker, and the source
file is not copied either, so nothing wasted ends up on the card.

Output layout:

    <out>/videos/<name>.mp4          <- NOT produced (source stays on the PC)
    <out>/videos/.clip/<name>/index.bin     24B header + 16B per segment
    <out>/videos/.clip/<name>/seg_0000.bin  4bpp pixels + 16-colour palette
    <out>/videos/.clip/<name>/seg_0001.bin  ...
    <out>/videos/.clip/<name>/meta.txt      "fps w h frames seg_frames segs dur_ms"

Copy the produced videos/ folder onto /sdcard/videos/.

Typical sizes at 10 fps, 4bpp:
    240x135  16 KB/frame  = 0.16 MB/s  -> 3 min ~ 30 MB
    160x90    7 KB/frame  = 0.07 MB/s  -> 3 min ~ 13 MB

Usage:
    python3 scripts/video_optimize.py -i <dir> -o <dir>
    python3 scripts/video_optimize.py -i <dir> -o <dir> --scale 160
    python3 scripts/video_optimize.py -i <clip.mp4> -o <dir> --rotate 90
    python3 scripts/video_optimize.py -i <dir> -o <dir> --start 5 --end 65
    python3 scripts/video_optimize.py -i <dir> -o <dir> --dry-run

    --rotate 90 / 270 makes a portrait (phone-shot) clip fill the round panel.

Requires: Pillow
          numpy (optional, ~10x faster palette quantisation + 4bpp packing)
          A system `ffmpeg` on PATH, or `pip install imageio-ffmpeg`.
"""

import argparse
import json
import multiprocessing as mp
import os
import re
import shutil
import struct
import subprocess
import sys

from PIL import Image

EXTS = (".mp4", ".mov", ".mkv", ".avi", ".webm", ".m4v")

# Keep in sync with src/apps/video/cos_video_player.h
CLIP_MAGIC = b"CLIP"
CLIP_VERSION = 2
CLIP_INDEX_HDR = 24          # magic(4) ver(1) fps(1) rsv(2)
                             # w(2) h(2) frames(2) seg_frames(2) segs(2) rsv(2)
                             # dur_ms(4)
CLIP_ENT_SIZE = 16           # off u32, bytes u32, frames u16, rsv u16, max u32
CLIP_MAX_SIDE = 240
CLIP_PAL_COLORS = 16         # 4bpp
SEG_FRAMES = 64              # must match CLIP_SEG_FRAMES
DEFAULT_FPS = 10
SCALE_LADDER = (240, 200, 160, 128, 96)
DEFAULT_SCALE = 240          # "fill the round panel" is the default


# ----------------------------------------------------------------------
# ffmpeg discovery
# ----------------------------------------------------------------------

def find_ffmpeg():
    exe = shutil.which("ffmpeg")
    if exe:
        return exe, "system"
    try:
        import imageio_ffmpeg
        return imageio_ffmpeg.get_ffmpeg_exe(), "imageio-ffmpeg"
    except Exception:
        return None, None


def probe_video(ffmpeg, path):
    """Duration / size / fps from ffmpeg's stderr banner.

    Note: ffmpeg exits non-zero on a probe-only run, and `subprocess.run` must
    NOT be given errors=... here (that keyword is Popen's own and expects an
    exception class, not an encoding error handler)."""
    cmd = [ffmpeg, "-hide_banner", "-i", path]
    proc = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    out = proc.stderr.decode("utf-8", "ignore")

    info = {"duration": 0.0, "w": 0, "h": 0, "fps": 0.0}
    m = re.search(r"Duration:\s*(\d+):(\d+):(\d+\.\d+)", out)
    if m:
        info["duration"] = (int(m.group(1)) * 3600 + int(m.group(2)) * 60 +
                            float(m.group(3)))
    m = re.search(r"Stream #\d+:\d+.*?Video:.*?(\d{2,5})x(\d{2,5})", out)
    if m:
        info["w"], info["h"] = int(m.group(1)), int(m.group(2))
    m = re.search(r"(\d+(?:\.\d+)?)\s*fps", out)
    if m:
        info["fps"] = float(m.group(1))
    if not info["w"] or not info["h"]:
        raise RuntimeError("no video stream: %s" % out.strip()[-200:])
    return info


# ----------------------------------------------------------------------
# Geometry / pixel format
# ----------------------------------------------------------------------

def fit_size(w, h, long_edge):
    """Fit into a long_edge box, preserving aspect, never upscaling."""
    if w <= 0 or h <= 0:
        return 2, 2
    r = min(1.0, long_edge / float(max(w, h)))
    fw, fh = int(round(w * r)), int(round(h * r))
    # even sides keep the 2x2 index blocks on a clean grid
    fw -= fw & 1
    fh -= fh & 1
    return max(2, fw), max(2, fh)


def quantize(im, colors=CLIP_PAL_COLORS):
    """RGB -> palette image. Median cut adapts to the frame's own colours,
    which is what makes 16 entries look reasonable."""
    return im.convert("RGB").quantize(colors=colors, method=Image.MEDIANCUT,
                                      dither=Image.FLOYDSTEINBERG)


def pack_4bpp(pal_img):
    """Palette image -> packed 4bpp bytes, TWO PIXELS PER BYTE, HIGH NIBBLE
    FIRST (LVGL's I4 layout). Row stride is w/2 because w is always even."""
    try:
        import numpy as np
        a = np.asarray(pal_img, dtype=np.uint8)
        h, w = a.shape
        a = a & 0x0F
        packed = (a[:, 0::2] << 4) | a[:, 1::2]
        return packed.astype(np.uint8, copy=False).tobytes()
    except ImportError:
        raw = pal_img.tobytes()
        h, w = pal_img.size[1], pal_img.size[0]
        out = bytearray(h * (w // 2))
        off = 0
        for y in range(h):
            row = raw[y * w:(y + 1) * w]
            for x in range(0, w, 2):
                out[off] = ((row[x] & 0x0F) << 4) | (row[x + 1] & 0x0F)
                off += 1
        return bytes(out)


def palette_rgba(pal_img):
    """16 RGBA entries from the image's palette."""
    pal = pal_img.getpalette() or []
    entries = []
    for i in range(CLIP_PAL_COLORS):
        base = i * 3
        if base + 2 < len(pal):
            entries.append((pal[base], pal[base + 1], pal[base + 2], 255))
        else:
            entries.append((0, 0, 0, 255))
    return b"".join(struct.pack("<BBBB", *c) for c in entries)


# ----------------------------------------------------------------------
# Frame extraction
# ----------------------------------------------------------------------

def iter_frames(ffmpeg, path, fps, w, h, start=None, end=None):
    """Yield RGB frames at `fps`, scaled to w x h by ffmpeg.

    -an drops audio: no speaker on the device and no audio in the output.
    """
    cmd = [ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin"]
    if start is not None:
        cmd += ["-ss", "%.3f" % start]
    if end is not None:
        cmd += ["-to", "%.3f" % end]
    cmd += ["-i", path, "-an"]
    cmd += ["-vf", "fps=%d,scale=%d:%d:flags=bilinear" % (fps, w, h),
            "-r", str(fps), "-f", "rawvideo", "-pix_fmt", "rgb24", "-"]

    nbytes = w * h * 3
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE,
                            bufsize=nbytes * 2)
    aborted = False
    try:
        while True:
            buf = proc.stdout.read(nbytes)
            if not buf or len(buf) < nbytes:
                break
            yield Image.frombytes("RGB", (w, h), buf)
    finally:
        if proc.poll() is None:
            # the consumer walked away -> stop ffmpeg instead of letting it
            # die on a broken pipe and spam stderr
            aborted = True
            try:
                proc.kill()
            except Exception:
                pass
        try:
            proc.stdout.close()
        except Exception:
            pass
        err = proc.stderr.read() if proc.stderr else b""
        proc.wait()
        if not aborted and proc.returncode not in (0, 1):
            raise RuntimeError("ffmpeg failed: %s"
                               % err.decode("utf-8", "ignore").strip()[:400])


# ----------------------------------------------------------------------
# Package writer
# ----------------------------------------------------------------------

def write_clip(ffmpeg, src, clip_dir, fps, scale_px, rotate, start, end):
    """Encode one clip into clip_dir. Returns (frames, w, h) plus paths."""
    probe = probe_video(ffmpeg, src)
    # rotation swaps which source side becomes the long edge
    if rotate in (90, 270):
        sw, sh = probe["h"], probe["w"]
    else:
        sw, sh = probe["w"], probe["h"]
    fw, fh = fit_size(sw, sh, scale_px)

    os.makedirs(clip_dir, exist_ok=True)
    # stale segments from a previous run at a different length would be
    # picked up by index.bin otherwise
    for fn in os.listdir(clip_dir):
        if fn.startswith("seg_") or fn in ("index.bin", "meta.txt"):
            os.remove(os.path.join(clip_dir, fn))

    # Segment layout: [f0][pal0][f1][pal1]...[fn-1][paln-1]
    #
    # EVERY frame carries its OWN 16-colour palette. Sharing one palette per
    # segment is not an option: median-cut adapts to each frame's colours, so
    # index 5 in frame 0 and index 5 in frame 30 mean completely different
    # colours. One shared palette painted 63 of every 64 frames with the wrong
    # colours -- the "everything is dark red" symptom.
    #
    # Cost: 64 B of palette per frame on top of w*h/2 pixels (~0.4% at 240x134),
    # which is nothing next to correctness.
    entries = []          # [offset, bytes, frames]
    buf = []              # packed frames of the current segment
    nframes = 0

    def flush_segment():
        """Write the pending segment and append it to `entries`."""
        nonlocal buf
        if not buf:
            return
        payload = b"".join(buf)
        idx = len(entries)
        path = os.path.join(clip_dir, "seg_%04d.bin" % idx)
        with open(path, "wb") as f:
            f.write(payload)
        # real offsets are assigned after the segment count is known
        entries.append([0, len(payload), len(buf) // 2])
        buf = []

    for im in iter_frames(ffmpeg, src, fps, fw, fh, start, end):
        q = quantize(im)
        buf.append(pack_4bpp(q))
        buf.append(palette_rgba(q))        # palette stays glued to its frame
        nframes += 1
        if len(buf) // 2 >= SEG_FRAMES:
            flush_segment()
    flush_segment()

    if nframes == 0:
        raise RuntimeError("no frames decoded")
    assert sum(e[2] for e in entries) == nframes, "frame count mismatch"

    segs = len(entries)
    dur_ms = int(round(nframes * 1000.0 / fps))

    # index.bin: header + one entry per segment
    hdr = struct.pack("<4sBBBBHHHHHHI",
                      CLIP_MAGIC, CLIP_VERSION, fps, 0, 0,
                      fw, fh, nframes, SEG_FRAMES, segs, 0, dur_ms)
    if len(hdr) > CLIP_INDEX_HDR:
        raise ValueError("index header %d > %d" % (len(hdr), CLIP_INDEX_HDR))
    hdr += b"\x00" * (CLIP_INDEX_HDR - len(hdr))
    assert len(hdr) == CLIP_INDEX_HDR

    # Segment 0 starts right after the index (header + segs * 16 B); this is
    # only knowable now, which is why offsets were left as placeholders.
    base = CLIP_INDEX_HDR + segs * CLIP_ENT_SIZE
    off = base
    for e in entries:
        e[0] = off
        off += e[1]
    total_bytes = off - base

    with open(os.path.join(clip_dir, "index.bin"), "wb") as f:
        f.write(hdr)
        for e_off, e_byt, e_frm in entries:
            f.write(struct.pack("<IIHHI", e_off, e_byt, e_frm, 0,
                                e_byt // max(1, e_frm)))

    with open(os.path.join(clip_dir, "meta.txt"), "w") as f:
        f.write("%d %d %d %d %d %d %d\n"
                % (fps, fw, fh, nframes, SEG_FRAMES, segs, dur_ms))

    return nframes, fw, fh, segs, dur_ms, total_bytes


# ----------------------------------------------------------------------
# Per-video job
# ----------------------------------------------------------------------

# Characters that FAT32/exFAT reject in a file or folder name. A colon is the
# common one (Windows drive syntax), and it is exactly what a title like
# "cyberpunk:edgerunners2.mp4" contains: Linux happily creates such a folder,
# the copy onto the card fails or gets renamed, and the device then looks for a
# name that does not exist -> NO CLIP.
_FS_BAD = ':\\/*?"<>|'


def safe_name(name):
    """Replace characters the card's filesystem cannot store.

    Keep it deterministic and readable: ':' -> '_' matches what a user would
    type anyway, and the device derives the folder name from the file name with
    the same rule (see _sanitize_name() in cos_video_player.c)."""
    out = []
    for ch in name:
        if ch in _FS_BAD or ord(ch) < 32:
            out.append("_")
        else:
            out.append(ch)
    # trailing dots/spaces are silently stripped by FAT and would desync the
    # name the device reconstructs
    s = "".join(out).rstrip(" .")
    return s or "clip"


def process_one(rel, src, out_root, fps, scale, rotate, start, end, dry_run):
    name = safe_name(os.path.splitext(os.path.basename(rel))[0])
    clip_dir = os.path.join(out_root, ".clip", name)
    # keep folder structure for organisation, but the video itself is NOT
    # copied: only the .clip package lands on the card
    del rel

    ffmpeg, _kind = find_ffmpeg()
    if not ffmpeg:
        return ("failed", "no ffmpeg (pip install imageio-ffmpeg)", 0)

    if dry_run:
        try:
            probe = probe_video(ffmpeg, src)
            if rotate in (90, 270):
                sw, sh = probe["h"], probe["w"]
            else:
                sw, sh = probe["w"], probe["h"]
            fw, fh = fit_size(sw, sh, scale)
            span = probe["duration"]
            if start is not None or end is not None:
                span = max(0.0, (end if end is not None else probe["duration"])
                           - (start or 0.0))
            n = int(span * fps)
            per = fw * fh // 2 + CLIP_PAL_COLORS * 4
            return ("dry-run", "%dx%d, %d frames, %.1fs -> %.2f MB"
                    % (fw, fh, n, span, n * per / 1e6), n)
        except Exception as e:                       # noqa: BLE001
            return ("failed", str(e), 0)

    try:
        n, w, h, segs, dur, nbytes = write_clip(
            ffmpeg, src, clip_dir, fps, scale, rotate, start, end)
    except Exception as e:                           # noqa: BLE001
        return ("failed", str(e), 0)

    return ("ok", "%dx%d @%dfps, %d frames in %d segs, %.1fs, %.2f MB"
            % (w, h, fps, n, segs, dur / 1000.0, nbytes / 1e6), n)


# ----------------------------------------------------------------------
# CLI
# ----------------------------------------------------------------------

def collect_videos(root):
    if os.path.isfile(root):
        return [(os.path.basename(root), root)]
    found = []
    for dirpath, _dn, filenames in os.walk(root):
        for fn in sorted(filenames):
            if fn.lower().endswith(EXTS):
                full = os.path.join(dirpath, fn)
                found.append((os.path.relpath(full, root), full))
    return found


def main():
    ap = argparse.ArgumentParser(
        description="Pre-encode videos for the Canto Mk.6 Video app "
                    "(10 fps, 4bpp palette frames, streamed segments).")
    ap.add_argument("-i", "--input", required=True,
                    help="input file or directory (scanned recursively)")
    ap.add_argument("-o", "--output", required=True,
                    help="output directory; a videos/ folder is created inside")
    ap.add_argument("--fps", type=int, default=DEFAULT_FPS,
                    help="frames per second to keep (default %d)" % DEFAULT_FPS)
    ap.add_argument("--scale", type=int, default=DEFAULT_SCALE,
                    help="long edge in px, one of %s (default %d)"
                         % (SCALE_LADDER, DEFAULT_SCALE))
    ap.add_argument("--rotate", type=int, default=0, choices=(0, 90, 180, 270),
                    help="rotation before encoding (90/270 for portrait clips)")
    ap.add_argument("--start", type=float, default=None, help="start seconds")
    ap.add_argument("--end", type=float, default=None, help="end seconds")
    ap.add_argument("--jobs", type=int, default=0,
                    help="parallel workers (default: CPU count)")
    ap.add_argument("--dry-run", action="store_true",
                    help="report sizes only, write nothing")
    ap.add_argument("--clean", action="store_true",
                    help="delete the output videos/ folder first")
    args = ap.parse_args()

    ffmpeg, kind = find_ffmpeg()
    if not ffmpeg:
        print("ERROR: ffmpeg not found. Either:\n"
              "  pip install imageio-ffmpeg\n"
              "  sudo apt install ffmpeg", file=sys.stderr)
        return 2
    if not os.path.exists(args.input):
        print("ERROR: input not found: %s" % args.input, file=sys.stderr)
        return 1
    if args.scale not in SCALE_LADDER:
        print("ERROR: --scale must be one of %s" % (SCALE_LADDER,),
              file=sys.stderr)
        return 2
    if args.fps < 1 or args.fps > 30:
        print("ERROR: --fps must be 1..30 (10 is what the panel is tuned for)",
              file=sys.stderr)
        return 2

    items = collect_videos(args.input)
    if not items:
        print("No supported videos found under %s" % args.input)
        return 0

    out_root = os.path.join(args.output, "videos")
    if args.clean and os.path.isdir(out_root):
        shutil.rmtree(out_root)
    if not args.dry_run:
        os.makedirs(out_root, exist_ok=True)

    print("ffmpeg: %s (%s)" % (ffmpeg, kind))
    print("output: %s%s" % (out_root, "  [dry-run]" if args.dry_run else ""))

    jobs = args.jobs if args.jobs > 0 else mp.cpu_count()
    tasks = [(rel, full, out_root, args.fps, args.scale, args.rotate,
              args.start, args.end, args.dry_run) for rel, full in items]
    if jobs > 1 and len(tasks) > 1:
        with mp.Pool(processes=jobs) as pool:
            results = pool.starmap(process_one, tasks)
    else:
        results = [process_one(*t) for t in tasks]

    n_ok = n_fail = 0
    total = 0
    summary = []
    for (rel, _full), (status, detail, frames) in zip(items, results):
        if status in ("ok", "dry-run"):
            n_ok += 1
        else:
            n_fail += 1
        print("[%s] %s  (%s)" % (status, rel, detail))
        summary.append({"file": rel, "status": status, "detail": detail,
                        "frames": frames})

    for dirpath, _dn, filenames in os.walk(os.path.join(out_root, ".clip")):
        for fn in filenames:
            total += os.path.getsize(os.path.join(dirpath, fn))

    print("----")
    print("ok: %d   failed: %d   total: %d" % (n_ok, n_fail, len(items)))
    if total and not args.dry_run:
        print("card payload: %.2f MB (segments + palette, no audio, no source)"
              % (total / 1e6))
        with open(os.path.join(out_root, "manifest.json"), "w") as f:
            json.dump({"fps": args.fps, "scale": args.scale,
                       "seg_frames": SEG_FRAMES, "clips": summary}, f, indent=2)
        print("copy %s onto /sdcard/videos/ on the card" % out_root)
    return 0 if n_fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
