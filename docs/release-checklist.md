# 发布清单（维护者用）

一页，按顺序做。每一步都有可检查的判据；判据不成立就停下，不要往下走。

## 0. 前提

- 当前检出是 `main`（发布线），`git status` 干净，`scripts/agentflow/config.local.json` 指向主实例。
- 契约里 `docs/agent/contract.json` 的 `out_of_scope` 不含「本地打包」（发布到商店仍然排除）。

## 1. 收尾检查（离线，约 1 分钟）

```bash
python scripts/agentflow/flow.py verify      # 静态门禁：0 error
python scripts/agentflow/flow.py doctor      # clean：无脏部署、无陈旧实验
python -m unittest discover -s scripts/agentflow/tests -q   # 74 tests OK
cmd.exe /c 'tests\fg_sanitize\build.bat'                    # 最后一行 PASS
```

判据：四条全绿。`fg_sanitize` 那条尤其别跳——它曾经因为「sanitize 默认关」而空跑通过，
现在会真的检查 `zeroed == expectBad`。

## 2. 版本

```bash
git fetch --tags origin
git tag -l 'v*'
git describe --tags --abbrev=0 --always --match=v*
```

判据：本地 tag 列表包含**远端已发布**的版本（不许比 `git ls-remote --tags origin` 少），
`git describe` 返回的是本次要发布的版本号，而不是别的 tag。

- 新版本才打 tag：`git tag -a vX.Y.Z -m "…"`，**tag 打在已经通过 §1 的提交上**。
- `xmake.lua` 的 `after_build` 用 `--match=v*` 取版本，所以 `freeze/*` 之类的 tag 不会污染版本号；
  但 `--match` 只认 `v` 前缀，别的命名一律看不见（这是故意的）。

## 3. 构建

```bash
xmake f -p windows -a x64 -m release --test=n -y
xmake -y
```

判据：`bin/NeuroDragon/manifest.json` 的 `version` 等于 §2 的版本，且构建日志里没有
`Failed to parse version tag`。

## 4. 打包

```bash
python scripts/release.py
```

判据（脚本自己会拒绝，别手动绕过）：

- `pivots=` / `unmapped=` 各 ≥1；
- `turnPose:` / `turnPalette:` / `prevworld offset: applied` / `commands.jsonl` / `panel-script` 全为 0；
- 包里没有 `nvngx_dlssnr.dll`（NR 模型不随包）；`nvngx_dlss.dll` **只允许出现在 `ngx/` 下**，
  别的路径出现即判泄漏（脚本按「名字 + 是否在 NGX_VENDORED」比对）；
- 包里的 `fg-runtime/` 恰好是 7 个文件：5 个 Streamline DLL（**2.14.16**）+ `LICENSE-Streamline.txt`
  + `THIRD_PARTY_NOTICES.md`；`ngx/` 恰好是 3 个文件：两个 **310.9.16** 的 `nvngx_dlss*.dll` +
  `nvngx_dlss.license.txt`。两组哈希都与各自 `vendor/*/README.md` 的表一致，脚本自己比对，
  不一致就退出码 6 并打印「bin/ 里的是什么 / 钉住的是什么」——这种时候重构建，别改钉值；
- 产物：`dist/NeuroDragon-<version>/` 与 `dist/NeuroDragon-<version>.zip`；zip 里是
  `NeuroDragon.dll`、`manifest.json`、`lang/*.json`、`NeuroDragon.pdb`（符号跟着这次的 DLL 走，
  崩溃报告才对得上）、`fg-runtime/` 和 `ngx/`，`dist/` 根下不再留存单独的 `.pdb`。

## 5. 实机验证（**必须**，至少一次）

干净实例，装上 §4 的包 + 玩家自备文件（只剩 NR 模型 `nvngx_dlssnr.dll`）。
`fg-runtime/` 和 `ngx/` 都随包，**不要另外拷**：

- 先把实例里手工放的旧 `fg-runtime/` 删掉，别让 2.14.1 和随包的 2.14.16 混在一起（混版本会让
  Streamline 在建链阶段就失败，表现为帧生成「未接入」）；
- **游戏根目录里手工放过的 `nvngx_dlss*.dll` 也要删掉**：模组保留玩家自己放的那份、不覆盖，
  留着它们测到的就不是包里的字节。判据：启动日志有两行 `[ngx] … 链接到游戏目录`，
  且 `sl.log` 的 `feature dlssg snippet: … version:` 是 **310.9.16** 而不是 `310.2.1`。

1. 进世界，面板「帧生成」页显示设备上限 6x、当前 4x，日志有
   `[ui] fg panel: node=4x row=4x max=6 enabled=1`。帧生成默认关闭（0.3.0 起）：
   新装/没有 `config.json` 时先在该页打开并选 4x「应用」；主界面不生成（世界门），进世界才生效。
2. 主日志（`logs/latest.log`）有 `[fg] streamline: DLSS_G transition … requested=4 … accepted=1 rollback=0`；
   诊断日志 `logs/NeuroDragon/diag-<日期>.log`（0.3.0 起遥测不进主日志）有
   `[fg] streamline: DLSS_G state … presented=4` 至少两次。
3. **4x 骑乘矿车直行 + 拐弯**：车厢近景无上一帧残影（感知项，用户结论词即判据，
   要写清倍率与动作）。
4. 退出游戏：日志有 `正在禁用 NeuroDragon` 且 `logs/crash/` 无新 dump。
   （release 构建没有 TEST 的 `shutdown result=0` 行——那是 `ND_DEBUG`，release 编译掉。）

判据：1–4 全成立才算这一版可发。**0.3.2 换过 Streamline（2.14.1 → 2.14.16），第 2、3 条必须在
随包的 2.14.16 上重跑**，不能拿上一版的 FG 日志交差；另跑一次把 `fg-runtime/` 改名（负样本），
应显示「未接入」且游戏正常。

## 6. 发布（本轮不做）

- 上传 zip 到发布页、写 release notes（从 `CHANGELOG.md` 的 Unreleased 段取）、
  推 tag：`git push origin vX.Y.Z`。
- 这一步要显式授权；`scripts/release.py` 不会替你做。

## 已知边界（别当承诺）

- 倍率切换被运行时**拒绝**后回退的路径，本机零样本（2–6x 全部被接受，`rollback=1` 只有代码）。
- NR：50 系（本机 5070 Laptop）与 40 系（4070 SUPER，2026-12-11）已实测；DLSS 超分 20 系起可用，
  但只在 RTX 5070 Laptop 上跑过。
  **20/30 系创建 NR 已判定不可行**：能过签名闸门的两份构建（原厂 310.8 与 310.9.16）都声明架构
  下限 `0x1B0`（Blackwell/50 系），20/30 系过不了 core 的架构闸门；TheosRP / ShortFuse 的 310.8
  改了签名或没有签名，过不了签名闸门。40 系不靠 core，改由模型 DLL 自己的 runtime 路径创建，所以
  可以；模组按代数选模（40 系铺 310.8，20/30 不铺，50 系用原版）。原始日志与结论见
  `docs/specs/nr.md#nr-rtx-models`。
