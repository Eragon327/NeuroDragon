"""Structural checks for the FG sync/latency switches as a release product surface.

Answers one question: does the release build carry the new switch group - both
capability states the panel distinguishes, the sync readback, and the labels - while the
TEST-only instruments stay out of it? Writes the raw result; nothing here is a summary.
"""
import json
import re
import subprocess
import sys

ROOT = "D:/Documents/NeuroDragon/main"
DLL = f"{ROOT}/bin/NeuroDragon/NeuroDragon.dll"

lines = []


def say(text=""):
    lines.append(text)


def scan(blob, needle):
    return blob.count(needle.encode("utf-8")) if isinstance(needle, str) else blob.count(needle)


with open(DLL, "rb") as f:
    dll = f.read()

sha = subprocess.run(["sha256sum", DLL], capture_output=True, text=True).stdout.split()[0]
say(f"artifact  bin/NeuroDragon/NeuroDragon.dll")
say(f"size      {len(dll)} bytes")
say(f"sha256    {sha}")
say()

# Every key the panel passes to _tr() is a literal in the module, so the product surface
# is checkable from the bytes without running the game. Counts above 1 are prefix hits
# (ui.fg.reflex is a prefix of ui.fg.reflexOff/reflexLow/reflexBoost), not duplicates.
WANT = [
    "ui.fg.syncSection", "ui.fg.reflexNeeded", "ui.fg.syncOnlyWithFg",
    "ui.fg.reflexOff", "ui.fg.reflexLow", "ui.fg.reflexBoost",
    "ui.fg.followVsync",
    "ui.fg.supportPending", "ui.fg.vsyncUnsupported", "ui.fg.reflexUnsupported",
    "ui.fg.present", "ui.fg.presentSynced", "ui.fg.presentUnsynced", "ui.fg.presentIdle",
    "ui.fg.unapplied",
]
say("[1] release build must carry the switch group")
for key in WANT:
    say(f"    {key:26} {scan(dll, key)}")
say("    (ui.fg.present counts 4: the row plus presentSynced/Unsynced/Idle)")
say("    gone: reflexWithoutFg  " f"{scan(dll, 'ui.fg.reflexWithoutFg')}   (expected 0: not a second switch)")
say("    gone: ui.fg.latencyOn / latencyOff  "
    f"{scan(dll, 'ui.fg.latencyOn')} / {scan(dll, 'ui.fg.latencyOff')}   (expected 0: the read-back names the mode)")
say("    gone: ui.fg.syncTip  "
    f"{scan(dll, 'ui.fg.syncTip')}   (expected 0: each greyed control's ! carries its own reason)")

say()
say("[2] release-only marker (release marker present, TEST markers absent)")
for key in ["pivots=", "unmapped="]:
    say(f"    release marker {key:26} {scan(dll, key)}")
for key in ["turnPose:", "turnPalette:", "prevworld offset: applied", "commands.jsonl", "panel-script"]:
    say(f"    TEST marker    {key:26} {scan(dll, key)}")

say()
say("[3] panel reduction from EXP-0276 still holds")
say(f"    ui.diag.copyReport            {scan(dll, 'ui.diag.copyReport')}   (expected 1: read-only report stays)")
say(f"    ui.diag.motionTest            {scan(dll, 'ui.diag.motionTest')}   (expected 0: moved behind TEST)")
say(f"    ui.diag.stop                  {scan(dll, 'ui.diag.stop')}   (expected 0)")
say(f"    ui.diag.original              {scan(dll, 'ui.diag.original')}   (expected 0)")
say(f"    ui.fg.sanitize                {scan(dll, 'ui.fg.sanitize')}   "
    "(expected 2: the S_OK sanitize switch stays, plus its sanitizeTip label)")

say()
say("[4] language: same key set in both files, and the packaged copy matches the source")
zh = json.load(open(f"{ROOT}/src/lang/zh_CN.json", encoding="utf-8"))
en = json.load(open(f"{ROOT}/src/lang/en_US.json", encoding="utf-8"))


def keys(o, p=""):
    out = set()
    if isinstance(o, dict):
        for k, v in o.items():
            out |= keys(v, f"{p}.{k}")
    else:
        out.add(p)
    return out


kz, ke = keys(zh), keys(en)
say(f"    zh keys {len(kz)}  en keys {len(ke)}  only-zh {sorted(kz - ke)}  only-en {sorted(ke - kz)}")
for name in ("zh_CN.json", "en_US.json"):
    a = open(f"{ROOT}/src/lang/{name}", "rb").read()
    b = open(f"{ROOT}/bin/NeuroDragon/lang/{name}", "rb").read()
    say(f"    packaged {name:12} {'identical' if a == b else 'DIFFERS'} ({len(b)} bytes)")

say()
say("[5] glyph catalogue covers every character the Chinese text needs")
glyphs = re.search(r'kUiGlyphs\[\] = "(.*?)";', open(f"{ROOT}/src/neurodragon/ui/Glyphs.h", encoding="utf-8").read(), re.S).group(1)
have = set(glyphs)
need = set()
for value in [zh]:
    def walk(o):
        if isinstance(o, dict):
            for v in o.values():
                walk(v)
        elif isinstance(o, str):
            need.update(c for c in o
                        if ord(c) > 0x2000
                        and not (0x3000 <= ord(c) <= 0x303f)
                        and not (0xff00 <= ord(c) <= 0xffef))
    walk(value)
missing = sorted(need - have)
say(f"    needed {len(need)}  catalogue {len(have)}  missing {len(missing)} {missing}")

out = "\n".join(lines) + "\n"
path = sys.argv[1]
with open(path, "w", encoding="utf-8", newline="\n") as f:
    f.write(out)
print(out)
