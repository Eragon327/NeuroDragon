"""D1's structural half: the release build ships a read-only diagnostics page and the TEST
harness lives only in the TEST build.

Both builds come from one source tree; `bin/` holds one at a time, so the two artifacts are
copied aside and handed to this script by path. Nothing here runs the game.

    python scripts/analysis/check-panel-builds.py <release.dll> <test.dll> <out.log>
"""
import hashlib
import sys

# key -> expected (in release, in TEST); None = not checked
KEYS = {
    # the one instrument a player may keep: a read-only summary
    "ui.diag.copyReport": (1, 1),
    # the timed motion-vector comparison and the developer capture
    "ui.diag.motionTest": (0, 1),
    "ui.diag.stop": (0, 1),
    "ui.diag.developer": (0, 1),
    "Capture FG frame pair": (0, 1),
    "Record 10 s": (0, 1),
    # the FG page's player-facing surface exists in both
    "ui.fg.lowLatency": (1, 1),
    "ui.fg.vsync": (2, 2),  # the row plus the vsyncUnsupported label
    "ui.fg.syncSection": (1, 1),
    # TEST-only instrumentation that must never reach a player. `commands.jsonl` and
    # `panel-script` were checked as markers in an earlier scan and are absent from BOTH
    # builds (0/0), so they are dropped here: a marker nobody carries proves nothing.
    "turnPose:": (0, 1),
    "turnPalette:": (0, 1),
    "prevworld offset: applied": (0, 1),
}


def scan(blob, needle):
    return blob.count(needle.encode("utf-8"))


def main(release_path, test_path, out_path):
    lines = []
    ok = True
    for label, path, column in (("release", release_path, 0), ("TEST", test_path, 1)):
        blob = open(path, "rb").read()
        lines.append(f"{label:8} {path}")
        lines.append(f"{'':8} size {len(blob)} bytes  sha256 {hashlib.sha256(blob).hexdigest()}")
        for key, expect in KEYS.items():
            got = scan(blob, key)
            want = expect[column]
            verdict = "ok" if got == want else "MISMATCH"
            if got != want:
                ok = False
            lines.append(f"{'':8} {key:26} {got}  (expected {want})  {verdict}")
        lines.append("")
    lines.append("result: " + ("both builds carry the intended split" if ok else "MISMATCH - see above"))
    text = "\n".join(lines) + "\n"
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print(text)
    return 0 if ok else 1


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    sys.exit(main(sys.argv[1], sys.argv[2], sys.argv[3]))
