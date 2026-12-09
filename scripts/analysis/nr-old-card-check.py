#!/usr/bin/env python3
"""Judge an NR run from a log produced on someone else's machine.

The NGX core applies two gates to the NR model file (docs/specs/nr.md, "RTX 模型选择"):

  1. Authenticode - nvLoadSignedLibraryW() must accept the file. TheosRP's and
     ShortFuse's 310.8 both fail here (patched / unsigned), so the core refuses them
     on every card, before it ever looks at the GPU.
  2. Snippet metadata - the core refuses a 0x190 card (RTX 20/30/40) for every build
     tried, NVIDIA's own 310.8 and 310.9.16 included. 40 series only get NR through the
     *runtime* path instead: the mod places the 310.8-class build from nr-runtime
     (reason=legacy-runtime) and the model DLL's own Init_Ext/CreateFeature creates the
     feature (EXP-0296/EXP-0297). 20/30 series have no such path yet.

The mod states its own decision on stable release-visible lines, so a run on a card we
do not own can be decided from its latest.log alone:

    [nr] gpu: count=1 desc="NVIDIA GeForce RTX 4070 SUPER" series=40 pci=PCI\\VEN_10DE...
    [nr] model: load mode=auto series=40 pick=nvngx_dlssnr_310.8.dll reason=legacy-runtime signature=unchecked replaced=1 target="..."
    [nr] model: core gate 1: file="nvngx_dlssnr.dll" signature=valid
    [nr] render adapter: desc="NVIDIA GeForce RTX 4070 SUPER" ... matches=1

Usage:

    python scripts/analysis/nr-old-card-check.py <latest.log> [--expect-series 40]

Exit code 0 = the run shows NR created, 1 = it shows it did not (the gate is named),
2 = the run never reached NR (no world / NR not enabled): ask for a rerun, do not
count it.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

GPU = re.compile(r'\[nr\] gpu: count=(\d+) desc="([^"]*)" series=(\d+) pci=(\S+)')
MODEL = re.compile(
    r'\[nr\] model: (load|swapped|re-picked) mode=(auto|manual) series=(\d+) pick=(\S+) '
    r'reason=([\w-]+) signature=(\w+) replaced=(\d) target="([^"]*)"'
)
GATE = re.compile(r'\[nr\] model: core gate 1: file="([^"]*)" signature=(\w+)')
VERDICT = re.compile(
    r'\[nr\] model: CreateFeature\(0x12\)=0x([0-9A-Fa-f]+) after the model gate; '
    r'series=(\d+) signature=(\w+) verdict=([^(]+)'
)
RENDER = re.compile(
    r'\[nr\] render adapter: desc="([^"]*)" vendor=(0x[0-9A-Fa-f]{4}) '
    r'device=(0x[0-9A-Fa-f]{4}) series=(\d+) chosenSeries=(\d+) matches=(\d)'
)
CREATED = re.compile(r'NR 功能已创建|NR feature created')
NOT_CREATED = re.compile(r'NR 创建失败|NR 未启动|NR not started')
# LeviLamina writes "[<time> ERR][<mod>] ...": the level is not bracketed on its own.
ERROR_LINE = re.compile(r'\b(ERR|FTL)\]\[|Unhandled exception|Panic:|Assertion failed')

LEGACY_PICK = re.compile(r'^nvngx_dlssnr_310\.8|^nvngx_dlssnr_int8\.dll$')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("log", type=Path, help="latest.log from the machine under test")
    parser.add_argument("--expect-series", type=int, default=0,
                        help="20, 30, 40 or 50: the generation the card under test must report")
    args = parser.parse_args()
    # A Windows console defaults to the ANSI code page and turns the verdict into
    # mojibake; the verdict is the whole point of this script.
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")

    if not args.log.is_file():
        print(f"agentflow: {args.log} does not exist")
        return 1
    text = args.log.read_text(encoding="utf-8", errors="replace")

    failures: list[str] = []
    pending: list[str] = []

    gpu = GPU.search(text)
    model = MODEL.search(text)
    gate = GATE.search(text)
    verdict = VERDICT.search(text)
    render = RENDER.search(text)
    created = CREATED.search(text)
    errors = [line for line in text.splitlines() if ERROR_LINE.search(line)]

    print(f"# log   {args.log}")
    if gpu:
        print(f'# gpu   "{gpu.group(2)}" series={gpu.group(3)} pci={gpu.group(4)}')
    if model:
        print(f"# model {model.group(1)} mode={model.group(2)} series={model.group(3)} "
              f"pick={model.group(4)} reason={model.group(5)} signature={model.group(6)} "
              f"replaced={model.group(7)}")
        print(f"#       target={model.group(8)}")
    if gate:
        print(f'# gate  file="{gate.group(1)}" signature={gate.group(2)}')

    if not gpu:
        failures.append("缺少 [nr] gpu: 行：load() 里的显卡识别没有执行（贴错日志或装了旧 DLL）")
    if not model:
        failures.append("缺少 [nr] model: 行：选型没有执行（旧 DLL 没有这一行）")

    if model:
        series = int(model.group(3))
        pick = model.group(4)
        reason = model.group(5)
        signature = model.group(6)
        if args.expect_series and series != args.expect_series:
            failures.append(f"选型用的代数 series={series}，与这台机器的 {args.expect_series} 系不符")
        if LEGACY_PICK.match(pick):
            print(f"# note  用的是 310.8 类构建（{pick}）：40 系靠它走 runtime 路径；20/30 系仍过不了 core 的架构关")
        if reason == "legacy-runtime":
            print("# note  40 系按选模规则铺了 310.8 类构建并走 runtime 路径（core 拒它属预期）")
        if reason in ("legacy-unusable", "no-legacy-build"):
            print(f"# note  模组按预期保留原版模型（reason={reason}）：20/30 系没有可用构建")
        if gate and gate.group(2) == "invalid":
            print(f'# note  {gate.group(1)} 的签名无效（被改过或没签名），core 会在第一关拒收——与显卡无关')
        if gate and gate.group(2) == "valid":
            print(f"# note  {gate.group(1)} 签名有效，剩下的是架构这一关")

    if render:
        print(f'# render adapter "{render.group(1)}" series={render.group(4)} '
              f"chosenSeries={render.group(5)} matches={render.group(6)}")
        if render.group(6) != "1":
            print("# note  实际渲染显卡与启动时识别的代数不同；模组会按实际显卡重选（模型未加载时）")
    else:
        pending.append("没有 [nr] render adapter: 行：这次运行没进世界或没启用 NR，只验到 load()")

    if verdict:
        code, series, signature, gate_text = verdict.groups()
        print(f"# failure CreateFeature(0x12)=0x{code} series={series} "
              f"signature={signature} verdict={gate_text.strip()}")

    if created:
        print("# create ok：NR 功能已创建")
    elif verdict:
        gate_text = verdict.group(4).strip()
        if gate_text.startswith("authenticode"):
            failures.append("NR 没建成：停在第一关（模型签名）。这份模型被改过或没有签名，core 在签名检查就"
                            "拒了——与显卡代数无关，换哪张卡都一样")
        elif gate_text.startswith("gpu-arch"):
            failures.append("NR 没建成：停在第二关（架构）。模型声明的架构下限是 0x1B0（Blackwell），"
                            "20/30 系达不到；40 系应改走 runtime 路径（出现这一行说明 310.8 没铺上，"
                            "或 runtime 也拒了），换模型解决不了")
        else:
            failures.append(f"NR 没建成，返回 0x{code}，模组没能归类到某个闸门：看日志里 "
                            f"CreateFeature(0x12) 那几行与驱动版本")
    elif NOT_CREATED.search(text):
        failures.append("日志里有 NR 未创建/未启动的结论行")
    else:
        pending.append("没有创建成功的行：进世界并在面板启用 NR 后再看一次")

    if errors:
        failures.append(f"{len(errors)} 条错误行，第一条：{errors[0][:160]}")

    print()
    for item in failures:
        print(f"FAIL  {item}")
    for item in pending:
        print(f"WAIT  {item}")
    if failures:
        print("\n结论：这次运行不能作为证据（见上面的 FAIL）。")
        return 1
    if pending:
        print("\n结论：选型与显卡行正常，但这台机器还没跑到 NR 创建；按 WAIT 补一次再判定。")
        return 2
    print("\n结论：NR 在这台机器上创建成功，两道闸门都过了。")
    print("记录这些字段进账本：GPU 名称 / 代数 / 模型文件 / signature / reason / 驱动版本 / 渲染与输出尺寸 / NR 毫秒。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
