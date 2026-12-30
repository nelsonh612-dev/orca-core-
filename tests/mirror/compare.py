#!/usr/bin/env python3
"""The mirror: Orca's pictures (orca_homebrew --mirror) against Dolphin's frame dumps
(run_dolphin.sh), program by program.

For each picture Orca showed, the Dolphin frame that looks most like it (the two runs do
not keep the same time, so every Dolphin frame is a candidate). A picture with no close
Dolphin frame is a difference to look at. For each program, the picture that matched worst
is saved side by side: Orca on the left, Dolphin on the right, then where they differ.

Usage: compare.py ORCA_DIR DOLPHIN_DIR OUT_DIR
"""
import glob
import os
import sys

import numpy as np
from PIL import Image, ImageDraw

TOL = 24  # a pixel differs when a channel differs by more than this


def load(path, size=None):
    im = Image.open(path).convert("RGB")
    if size is not None and im.size != size:
        im = im.resize(size, Image.BILINEAR)
    return np.asarray(im, dtype=np.int16)


def bad_fraction(a, b):
    return float((np.abs(a - b).max(axis=2) > TOL).mean())


def main():
    orca_dir, dolphin_dir, out = sys.argv[1:4]
    os.makedirs(out, exist_ok=True)
    pictures = {}
    for p in sorted(glob.glob(os.path.join(orca_dir, "*.ppm"))):
        base = os.path.basename(p)[: -len(".ppm")]
        name, mode, field = base.rsplit(".", 2)
        pictures.setdefault((name, mode), []).append((int(field), p))
    rows = []
    for (name, mode), pics in sorted(pictures.items()):
        frames = sorted(glob.glob(os.path.join(dolphin_dir, name, "*.png")))
        if not frames:
            rows.append((name, mode, len(pics), None, "no Dolphin frames"))
            continue
        w, h = Image.open(pics[0][1]).size
        small = (max(1, w // 4), max(1, h // 4))
        # the last frame can be cut short (Dolphin stopped by the time limit while writing it)
        good, dsmall = [], []
        for f in frames:
            try:
                dsmall.append(load(f, small))
                good.append(f)
            except Exception:
                pass
        frames = good
        if not frames:
            rows.append((name, mode, len(pics), None, "no Dolphin frames"))
            continue
        worst = None
        for field, p in pics:
            o_small = load(p, small)
            scores = [bad_fraction(o_small, d) for d in dsmall]
            k = int(np.argmin(scores))
            o = load(p)
            d = load(frames[k], (w, h))
            frac = bad_fraction(o, d)
            if worst is None or frac > worst[0]:
                worst = (frac, field, p, frames[k], o, d)
        frac, field, p, f, o, d = worst
        verdict = "same" if frac <= 0.02 else "close" if frac <= 0.10 else "DIFFERENT"
        rows.append((name, mode, len(pics), frac, verdict))
        # side by side: Orca | Dolphin | differences (red where a pixel differs)
        diff = (np.abs(o - d).max(axis=2) > TOL)
        dimg = (o // 3).astype(np.uint8)
        dimg[diff] = [255, 0, 0]
        canvas = Image.new("RGB", (w * 3 + 20, h + 24), (24, 24, 24))
        canvas.paste(Image.fromarray(o.astype(np.uint8)), (0, 24))
        canvas.paste(Image.fromarray(d.astype(np.uint8)), (w + 10, 24))
        canvas.paste(Image.fromarray(dimg), (2 * w + 20, 24))
        draw = ImageDraw.Draw(canvas)
        draw.text((4, 4), f"Orca ({mode}) field {field}", fill=(255, 255, 0))
        dw, dh = Image.open(f).size
        draw.text((w + 14, 4), f"Dolphin {os.path.basename(f)} ({dw}x{dh}, Orca {w}x{h})", fill=(255, 255, 0))
        draw.text((2 * w + 24, 4), f"differs: {frac * 100:.1f} % of pixels", fill=(255, 80, 80))
        canvas.save(os.path.join(out, f"{name}.{mode}.png"))
    with open(os.path.join(out, "report.md"), "w") as r:
        r.write("| program | Orca mode | pictures | worst match: pixels that differ | verdict |\n|---|---|---|---|---|\n")
        for name, mode, n, frac, verdict in rows:
            pct = "-" if frac is None else f"{frac * 100:.1f} %"
            r.write(f"| {name} | {mode} | {n} | {pct} | {verdict} |\n")
    for name, mode, n, frac, verdict in rows:
        pct = "-" if frac is None else f"{frac * 100:5.1f} %"
        print(f"{verdict:10s} {pct:>8s}  {name} ({mode}, {n} pictures)")
    counts = {}
    for row in rows:
        counts[row[4]] = counts.get(row[4], 0) + 1
    print("==", ", ".join(f"{v} {k}" for k, v in sorted(counts.items())))


if __name__ == "__main__":
    main()
