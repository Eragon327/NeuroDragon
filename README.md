# NeuroDragon

**给 Minecraft Bedrock 客户端加一层神经网络渲染与超分控制。**

NeuroDragon 是一个 [LeviLamina](https://github.com/LiteLDev/LeviLamina) 客户端模组。它接进游戏原生的
RenderDragon 管线，在 3D 世界画完之后、UI 与色调映射之前插入 NVIDIA 的神经渲染（DLSS-NR），
并把 DLSS 超分的档位、模型预设和锐化交到玩家手里。

| | |
|---|---|
| 游戏 | Minecraft Bedrock **1.26.51**（1.26.5101.0） |
| 加载器 | LeviLamina **client** `26.51.*` |
| 显卡 | NVIDIA RTX（DLSS 超分：20 系起即可；NR 按显卡代数自动选模型，50/40 系已实测，20/30 系受 core 架构下限限制） |
| 驱动 | NR 需要 **≥ 616.56**；DLSS 超分只要驱动带 NGX 核心 |
| 系统 | Windows 10 / 11 x64 |

## 功能

- **VV：用 DLSS 替换 TAAU**：在 Vibrant Visuals 管线里把引擎的 TAAU 换成我们自己的 DLSS-SR
  （`feature 1`），NR 作为它的输入；HUD / 手 / 准星不动。前提见「已知限制」。
- **神经渲染（NR）**：把 `nvngx_dlssnr.dll` 作为 NGX feature `0x12` 跑在世界画面上，
  结果与原始颜色合成后交给引擎的 DLSS 放大上屏。带历史、按帧求值，可按分辨率变化自动重建。
- **位置轴**：NR 可以站在放大器的两侧——**放大前**（处理渲染分辨率，默认，约 3.5 ms @1485×835）
  或**放大后**（处理输出分辨率，约 9.8 ms @2560×1440，画面更完整但更贵）。
- **超分控制**：内部分辨率 33 / 50 / 58 / 66 / 100（跟随引擎或指定），DLSS 模型预设
  默认 / E / F / J / K / L / M，应用即重建，不需要重进世界。
- **帧生成（FG）**：DLSS-G 走 Streamline 代理交换链，在游戏 UI 之后、原始 Present 之前 dispatch。
  面板「帧生成」页可选 **2–6x**（只列运行时实际支持的档位），显示设备上限与当前生效倍率，
  未接入时置灰显示 `unavailable`。菜单、加载、Resize、缺有效世界输入时直通。
  Streamline 运行时随包附带（见「安装」第 5 步），不需要自己准备。
- **RCAS 锐化**：在引擎 DLSS 之后、调色与 UI 之前做锐化，HUD 与文字不受影响。
- **游戏内面板**：`End` 打开，六个页签（概览 / 神经渲染 / 超分辨率 / 帧生成 / 性能与诊断 / 设置），改完设置按「应用」生效
  （需要重启才生效的项，面板会标注）。
- **诊断摘要**：反馈问题时到「性能与诊断」页点「复制诊断摘要」，复制到当时的渲染与输出尺寸、
  帧生成状态与实际呈现帧数、帧率。只读取，不改任何设置。
- **截图**：`F2` 保存引擎成品帧（含 HUD、不含面板）到游戏目录的 `screenshots/`。取图点是引擎提交里、UI 合成之后的一次 copy，不是 Present 时刻读后缓冲，所以帧生成开着时也不会存到 DLSS-G 的插值帧（最多晚一帧出文件）。

## 安装

1. 关闭游戏。
2. 把 `NeuroDragon` 文件夹放进游戏的 `mods/`：

   ```
   mods/NeuroDragon/
   ├── NeuroDragon.dll
   ├── manifest.json
   ├── lang/
   ├── nr-runtime/          # NR 模型（放进来的 dll 会自动归档到这里）
   └── fg-runtime/          # Streamline 运行时（随包附带，可整组替换）
   ```

3. **放入 NR 模型**：原版 `nvngx_dlssnr.dll`（310.9.16，约 266 MB）放进 `mods/NeuroDragon/nr-runtime/`，
   模组会把它硬链接/复制成 exe 同目录的 `nvngx_dlssnr.dll`（不随模组发布，需要自己准备）。
   40 系再放一份 310.8 类构建即可，**文件名随意**：启动时模组会把模组根目录和游戏根目录里散落的
   `nvngx_dlssnr*.dll` 归档进 `nr-runtime/`，并按文件内容改名（310.8 类 → `nvngx_dlssnr_310.8.dll`，
   原厂 → `nvngx_dlssnr.dll`），不需要手动重命名。

   **NR 已在 RTX 5070 Laptop 与 RTX 4070 SUPER 上验证。** 40 系（Ada）走 310.8 类构建的 runtime 路径：`nr-runtime/`
   里放一份 310.8 就会自动铺到游戏根，由模型 DLL 自己创建 NR（NGX core 会先拒它，属预期）；
   20/30 系仍受 core 的 `0x1B0` 架构下限限制。SR 与帧生成各自判断支持情况。
   见 [NR 模型选型与原始日志](docs/specs/nr.md#nr-rtx-models)。
4. **放入 DLSS 超分载荷**：把 `nvngx_dlss.dll`（DLSS-SR 运行时，约 55–59 MB）放在**游戏根目录**
   （`Minecraft.Windows.exe` 同级）——NGX 从应用目录取它。NGX 核心 `_nvngx.dll` 由 NVIDIA 驱动
   提供，模组依次从驱动目录（`DriverStore\FileRepository\nv*.inf_amd64_*`，多个命中取最新一份）、
   `System32`、模组自己的目录里找，不需要手动放，也不需要动系统目录。
5. **（帧生成运行时已随包附带）**：`mods/NeuroDragon/fg-runtime/` 里已经有 `sl.interposer.dll`、
   `sl.common.dll`、`sl.dlss_g.dll`、`sl.reflex.dll`、`sl.pcl.dll`（Streamline **2.14.16**，MIT，
   NVIDIA 签名有效）以及 `LICENSE-Streamline.txt`、`THIRD_PARTY_NOTICES.md`，不用自己准备。
   要换别的 Streamline 版本就**整组**替换这五个文件（版本混用会让 FG 在建链时就失败）——
   必须带有效签名，未签名的 `sl.interposer.dll` 会被拒绝加载。
   **另需 `nvngx_dlssg.dll`（不随包：DLSS SDK 里的 310.x，约 7.3 MB）放在游戏根目录**——
   它是 3x/4x/6x 的前提。只靠驱动自带的兜底件（本机实测 **310.2.1**）时运行时只上报 1 个生成帧，
   帧生成页上限只有 **2x**；实际加载的是哪一份写在 `mods/NeuroDragon/logs/sl.log` 的
   `Loaded library from path (…nvngx_dlssg.dll)` 与 `feature dlssg snippet: … version:` 两行里。
   缺 `fg-runtime/` 时游戏与超分照常，帧生成页显示「未接入」。
6. 启动游戏。模组会在加载时把选定模型**硬链接**到 `Minecraft.Windows.exe` 同级目录（同卷零拷贝；
   跨卷则复制）。模组根目录与游戏根目录里散落的 `nvngx_dlssnr*.dll` 会先被归档进 `nr-runtime/`
   （按内容改名、去重）；游戏目录里扫描不到对应构建的文件保持原位。若游戏目录不可写，日志会打印
   目标路径，手动复制即可。

> 落到游戏目录时文件名**必须是 `nvngx_dlssnr.dll`**——NGX 核心按这个名字找它，带版本号的名字会被拒绝。

## 使用

- **安装后与原版一致**：NR、VV 超分替换、帧生成、RCAS 锐化默认全部关闭；要哪项就到对应页签
  打开并按「应用」（「保存为默认」才跨重启保留）。默认值是给新装的 `config/config.json` 用的，
  升级不会重置已有文件里的开关。
- **出存档默认关闭**：NR 与帧生成只在世界加载时工作；退出存档回主界面即停（NR 停止求值、
  帧生成关闭），进入世界自动恢复。要让它们在主界面也运行，到对应页签打开「主界面也运行」。
- `End` 打开/关闭面板（可在「高级 → 热键」重绑），面板打开时 `Esc` 关闭。
- **首次启用 NR**：`神经渲染` 页勾选「启用神经渲染」→ 按「应用」。
- **合成模式**：只有 TRP Ratio 一种（按比例/增益合成，高光取自原图）；旧的「增益」模式已删除。
- **输入分辨率**：50 / 66 / 100%。低于 100% 时只在低分辨率上跑网络，guide 仍是全分辨率，
  合成仍在全分辨率做——省 GPU。
- **热键**：`[` 开/关 NR，`]` 重置 NR 与 DLSS 的历史（擦掉残影），`F2` 截图。
  `F11`（切全屏）始终放行，面板画歪时用它恢复。
- **帧生成**：`帧生成` 页勾选「启用 DLSS 帧生成」、选倍率 → 按「应用」立即切换（不需要重进世界）；
  「保存为默认」后重启仍按保存的倍率请求。倍率切换即时生效，不需要重进世界。
- **呈现与延迟**：同页这一组随「应用」生效，两个开关自己说清谁依赖谁。
  **低延迟**（Reflex）不开帧生成也能单独用；打开帧生成时它自动打开并一起保存——DLSS-G 要求 Reflex，
  所以那时这一行是灰的、显示为开，悬停「!」告诉你原因。**垂直同步**只作用于本模组生成的帧：
  帧生成关闭时它自动关闭（存的就是关），开启后才能打开，且要运行时报告支持。
  还没进世界或运行时不支持时控件变灰，标签后带一个「!」，悬停看原因；页面上没有解释性灰字。
- **保存**：面板的「应用」只改本次运行；「保存为默认」才写入
  `mods/NeuroDragon/config/config.json`。
  关闭 NR 时，只有「保存为默认」会真正卸载模型与显存（重新启用会再载入，约 0.3 s）。

## 已知限制

- **VV 替换要求引擎上采样是 TAAU 且比例 < 100%**：`arg10` 是 TAAU 那条 pass 的输出。游戏里选
  DLSS、关掉上采样、或停在 100% 原生时，这一帧没有任何东西写 arg10，注入只会跳过；日志会打
  `[vv] inject: no arg10 writer …` 并写出原因（进程里有 `nvngx_dlss.dll` 就说明引擎在跑 DLSS）。
- **NR 报 `0xBAD0000C`（FAIL_OutOfDate）**：驱动低于 615.64，或 core 太旧；与显卡代数无关。
- **「放大后」位置较贵**：100% 时约 9.8 ms（1440p），66/50 的降本档还没做。
- **75% / 78% 内部分辨率不提供**：DLSS 没有对应的原生质量槽，强行借用会被动态范围夹住。
- **mip LOD 偏置、光线重建**：未实现。
- **帧生成上限只有 2x 一般是缺 `nvngx_dlssg.dll`**：驱动目录的兜底件版本旧（本机 310.2.1），
  NGX 加载它之后运行时只上报 1 个生成帧，上限被压到 2x。把 DLSS SDK 的 310.x 那份放进游戏根目录
  重启即回到设备上限（本机 6x）。判据：`sl.log` 里 `Loaded library from path (…)` 指向的是
  `DriverStore\FileRepository\nvami.inf_amd64_*` 还是游戏根目录。
- **帧生成依赖随包的 Streamline 运行时**（`mods/NeuroDragon/fg-runtime/`，2.14.16）；删掉这个目录、
  或 `sl.interposer.dll` 签名无效时，游戏按原样呈现、面板显示「未接入」。倍率上限由运行时上报
  （本机 6x），超过上限的档位不会列出。
- **FG 的「请求被拒 → 回退」路径没有实机样本**：本机 2–6x 全部被接受（`accepted=1 rollback=0`），
  `rollback=1` 只是代码路径；日志会如实记录，但不把「未触发」当作已验证。
- **FG 只在世界内生效**：菜单、加载、Resize 与无有效输入时直通原始 Present。
- **设备丢失后 FG 停用**：驱动重置 / TDR / 显示切换让 `GetDeviceRemovedReason` 报错时，本次运行
  不再接回 FG（新 factory 与呈现走原生链），面板「帧生成」写明设备丢失；重启游戏恢复。本机没有
  可复现的真实设备丢失触发（`Win+Ctrl+Shift+B` 只重启核显输出，见 `docs/specs/fg.md`），这条回落
  是用合成丢失验证的；日志里 `[fg] device: removed-reason watch armed 0x…` 说明检测在跑、
  `… the removed-reason check is idle` 说明它没跑到。
- **垂直同步要运行时先报告支持**：`DLSSGState::bIsVsyncSupportAvailable` 为假时，生成的帧固定
  以非同步呈现，面板把开关变灰、原因写在标签后的「!」上；游戏自己请求的间隔是 0 时，即使「垂直同步」
  开着，呈现仍是非同步——实际转发结果记在日志 `[fg] vsync` 里，面板不再单列一行读回。
- **NR 加载诊断。** 模型统一放在 `nr-runtime/`；启动时模组根目录与游戏根目录里散落的
  `nvngx_dlssnr*.dll` 会按文件内容归档并改名（日志 `[nr] model: archived … kind=…`），
  已知构建按尺寸区分（原厂 310.9.16 / 310.8 类）。20/30 系自动模式不铺 310.8
  （`reason=legacy-unusable`），40 系铺 310.8 走 runtime 路径（`reason=legacy-runtime`）。
  首次创建 NR 时，模组用 `WinVerifyTrust` 记录已就位文件的签名状态；签名有效时，可在 NGX 日志的
  `nvngx_dlssnr.dll` 段对照本卡架构与 `Snippet expects at least`。
  面板「神经渲染 → 使用的模型」第一项是「自动」，选具体文件则固定用它。
- 完整游戏内效果已在 **RTX 5070 Laptop（50 系）与 RTX 4070 SUPER（40 系）+ 1.26.5101.0 + LeviLamina 26.51** 上验证。
  在别的机器上跑完把 `logs/latest.log` 发回即可判定，见 `scripts/analysis/nr-old-card-check.py`。

## 从源码构建

需要 xmake、Visual Studio 2022（MSVC x64）与 LeviLamina 的 xmake 仓库（已配置在 `xmake.lua`）。

```bash
xmake f -p windows --test=n     # 发布构建（默认）；--test=y 是诊断构建
xmake build -y
```

产物在 `bin/NeuroDragon/`（DLL、PDB、`manifest.json`、`lang/`），复制到
`<游戏版本目录>/mods/NeuroDragon/` 即可。

- `--test=y`：编译进 BMP dump、NGX 参数追踪、`[res]/[eval]` 等诊断日志；
  发布构建不含这些代码，也不写 `dump/` 目录。
- `-p windows` 不能省：在 msys bash 里不带它会把平台重配成 `msys`，随后构建不出模组。
- 首次构建会拉取 `levilamina`、`imgui`、`minhook` 等依赖。

## 目录

```
src/neurodragon/
├── nr/       # NR：NGX feature 生命周期、编码/合成、位置轴
├── sr/       # 超分：内部分辨率、模型预设、RCAS 锐化
├── fg/       # 帧生成：Streamline/DLSS-G、代理交换链、hudless 与帧输入
├── ui/       # 游戏内面板：Present 钩子、D3D11On12、输入、截图
├── probe/    # 渲染探针：taau / NGX / 帧统计
├── input/    # 热键
└── utils/    # 日志、杂项
scripts/      # 构建后打包、字形收集
```

## 许可

[CC0 1.0 Universal](LICENSE)。

## 致谢

- **Theo's Render Pipeline（TRP）**：NR / 超分 / 锐化的设计参考与 `NVSDK_NGX` 参数契约来源。
- **LeviLamina / LeviMC**：客户端模组加载器与 SDK。
- **LHolo**：Present 钩子 + D3D11On12 覆盖层的实现参考。
- **Dear ImGui / MinHook**：面板与挂钩。
