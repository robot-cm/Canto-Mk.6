#!/usr/bin/env python3
"""
Seed the simulator SD card (``<sim_fs>/sdcard``) from ``examples-sdcard/``.

Usage:
    cos_seed_sdcard.py <sim_fs_root>

Layout parity with a real Canto Mk.6 SD card:
    album/, apps/ (packed by the build), calendar/, ecdict/, flash/,
    history/..., prof_monitor/, relic/, texthub/, theme/icons/,
    videos/, watchface/

The ``apps/`` directory is intentionally skipped: the simulator CMake build
packs fresh ``.eapk`` packages into ``<sim_fs>/sdcard/apps`` and staging the
committed sample packages here could overwrite them with stale copies.

Idempotent: only files whose content differs are rewritten.
"""
import os
import shutil
import sys

SKIP_TOP_DIRS = {"apps"}


def _same_content(a, b):
    try:
        if os.path.getsize(a) != os.path.getsize(b):
            return False
        with open(a, "rb") as fa, open(b, "rb") as fb:
            while True:
                ca = fa.read(65536)
                cb = fb.read(65536)
                if ca != cb:
                    return False
                if not ca:
                    return True
    except OSError:
        return False


def main():
    if len(sys.argv) < 2:
        print("usage: cos_seed_sdcard.py <sim_fs_root>")
        return 1

    sim_fs = sys.argv[1]
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    src_root = os.path.join(repo_root, "examples-sdcard")
    dst_root = os.path.join(sim_fs, "sdcard")

    if not os.path.isdir(src_root):
        print("[sdcard] examples-sdcard not found: %s" % src_root)
        return 0

    copied = 0
    total = 0
    for dirpath, dirnames, filenames in os.walk(src_root):
        rel = os.path.relpath(dirpath, src_root)
        parts = [] if rel == "." else rel.split(os.sep)

        # Skip top-level apps/ (packed fresh by the simulator build)
        if parts and parts[0] in SKIP_TOP_DIRS:
            dirnames[:] = []
            continue
        if not parts:
            dirnames[:] = [d for d in dirnames if d not in SKIP_TOP_DIRS]

        dst_dir = os.path.join(dst_root, *parts) if parts else dst_root
        os.makedirs(dst_dir, exist_ok=True)

        for fn in filenames:
            src = os.path.join(dirpath, fn)
            dst = os.path.join(dst_dir, fn)
            total += 1
            if os.path.exists(dst) and _same_content(src, dst):
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(src, dst)
            copied += 1

    print("[sdcard] seeded %d/%d file(s) from examples-sdcard -> %s"
          % (copied, total, dst_root))
    return 0


if __name__ == "__main__":
    sys.exit(main())
