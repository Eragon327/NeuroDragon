#!/usr/bin/env python3
"""EXP-0312: compare the A/B screenshot probe's flip and present captures.

The probe (TEST-only) writes, per armed frame N of arm K:

    a<K>_f<N>_final.png     the engine's finished frame, copied inside the submission
    a<K>_f<N>_p<i>.png      the back buffer at the i-th native Present of that frame

With DLSS-G on, one real frame presents several frames (presented=4 at 4x), so one
of the presents is the engine's real frame and the others are generated. The probe
does not label them; these files do:

  * final == p of the SAME (arm, frame) -> the engine copy is the frame being
    presented, and that present is the real frame; the product capture can use the
    copy and never has to guess;
  * final == p of the PREVIOUS frame    -> the copy is one frame late (queue order or
    frame labelling wrong);
  * final differs from every p          -> the copy did not cover the UI composite
    (wrong display resource, or a later submission draws it) - check the [fg]
    finalshot record lines before changing anything.

Usage:
    python scripts/analysis/ab_compare.py --dir <instance>/screenshots/ab
    python scripts/analysis/ab_compare.py --dir ... --out docs/agent/evidence/...
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

import numpy as np
from PIL import Image

FINAL = re.compile(r"^a(\d+)_f(\d+)_final\.png$")
PRESENT = re.compile(r"^a(\d+)_f(\d+)_p(\d+)\.png$")

Key = tuple[int, int]  # (arm, frame)


def load(path: Path) -> np.ndarray:
    with Image.open(path) as image:
        return np.asarray(image.convert("RGB"), dtype=np.int16)


def metrics(a: np.ndarray, b: np.ndarray) -> dict:
    diff = np.abs(a - b)
    return {
        "exact": bool(np.array_equal(a, b)),
        "mean": float(diff.mean()),
        "max": int(diff.max()),
        "over3": float((diff > 3).any(axis=2).mean() * 100.0),
        "shape": a.shape[:2] == b.shape[:2],
    }


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--dir", required=True, type=Path, help="the ab/ folder the probe wrote")
    parser.add_argument("--out", type=Path, help="also write this text file")
    args = parser.parse_args()

    if not args.dir.is_dir():
        print(f"no such directory: {args.dir}", file=sys.stderr)
        return 1

    flips: dict[Key, Path] = {}
    presents: dict[Key, dict[int, Path]] = {}
    for path in sorted(args.dir.iterdir()):
        if match := FINAL.match(path.name):
            flips[(int(match.group(1)), int(match.group(2)))] = path
        elif match := PRESENT.match(path.name):
            key = (int(match.group(1)), int(match.group(2)))
            presents.setdefault(key, {})[int(match.group(3))] = path

    if not flips:
        print(f"no a*_f*_final.png in {args.dir} - was F7 pressed in a world?", file=sys.stderr)
        return 1

    lines: list[str] = [f"ab dir: {args.dir}"]
    arms = sorted({arm for arm, _ in flips})
    for arm in arms:
        frames = sorted(frame for a, frame in flips if a == arm)
        counts = ", ".join(f"f{frame}:{len(presents.get((arm, frame), {}))}" for frame in frames)
        lines.append(f"arm {arm}: frames {{{counts}}} (p<n> = present captures per frame)")
    lines.append("")

    cache: dict[Path, np.ndarray] = {}

    def image(path: Path) -> np.ndarray:
        if path not in cache:
            cache[path] = load(path)
        return cache[path]

    # 1) Which present (if any) matches the flip capture: this frame or the previous.
    matches: dict[Key, tuple[str, int] | None] = {}
    for key in sorted(flips):
        arm, frame = key
        a = image(flips[key])
        hit: tuple[str, int] | None = None
        for label, candidate in (("same", key), ("prev", (arm, frame - 1))):
            for index, path in sorted(presents.get(candidate, {}).items()):
                if metrics(a, image(path))["exact"]:
                    hit = (label, index)
                    break
            if hit:
                break
        matches[key] = hit
        if hit:
            lines.append(
                f"A a{arm}_f{frame} == p{hit[1]} of {hit[0]}-frame "
                f"(arm{arm}_f{frame if hit[0] == 'same' else frame - 1})"
            )
        else:
            best: tuple[Key, int, dict] | None = None
            for candidate in (key, (arm, frame - 1)):
                for index, path in sorted(presents.get(candidate, {}).items()):
                    m = metrics(a, image(path))
                    if best is None or m["mean"] < best[2]["mean"]:
                        best = (candidate, index, m)
            lines.append(
                f"A a{arm}_f{frame} == NONE"
                + (
                    f" (closest arm{best[0][0]}_f{best[0][1]}_p{best[1]} "
                    f"mean={best[2]['mean']:.2f} over3={best[2]['over3']:.1f}%)"
                    if best
                    else " (no present captures)"
                )
            )

    lines.append("")

    # 2) The two candidate readings, spelled out per arm.
    for arm in arms:
        same = [f for (a, f), m in sorted(matches.items()) if a == arm and m and m[0] == "same"]
        prev = [f for (a, f), m in sorted(matches.items()) if a == arm and m and m[0] == "prev"]
        none = [f for (a, f), m in sorted(matches.items()) if a == arm and m is None]
        lines.append(
            f"arm {arm}: flip==same-frame {same} | flip==previous-frame {prev} | no match {none}"
        )

    lines.append("")

    # 3) Present distinctness inside one frame (moving camera => real != generated).
    for key in sorted(presents):
        indexes = sorted(presents[key])
        if len(indexes) < 2:
            continue
        base = image(presents[key][indexes[0]])
        parts = []
        for index in indexes[1:]:
            m = metrics(base, image(presents[key][index]))
            parts.append(f"p{indexes[0]} vs p{index}: mean={m['mean']:.2f} over3={m['over3']:.1f}%")
        lines.append(f"arm{key[0]}_f{key[1]} presents: " + " | ".join(parts))

    lines.append("")
    lines.append(
        "reading: final == p of the same frame -> the engine copy is the real frame and "
        "that present is the one the player sees; the product capture can use the copy. "
        "final == p of the previous frame -> the copy is one frame late. NONE -> the copy "
        "did not cover the UI composite; read the [fg] finalshot lines before changing it."
    )

    text = "\n".join(lines)
    print(text)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text + "\n", encoding="utf-8")
        print(f"\nwrote {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
