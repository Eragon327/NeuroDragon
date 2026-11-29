"""EXP-0260: replay the EXP-0259 pivot guard offline over the archived recordings.

The A/B of EXP-0259 ran one build whose guard was a set of model-shape magic
numbers. Before promoting the compensation into the release path the guard has
to be turned into a structural check, and the only evidence that the structural
check selects the same draws is the recorded log: every near-field insert of the
run carries turnPose (matrices handed over / sent) and turnPalette (both bone
spans), so the guard and the compensation can both be recomputed per draw and
compared with what the build actually did.

Usage:
  python scripts/analysis/fg_cart_guard.py docs/agent/evidence/EXP-0259
"""
import sys
import re
from pathlib import Path

import numpy as np

POSE = re.compile(r"turnPose: (.*)")
PAL = re.compile(r"turnPalette: (.*)")
BOUND_UNITS = 16.0  # model units (1/16 block) a rigid-body offset may reach
EPS = 1e-3


def fields(text):
    return dict(piece.split("=", 1) for piece in text.split())


def matrix(values):
    return np.fromstring(values, sep=",").reshape(4, 3)


def span(value):
    count, hexed = value.split(":")
    bone = np.frombuffer(bytes.fromhex(hexed), "<f4").reshape(-1, 4, 4)
    return int(count), bone


def rigid_translation(count, bone):
    """A pure-translation group with one horizontal offset, as the guard needs it.

    Returns (x, z) in model units, or None when the span is not that shape: every
    bone must be a translation (identity rotation), all of them must share X and
    Z (the parts of one rigid body sit at different heights), and the offset must
    stay inside the bound.
    """
    if count != len(bone) or not 1 <= count <= 8:
        return None
    if not np.isfinite(bone).all():
        return None
    if np.abs(bone[:, :3, :3] - np.eye(3)).max() > 1e-4:
        return None
    # The parts of a rigid body sit at different heights (Y) but share the one
    # horizontal offset; the half turn only mirrors X and Z, so Y is irrelevant.
    if np.abs(bone[:, 3, 0] - bone[0, 3, 0]).max() > EPS:
        return None
    if np.abs(bone[:, 3, 2] - bone[0, 3, 2]).max() > EPS:
        return None
    if abs(bone[0, 3, 0]) > BOUND_UNITS or abs(bone[0, 3, 2]) > BOUND_UNITS:
        return None
    return float(bone[0, 3, 0]), float(bone[0, 3, 2])


def magic(cur):
    """The guard EXP-0259 shipped, in model-shape terms: the known cart body.

    `cur` is the pose's 12 packed values reshaped to four rows, so row 1 column 1
    is the model's Y scale and row 3 column 1 its height.
    """
    return abs(cur[1][1] + 0.0625) < 1e-4 and abs(cur[3][1] - 0.1378) < 2e-3


def compensation(raw, pivot):
    """The translation that keeps the skinned mesh where it was after the flip.

    `raw` is the handed previous matrix as four rows (row 0 = X axis, row 2 = Z
    axis, row 3 = translation); the flip negates rows 0 and 2, so the offset the
    mesh lost is twice the bone offset projected on those two rows.
    """
    x, z = pivot
    out = np.zeros(3)
    for j in range(3):
        out[j] = 2.0 * (x * raw[0][j] + z * raw[2][j])
    return out


def main(root):
    log = next(Path(root).glob("*.log"))
    arms, arm = [], None
    for line in log.read_text(encoding="utf8", errors="replace").splitlines():
        if "recorder: armed" in line:
            arms.append({})
            arm = arms[-1]
            continue
        if "recorder: stop" in line:
            arm = None
            continue
        if arm is None:
            continue
        if "turnPose: " in line:
            d = fields(POSE.search(line).group(1))
            g = int(d["generation"])
            arm[g] = dict(
                cur=matrix(d["cur"]),
                raw=matrix(d["rawPrev"]),
                sent=matrix(d["sentPrev"]),
                step=np.fromstring(d["step"], sep=","),
                move=d["move"] == "true",
                turn=d["turn"] == "true",
                eye=np.fromstring(d["eye"], sep=","),
            )
        elif "turnPalette: " in line:
            d = fields(PAL.search(line).group(1))
            g = int(d["generation"])
            if g in arm:
                arm[g]["curSpan"] = span(d["curBones"])
                arm[g]["prevSpan"] = span(d["prevBones"])
    if len(arms) != 2:
        raise SystemExit(f"expected two recorder windows, got {len(arms)}")

    total = dict(draws=0, turn=0, magic=0, structural=0, applied=0)
    rows = []
    for index, arm in enumerate(arms):
        for g, rec in sorted(arm.items()):
            if "curSpan" not in rec:
                continue
            total["draws"] += 1
            cur = rec["cur"]
            old = magic(cur) and rigid_translation(*rec["curSpan"]) is not None and \
                rigid_translation(*rec["prevSpan"]) is not None
            pivot = rigid_translation(*rec["prevSpan"])
            new = pivot is not None and (
                rigid_translation(*rec["curSpan"]) is not None
            )
            if rec["turn"]:
                total["turn"] += 1
            total["magic"] += bool(old and rec["turn"] and rec["move"])
            total["structural"] += bool(new and rec["turn"] and rec["move"])
            actual = rec["sent"][3] - (rec["raw"][3] - rec["step"])
            predicted = compensation(rec["raw"], pivot) if pivot else np.zeros(3)
            rows.append(
                dict(
                    arm=index,
                    g=g,
                    turn=rec["turn"],
                    old=bool(old and rec["turn"] and rec["move"]),
                    new=bool(new and rec["turn"] and rec["move"]),
                    actual=actual,
                    predicted=predicted,
                )
            )
    applied = sum(
        1
        for line in log.read_text(encoding="utf8", errors="replace").splitlines()
        if "cartPivot: applied" in line
    )
    total["applied"] = applied
    print("draws with both spans", total["draws"], "half-turn", total["turn"])
    print("build applied", applied, "old guard", total["magic"], "structural guard", total["structural"])
    disagree = [r for r in rows if r["old"] != r["new"]]
    print("guard disagreements", len(disagree))
    for r in disagree[:5]:
        print(" ", r["arm"], r["g"], "turn", r["turn"], "old", r["old"], "new", r["new"],
              "actual", np.round(r["actual"], 5), "predicted", np.round(r["predicted"], 5))
    # Arm 0 ran with the switch off: the guard matched but nothing was added, so the log's
    # sentPrev equals raw - step there. Arm 1 ran with it on: every selected draw must then
    # carry exactly the predicted compensation.
    for index in range(len(arms)):
        selected = [r for r in rows if r["new"] and r["arm"] == index]
        off_switch = [r for r in selected if np.abs(r["actual"]).max() < 1e-6]
        matched = [r for r in selected
                   if np.abs(r["actual"] - r["predicted"]).max() <= 1e-4]
        print(
            f"arm {index}: structural-selected {len(selected)}, "
            f"compensation absent {len(off_switch)}, predicted matches logged sentPrev {len(matched)}"
        )
        for r in selected:
            residual = np.abs(r["actual"] - r["predicted"]).max()
            if residual > 1e-4 and np.abs(r["actual"]).max() >= 1e-6:
                print("  MISMATCH arm", r["arm"], "generation", r["g"], "actual",
                      np.round(r["actual"], 6), "predicted", np.round(r["predicted"], 6))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    main(sys.argv[1])
