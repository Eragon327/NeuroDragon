"""EXP-0260: prove the PrevWorld mesh-offset compensation is in the release build.

Two independent checks, both deterministic:

1. Preprocessor nesting in `src/neurodragon/probe/PrevWorldProbe.cpp`: the compensation
   call and its helpers must sit at `#ifdef` depth 0, i.e. outside the TEST-only block.
   A fix that only exists in a TEST build would show depth > 0.
2. Marker strings in each built DLL: `pivots=`/`unmapped=` are the release-path counters of
   the same edit, while `turnPose:` / `prevworld offset: applied` / `turnPalette:` are
   TEST-only recorder lines. The release build must have the first pair and no TEST line.

Usage:
  python scripts/analysis/fg_release_markers.py --test <dll> --release <dll> [--json <out>]
"""
import argparse
import hashlib
import json
import re
from pathlib import Path

SOURCE = Path("src/neurodragon/probe/PrevWorldProbe.cpp")

# Release-path identifiers of this change, and TEST-only ones that must not leak into it.
RELEASE = ("pivots=", "unmapped=")
TEST_ONLY = ("turnPose:", "turnPalette:", "prevworld offset: applied")

# Every one of these must be compiled outside `#ifdef TEST`.
RELEASE_CODE = ("bool compensateOffset(", "bool rigidTranslation(", "bool pivotOn()",
                "compensateOffset(w, saved, m)")

DIRECTIVE = re.compile(r"^\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b")


def depths(path):
    """Map each line number to the preprocessor depth it is compiled at (0 = release)."""
    out, stack = {}, []
    for number, line in enumerate(path.read_text(encoding="utf8").splitlines(), 1):
        match = DIRECTIVE.match(line)
        if match:
            kind = match.group(1)
            if kind in ("ifdef", "ifndef", "if"):
                stack.append(line.strip())
                continue
            if kind == "endif":
                if stack:
                    stack.pop()
                continue
            # elif/else: the depth at this line is the enclosing depth
            out[number] = len(stack) - 1
            continue
        out[number] = len(stack)
    return out


def source_check():
    depth = depths(SOURCE)
    lines = SOURCE.read_text(encoding="utf8").splitlines()
    result = {}
    for name in RELEASE_CODE:
        hits = [(n, depth.get(n, -1)) for n, line in enumerate(lines, 1) if name in line]
        result[name] = [{"line": n, "depth": d} for n, d in hits]
    return result


def dll_check(path):
    data = Path(path).read_bytes()
    return {
        "path": str(path),
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "release_markers": {m: data.count(m.encode()) for m in RELEASE},
        "test_markers": {m: data.count(m.encode()) for m in TEST_ONLY},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--test", required=True)
    parser.add_argument("--release", required=True)
    parser.add_argument("--json")
    args = parser.parse_args()

    report = {"source": source_check(), "builds": {}}
    failures = []
    for name, path in (("test", args.test), ("release", args.release)):
        found = dll_check(path)
        report["builds"][name] = found
        if name == "release":
            for marker, count in found["release_markers"].items():
                if count == 0:
                    failures.append(f"release DLL lacks {marker!r}")
            for marker, count in found["test_markers"].items():
                if count != 0:
                    failures.append(f"release DLL still contains TEST marker {marker!r}")
        else:
            for marker, count in found["test_markers"].items():
                if count == 0:
                    failures.append(f"TEST DLL lacks its marker {marker!r}")
    for name, hits in report["source"].items():
        if not hits:
            failures.append(f"source no longer contains {name!r}")
        for hit in hits:
            if hit["depth"] != 0:
                failures.append(f"{name!r} at line {hit['line']} is inside #ifdef depth {hit['depth']}")

    report["failures"] = failures
    print(json.dumps(report, indent=2, ensure_ascii=False))
    if args.json:
        Path(args.json).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf8")
    raise SystemExit(1 if failures else 0)


if __name__ == "__main__":
    main()
