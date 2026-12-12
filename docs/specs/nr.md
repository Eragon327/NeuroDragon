# NR：神经渲染（NGX feature `0x12`）

> **状态**：现行设计 + 执行记录。RT 路线已跑通并上屏，位置轴两档都已实机验收。
> 本文合并了旧 `D`（NR 事实）、`L`（剩余功能与探针）、`N`（位置轴）、`G`（TRP 客制化对照）；
> 原文归档在 [archive/2026-10](../archive/2026-10/)，探针的原始日志也留在那里。
>
> **本文回答**：NR 怎么接进游戏、参数怎么填、数据怎么流、现在做到哪、还剩什么。
> **不回答**：SR（[sr](sr.md)）、VV 下怎么替换 TAAU（[vv](vv.md)）、TRP 功能盘点（[trp](trp.md)）。

## 0. 现状与一句话

```
超分白送、NR 已跑通：引擎自己加载 NGX 并每帧调 DLSS（RT 下）；
NR 是我们自己的 feature 0x12，用 core 的 CreateFeature 建、在引擎的 command list 上逐帧求值。
```

| 项 | 值（2026-10-24） |
|---|---|
| 接入方式 | NGX feature **`0x12`**，runtime `nvngx_dlssnr.dll`（310.9.16，266 MB，不进安装包） |
| 创建方式 | **core**（`_nvngx.dll`）的 `CreateFeature`；core 拒收时回退到模型 DLL 自己的 `Init_Ext`/`CreateFeature`（40 系走这条，见 2.1） |
| 硬性前提 | 驱动 **≥ 616.56**（本机实测 617.42）；模型文件**必须叫 `nvngx_dlssnr.dll`** 且位于 **exe 同目录 / mod 同目录** |
| 上屏 | 前档：改引擎参数对象的 `Color`，由引擎 DLSS 放大；后档：直接写回引擎 `Output` |
| 默认 | `nr.enabled=false`（面板手动开启；安装后与原版一致，2026-12-11）、`replace=6`（TRP Ratio）、`placement=0`（放大前）；出世界默认停止求值（`nr.runInMenu=false`） |
| 成本 | 前档 **3.5–3.8 ms @1485×835**（~29% 帧预算）、100% 时 8.75 ms；后档 **9.78 ms @2560×1440** |
| 同帧引擎 DLSS | 1.2–1.8 ms（1485×835 → 2560×1440） |

## 1. 工作约定（本主题的执行规则）

1. **不盲猜**。运行时行为（运行时接不接受某个值、某条路径有没有生效）不许"按经验推断"，
   一律先加探针：TEST 日志 / 参数往返读回 / BMP dump / `ngx_probe` 离线复现。
   探针结论写进本文（§9）或对应 spec，再改实现。
2. **探针优先于反复试错**：一个未知项最多用一次实机验证回答，不允许"改一版、进游戏看一眼、再改一版"。
   每个未知项在动手前先写清「判定判据」。
3. **每批一次交付**：`--test=y` + `--test=n` 双构建 → 部署到
   `E:\LeviLauncher\versions\1.26.51.01\mods\NeuroDragon` → 给用户 3–5 条验收清单 → 按实机结果修正。
   用户没确认上一批之前，不开始下一批（除非用户明确要求）。
4. **不 commit**：改动留在工作区，由用户自己提交。
5. **文档同步**：新结论进对应 spec，用户可见变化进 `CHANGELOG.md`。
6. **新增 UI 文案**：`src/lang/{zh_CN,en_US}.json` 双语 + 重跑 `python scripts/collect_glyphs.py`。
7. **每个新开关都要能被验证**：面板「诊断」页有「本帧写入」回读，新参数必须在回读里出现，
   否则等于假开关。

## 2. 运行时契约

### 2.1 TRP 的运行时契约与模型选型

| 项 | 值 |
|---|---|
| 入口来源 | `nvngx_dlssnr.dll` 自己导出的 `NVSDK_NGX_D3D12_*`（TRP 走这条）；**本项目走 core（`_nvngx.dll`）的导出**，见 2.3 |
| feature / api version | `0x12` / `0x15` |
| app id（先借用跑通） | GUID `f1b2e5d8-9c4a-4e7b-8a36-5d2e90c47a11`，CmsId `0x0876232C`，engine version `0.1.0-neural-rendering-source` |
| 每帧 Set（资源） | `DLSSNR.Color` / `DLSSNR.MVec` / `DLSSNR.Depth` / `DLSSNR.Output`；可选 `ControlMask` / `Backbuffer` / `UI` / `UIAlpha` |
| 每帧 SetF | `DLSSNR.MVecScaleX/Y`（像素单位） |
| 不需要的 | **jitter / exposure**：NR 参数表里没有这两项（引擎写 `Jitter.Offset.*`、`DLSS.Pre.Exposure` 是给 DLSS 的） |

<a id="nr-rtx-models"></a>

**RTX 模型选择（2026-12-09，Bedrock 的 NGX core 加载路径）**

NGX core 对模型文件做两道闸门，两道都由 core 自己的日志写出（`%TEMP%\nvngx.log`；`NgxProbe` 与
`NeuroDragon-selfcheck` 走同一条路径）：

| 闸门 | NGX 日志行（原文） | 判据 |
|---|---|---|
| 1. Authenticode 签名 | `nvLoadSignedLibraryW() failed on snippet '…/nvngx_dlssnr.dll' …` | 文件必须带**完整**的 NVIDIA 签名；签名后被改过（`HashMismatch`）或没有签名（`TRUST_E_NOSIGNATURE`）一律拒收，在任何卡上都一样 |
| 2. snippet 元数据的架构下限 | `GPU architecture : 0x190, Snippet expects at least : 0x1B0` → `snippet is using newer GPU arch 1B0 > 190` → `disqualified` | 模型声明的最低架构 ≤ 本卡架构。`0x1B0` = Blackwell（50 系），`0x190` = Ada（40 系） |

四份构建、一块 0x1B0 卡（RTX 5070 Laptop）、同一个自检工具（原始输出见
`docs/agent/evidence/2026-12-09-nr-four-builds-one-card.log`）：

| 构建 | 大小 / SHA-256 前 8 | 签名 | `Snippet expects at least` | `CreateFeature(0x12)` |
|---|---|---|---|---|
| 原厂 310.9.16（CL 39025366） | 266,424,944 / `2BC19BC0` | `valid` | **`0x1B0`** | `0x1` |
| 原厂 310.8（CL 38718415） | 165,840,496 / `E16BCF15` | `valid` | **`0x1B0`** | `0x1` |
| TheosRP Standard 310.8 | 165,840,496 / `8270B350` | `HashMismatch` | 未读到（闸门 1 就退出） | `0xBAD0000B` |
| ShortFuse 310.8（`310.8.SF.0`） | 165,830,144 / `6EB209E7` | `NotSigned`（且版本串解析失败） | 未读到 | `0xBAD0000B` |

**40 系实测。** 用户在 Ada 上分别试了三份 310.8。原厂文件签名有效，但最低架构为 `0x1B0`，
高于本卡的 `0x190`。ShortFuse 报 `NotSigned`，TheosRP 报 `HashMismatch`。后两份在签名检查时就退出，
其架构下限仍未知。上表的 5070 Laptop 自检独立复核了原厂文件的下限与两份变体的签名状态。
4070 的 core 日志摘录见 [原始记录](../agent/evidence/2026-12-09-nr-4070-gate-lines.log)。

**TheosRP Standard 的加载流程。** 在本地源码 `ba3b0e8` 的 `src/FrameGen/NeuralRenderingFeatureSession.cpp`
中，`FeatureSession::EnsureInitialized` 先识别所选 runtime，再加载该模块；它初始化公共 NGX，并使用所选
runtime 自身导出的接口创建和求值 NR。兼容内核包另有 runtime 哈希和设备条件。Standard 的选模规则只能说明
它会选择哪份 DLL。该流程在 Bedrock / Ada 上能否成功创建并连续求值 NR，仍缺实机证据。

**2026-12-09 复现（5070 Laptop，0x1B0）。** 把这条流程单独做成自检（`NeuroDragon-selfcheck.exe --trp`）
后，Standard 310.8 与 310.9.16 在 5070 上都以 `runtime Init_Ext=0x1` / `CreateFeature(0x12)=0x1`
建成；同一份 Standard 文件走 core 仍是 `0xBAD0000B`（签名闸门）。关键不是“runtime 导出能用”，而是
TRP 的 `ModulePathHook`：310.8 的 `Init_Ext`（rva `0x15df0`）与 `CreateFeature`（rva `0x15750`）
会 `GetModuleHandleExA(FROM_ADDRESS, _ReturnAddress())` + `GetModuleFileNameW`，要求调用方路径含
`nvngx.dll`，否则返回 `0xBAD00002`；hook 把这两个 import 改成返回 core 路径后即通过。`--no-hook`
对照稳定复现 `0xBAD00002`。原始日志见
[evidence](../agent/evidence/2026-12-09-nr-trp-selfcheck-5070.log)。
**2026-12-09 定案（4070 SUPER，0x190）：evaluate 也成立。** 同一份 Standard 310.8，用独立
demo（`_local/tools/nreval/NeuroDragon-nr-eval-demo.exe`，不进 git）喂 1485×835 假纹理
（RGBA16F color / R32F depth / RG16F MVec / RGBA16F output）连求两帧：`Init_Ext=0x1`、
`CreateFeature(0x12)=0x1`、两帧 `EvaluateFeature=0x1`，输出 mean 0.428 → 0.350、非零
2406213 / 2314703、无 NaN/Inf，与输入 luma 的相关 r=0.722（5070 同工具 r=0.703，两边
`nr-eval-input.bmp` 逐字节相同），BMP 里圆盘/竖条/渐变都在。证据
[2026-12-09-nr-eval-demo-4070.log](../agent/evidence/2026-12-09-nr-eval-demo-4070.log) 与
[5070](../agent/evidence/2026-12-09-nr-eval-demo-5070.log)。（本次 4070 没跑 `--no-hook`
对照；5070 上两次复现 `0xBAD00002`，且本轮 hook 装了 2 个槽、改写 8 次路径。）
**2026-12-09 游戏内定案（4070 SUPER，0x190）。** 把 module-path hook 搬进 `NrFeature` 的 runtime
回退路径后，Bedrock（引擎已持有 NGX 会话）里用 Standard 310.8 + 钩子建出了 NR 并连续求值：
`core CreateFeature=0xBAD0000B`（core 拒签，预期）→ `module-path hook: 2 slot(s)` →
`runtime Init_Ext=0x1` → `NR 功能已创建（1408x885，经 runtime/Init_Ext后）` →
`gpu evaluate n=62 dropped=0`。同一台机器上 **310.9.16 不行**：runtime 自己
`GetFeatureRequirements(0x12)` 报 `supported=4`（adapter）、`minHW=0x1B0`，
`CreateFeature=0xBAD00001`。证据
[2026-12-09-nr-ingame-4070.log](../agent/evidence/2026-12-09-nr-ingame-4070.log)；
5070 上的关→开与改窗口回归见
[2026-12-09-nr-ingame-toggle-resize-5070.log](../agent/evidence/2026-12-09-nr-ingame-toggle-resize-5070.log)。
同一轮修掉两个缺陷：域改为以 Color 资源尺寸为上界（此前参数对象短暂报未缩放尺寸会让
feature 大于资源，求值恒 `0xBAD00005`）；重建节流在 `evalFailures` 增长时放行（此前求值失败
令 `evalCount` 冻结，重建被永久挡住）。
**2026-12-09 选模定案（40 系开箱可用）。** 40 系不再判 `legacy-unusable`：`nr-runtime/` 里只要有 310.8 类构建
（哪怕同时放着原版）就铺它、`reason=legacy-runtime`，由 runtime 路径创建；20/30 系维持「不铺、不白写
165 MB」，50 系与面板手选不变。本机（5070 Laptop，TEST 构建用 `NEURODRAGON_NR_SERIES=40` 代理）三次实机启动：
覆盖 40 时 `[nr] model: load mode=auto series=40 pick=nvngx_dlssnr_310.8.dll reason=legacy-runtime
replaced=0`（游戏目录本来就是 310.8）与 `replaced=1`（游戏目录已就位 310.9.16，被换成 310.8，文件从
266424944 B 变 165840496 B）；不覆盖时 `series=50 pick=nvngx_dlssnr.dll reason=mainline replaced=1`。
证据 [EXP-0298](../agent/evidence/smoke-nr-model-40-EXP-0298.log)、
[EXP-0300](../agent/evidence/smoke-nr-model-40-EXP-0300.log)、
[EXP-0299](../agent/evidence/smoke-nr-model-auto-EXP-0299.log)。真实 Ada 硬件上的默认配置（`nr.modelFile`
为空）验收见 `EXP-0297`（在 4070 SUPER 上做）。

**已证伪**：「20/30/40 系用 310.8 就能开」（2026-12-08 的判断，当时依据只有 TheosRP 的打包规则）。
`EXP-0283`、`EXP-0289` 两条实验分别用旧卡原始日志与本机四构建复核，均为 fail。**注意**：这条
结论针对的是 core 自己的 `CreateFeature`（两道闸门）；2026-12-09 的 runtime 路径实测表明
**40 系改用 runtime 后 310.8 可开**，与 core 的结论不冲突。

**当前选模规则**（`nr/NrModel.cpp`）

- 模型统一放在 `mods/NeuroDragon/nr-runtime/`（与 `fg-runtime/` 同一种布局）。`load()` 先做一次
  **归档**：模组根目录与游戏根目录里散落的 `nvngx_dlssnr*.dll` 移进 `nr-runtime/`，目标名由
  **文件内容**决定（原厂 266,424,944 B → `nvngx_dlssnr.dll`；310.8 类 165,840,496 / 165,830,144 B →
  `nvngx_dlssnr_310.8.dll`；名字带 `_310.8`/`int8` 但尺寸未知的也按 310.8 类），同内容去重、
  不同内容加 `_2`/`_3` 后缀；游戏根目录里无法识别的构建保持原位。exe 同目录里与 `nr-runtime/` 中
  某份内容相同的文件视为模组自己的落位副本，保持不动（所以第二次启动 `replaced=0`，不删不重链）。
  这样 NVIDIA 给同名文件起的同一个名字不再需要玩家手动改，两个代数的模型可以共存。
- `load()` 按代数选：**40 系**优先 310.8 类构建（`reason=legacy-runtime`，原版同时存在也一样）；
  **50 系/未知代数**用 `nr-runtime/` 里的 `nvngx_dlssnr.dll`（`reason=mainline`）；**20/30 系**放了 310.8
  也不铺（`reason=legacy-unusable`，面板与日志说明原因；30 系走 runtime 路径是否可行尚未测过）。
  替换与否只看「与已就位文件是否同一份」（`sameFileContent`：同一硬链接对象，或 size + last-write 相同），
  不会每次启动删一次 165 MB/266 MB。面板手选 `nr.modelFile`（`nr-runtime/` 里的文件名）永远优先且总是替换。
- 50 系若 `nr-runtime/` 里**完全没有原版**，才会用一份 310.8 类构建顶上（`reason=legacy-fallback`）。
- TEST 构建支持 `NEURODRAGON_NR_SERIES=<10|20|30|40|50>`：把模型决策与面板用的代数置成该值，日志单独一行
  `[nr] model: TEST series override:` 声明，`[nr] render adapter:` 行标 `(TEST override)`；release 构建里这段
  被编译掉。它只用于在 50 系机器上代理验证 40 系分支，不是玩家开关。
- 显卡用 `EnumDisplayDevicesW` 枚举（不用 DXGI、不读注册表：load 里加载模块曾死锁，EXP-0122/0123），
  代数由 `utils::seriesFromDescription` 从适配器名得出（`RTX 5090`→50，`RTX 4070 SUPER`→40，
  `RTX A4000`→30，`GTX`→10，其余→0；24 个名字的纯函数测试在 `_local/scratch/2026-12-09-nr-series/`）。
- 第一次创建 NR 时用 `WinVerifyTrust` 检查**已就位**模型的签名并写进日志（`reason=… signature=…`），
  这一步只用来说明「core 为什么拒它」。校验必须在 create 路径做，因为 `load()` 不能加载
  模块（同 EXP-0122/0123）。
- 第一次创建时还会用 device 自己的 adapter 复核显卡（`[nr] render adapter:`），多 GPU 机器上按实际显卡重算。

**日志固定行**（release 构建也有；别的机器测完只发 `latest.log` 就能判）：

```
[nr] gpu: count=1 desc="NVIDIA GeForce RTX 5070 Laptop GPU" series=50 pci=PCI\VEN_10DE&DEV_2D58&...
[nr] model: archived "nvngx_dlssnr_310.8.dll" -> nr-runtime\nvngx_dlssnr_310.8.dll kind=legacy        ← 首次归档
[nr] model: archived "nvngx_dlssnr.dll" -> nr-runtime\nvngx_dlssnr.dll kind=mainline                  ← 首次归档
[nr] model: load mode=auto series=50 pick=nvngx_dlssnr.dll reason=mainline signature=unchecked replaced=0 target="...\nvngx_dlssnr.dll"
[nr] model: load mode=auto series=40 pick=nvngx_dlssnr_310.8.dll reason=legacy-runtime signature=unchecked replaced=1 target="...\nvngx_dlssnr.dll"   ← 40 系
[nr] model: 40 series runs the runtime path with "nvngx_dlssnr_310.8.dll" (...)                                                                       ← 40 系
[nr] render adapter: desc="NVIDIA GeForce RTX 5070 Laptop GPU" vendor=0x10DE device=0x2D58 series=50 chosenSeries=50 matches=1
[nr] model: core gate 1: file="nvngx_dlssnr.dll" signature=valid            ← 首次创建 NR 时
[nr] model: CreateFeature(0x12)=0xBAD0000B after the model gate; series=40 signature=valid verdict=gpu-arch (snippet declares 0x1B0; this card is below it)
```

`reason`：`mainline`（原版）、`legacy-runtime`（40 系，铺了 310.8 类构建、走 runtime 路径）、`legacy-fallback`
（50 系没有原版，用 310.8 类构建顶）、`legacy-unusable`（20/30 系，有 310.8 但不铺）、`no-legacy-build`
（20/30 系，模组目录里没有构建）、`manual`（面板选的）、`missing`、`too-old`。
（`exe-dir` 已于 2026-12-12 退役：`nr-runtime/` 是唯一来源，游戏根目录那份不再被采纳。）
`signature`：`unchecked`（load 阶段没验）/ `valid` / `invalid` / `unknown`。

**在别的机器上验证**（判据全在日志，不需要人眼）：

1. 首选自检工具（`_local/tools/selfcheck/`，不进 git）：`NeuroDragon-selfcheck.exe` 放进游戏根目录
   （或 `mods/NeuroDragon/`）直接跑，不用进世界。它打印 `[6c]`（两道闸门的机械化判定）与 `[7]`（结论），
   并把 core 自己的 `NGXValidateSnippetMetaData` 原文留在日志里。
2. 游戏内：`mods/NeuroDragon/` 放原厂 `nvngx_dlssnr.dll`，启动 → 进世界 → 面板「神经渲染」启用 → 应用
   → 停 30 秒 → 退出。把 `logs/latest.log` 发回跑：
   ```
   python scripts/analysis/nr-old-card-check.py latest.log --expect-series 40
   ```
   退出码 0 = 已创建；1 = 没建成（脚本指出停在哪道闸门）；2 = 没跑到创建，需要补一次。
3. 记录：GPU 名称、代数、模型文件、`signature`、`reason`、驱动版本、`CreateFeature(0x12)` 返回码。

### 2.2 必须自己提供的

- **device**：从 `Color` 的 `ID3D12Resource::GetDevice` 取（引擎 NGX 参数对象直接给 `ID3D12Resource*`，
  所以 [renderdragon §5.1](renderdragon.md) 的 bgfx 桥在 RT 路线上**不需要**）；
- **command list**：用游戏自己的（`EvaluateFeature` thunk 第一参数）；
- **同规格输出纹理**：格式沿用引擎 Color（linear HDR），NR 要吃未色调映射的辐射度；
- **历史 reset 时机**：维度切换 / 传送 / 加载 / 开菜单（NR 有内部历史，错了就是拖影）；
- **runtime 落盘位置**：放 exe 同目录（core 的唯一搜索位置之一），不要指望进程搜索路径。

### 2.3 三条硬性前提（每条都有反例）

1. **驱动 ≥ 615.64**：这个版本起 `CreateFeature(0x12)` 才能返回 1（本机实测是 617.42）；
   610.88 的驱动直接返回 `0xBAD0000C`（OutOfDate）。下限按 615.64 记（2026-10-30 用户更正），
   610.88→615.64 之间的具体分界点没有逐个版本验过。
2. **模型必须叫 `nvngx_dlssnr.dll`，放 exe 同目录**：用版本名（`nvngx_dlssnr_310.9.16.dll`）
   返回 `0xBAD0000B`（找不到/初始化不了该库），改名后立刻 `0x00000001`。这条只约束**落到 exe 同目录
   的那份副本**；`nr-runtime/` 里的源文件可以叫任意名字，归档会按内容改成正确的名字。
3. **必须用 core 的 `CreateFeature`**（core 自己加载模型），不要直接调用 runtime 自己的 `Init_Ext` /
   `CreateFeature`——后者在**没有 TRP 的 module-path hook** 的干净进程里恒为 `0xBAD00002`（PlatformError），
   与 Minecraft 无关；原因与 2026-12-09 的 hook 复现见 §2.1。换句话说，`0xBAD00002` 是“调用方模块不是
   `nvngx.dll`”，不是 runtime 本身坏了。

证据链（同一台机器，只改一个变量）：

| 条件 | core `CreateFeature(0x12)` |
|---|---|
| 610.88，无模型 | `0xBAD0000C` OutOfDate |
| 617.42，应用目录无模型 | `0xBAD0000B` UnableToInitializeFeature |
| 617.42，应用目录有 `nvngx_dlssnr.dll` | **`0x00000001`，handle 非空** |
| 617.42，只放版本名 DLL | `0xBAD0000B`（名字是硬要求） |

驱动下限按 **615.64** 记（2026-10-30 更正）：610.88 是"太旧"的一端，617.42 是实测可用的版本，
两者之间没有逐版本验，只把用户给的 615.64 当下限。

另外两条实测事实：

- 模型 DLL **不实现 `Init`**（`NVSDK_NGX_D3D12_Init` 的 RVA 处是 `mov eax, 0xBAD00001; ret`），
  模型与 core 之间是运行期动态加载，不是静态依赖；
- core 只从 **exe 同目录** 或 **Init 时 `PathListInfo` 给的目录** 加载模型；`SetDllDirectoryW`、
  当前目录、`AddDllDirectory`、NGX 的 `dataPath` 全部无效（A–G 组探针，别再试）。
  TRP 能把模型放自己模组目录，是因为它在自己的 `Init_with_ProjectID` 里设了 `PathListInfo`。

### 2.4 模型随包落地

模型放在 `mods\NeuroDragon\nr-runtime\`（或 `nr.modelFile` 选中的文件）。`load()` 先归档散落的
`nvngx_dlssnr*.dll`（模组根目录与游戏根目录，按内容命名/去重），再按
**硬链接 → 复制 → 明示日志** 落到 `Minecraft.Windows.exe` 同级：

1. 目标已存在时按选型结果决定：自动选型只在选中的构建与已就位文件**不是同一份**（同一个硬链接对象，或 size + last-write 相同）时才替换——这是换显卡代数后新模型能生效的唯一途径；显式选中有效模型时总是替换；删除失败则告警并沿用已有文件；
2. `CreateHardLinkW`（同卷零拷贝，普通权限即可）；
3. 失败 → `CopyFileW`；
4. 再失败 → 打印"游戏目录不可写：请把 `<源>` 复制到 `<目标>`"，NR 报不可用，**不崩**。

模型缺失（nr-runtime 与游戏目录都没有）走 `nr.error.modelMissing`，与上面第 4 步一样只关 NR：会话标志
`nr::markModelUnavailable()` 让所有 NR 启动门槛不再尝试创建，`load()` 继续，DLSS 超分与帧生成照常
（2026-12-08，EXP-0274：L1 smoke 在模型缺失时通过，面板/探针安装行照常）。

未走的两条路（留档）：① 游戏内二次 `Init_ProjectID` 设 `PathListInfo`——pathlist 有效，但引擎已
Init 过，二次 Init 有弄坏引擎 DLSS 会话的风险；② IAT hook core 的 `LoadLibraryW/ExW` 改写模型路径
——可行但需要 patch 驱动目录里 DLL 的 IAT，暂不做。若遇到游戏目录只读的安装形态，优先做 ②。

## 3. 引擎侧的 NGX 契约（RT 路线）

### 3.1 引擎每帧写入的参数（实测）

```
SetUI  PerfQualityValue=1  RTXValue=0  DLSS.Feature.Create.Flags=3  Reset=0
SetPtr Color  Output(双缓冲交替)  Depth  MotionVectors
SetF   Jitter.Offset.X / Y            ← 引擎已给亚像素抖动，NR 不用自己算
SetF   Sharpness=0.35  DLSS.Pre.Exposure=1  DLSS.Exposure.Scale=1
SetF   MV.Scale.X=Width  MV.Scale.Y=Height   ← 单位是像素，不是归一化
SetPtr TransparencyMask / ExposureTexture / DLSS.Input.Bias.Current.Color.Mask  (0)
SetPtr GBuffer.{Albedo,Roughness,Metallic,Specular,Subsurface,Normals,ShadingModelId,
               MaterialId,Attrib.8..15}  (0)
SetPtr MotionVectors3D / IsParticleMask / AnimatedTextureMask / DepthHighRes /
       Position.ViewSpace / RayTracingHitDistance / MotionVectorsReflection  (0)
```

命名**无前缀**（不是 `DLSS.*`）。`Width/Height` 是渲染分辨率（1485/835），`OutWidth/OutHeight` 是
放大目标（2560/1440），子矩形键是 `DLSS.Render.Subrect.Dimensions.*` 与
`DLSS.Input.{Color,Depth,MV,Translucency}.Subrect.Base.X/Y`。`DLSS.Feature.Create.Flags=3`
（`IsHDR | MVLowRes`）**只在创建时生效**；不设就没有子矩形感知的输入路径。

### 3.2 六条规则（每条都有运行证据）

1. **不要写引擎的 `Color`。** 它参与引擎的时序链，写进去一帧近黑内容后整条链永久死掉
   （之后每帧读回都是 0）。
2. **不要 transition 引擎拥有的纹理**（`Color/Depth/MV/Output`）。NGX 自己管理这些资源的状态；
   我们把它 `ALL → UAV → ALL` 来回切会打乱引擎 feature 的内部跟踪。
3. **一个进程里只能有一个 DLSS SR 实例。** 我们 `CreateFeature(1)` 自建第二个 SR 之后，引擎那个
   feature 就再也产不出正确结果（`EvaluateFeature` 仍返回 1，但输出不再更新，只有重启能恢复）。
4. 求值必须用钩子的 **original** 指针。`GetProcAddress` 拿到的是我们自己的 detour，会递归到栈溢出。
5. 我们的 SR 里必须按上面的契约设 `MV.Scale.*`（否则历史不重投影 → 内容固定在屏幕上）与
   `DLSS.Feature.Create.Flags=3`（否则子矩形输入路径没开 → 竖条纹垃圾）。
6. **`Reset` 无前缀**：`DLSS.Reset` 不被读取；跨存档/跨关卡的时序残留要写 `Reset=1`（一次性）。
   引擎每帧重写 `Color`（P4 已验），所以合成不会形成反馈环；关闭/卸载时仍会把 `Color` 指针还回去。

### 3.3 参数对象的槽位（实测，和 SDK 头文件不一致）

| 操作 | 槽位 | 语义 |
|---|---|---|
| Set | **1** | 指针/资源 |
| Set | **3** | unsigned |
| Set | **6** | float（不是 `ID3D12Resource*`！SDK 头是 1=float、6=资源，**1 与 6 互换**） |
| Get | **8 / 9** | 资源指针（两者都返回同一个，`10..15` 全 `0xBAD00010`） |
| Get | **11** | unsigned（`Width`） |

读资源顺序：**8 → 9 → 14 兜底**，并打印返回值。**禁止盲探测参数对象**（依次写 slot 0..7
可能命中 `Reset`/非预期重载，把参数表清脏 → `nvngx_dlss` 读 `0x10000004A` 崩溃）；
只读探测安全，任何写操作必须先确认槽位语义。

## 4. 我们写入 NR 的参数

创建参数（全部经实测槽位：1=指针/资源、3=uint、6=float；读回 11=uint）：

| 时机 | 键 | 值 |
|---|---|---|
| 创建 | `DLSSNR.Width/Height` | 当前 feature 尺寸（前档 = 渲染尺寸；后档 = 输出尺寸） |
| 创建 | `DLSSNR.ScalingRatio` | 1.0 |
| 创建 | `DLSSNR.Hint.Render.Preset` | `nr.networkPreset`（0 = 默认网络 / 1 = 上一版） |
| 创建 | `PerfQualityValue` / `CreationNodeMask` / `VisibilityNodeMask` | 2 / 1 / 1 |
| 每帧 | `DLSSNR.Color` / `Depth` / `MVec` / `Output` / `Backbuffer` | 引擎资源；`Backbuffer` = 我们的 Output |
| 每帧 | `DLSSNR.{Color,Output,Backbuffer}Subrect` | 0,0 / feature 尺寸 |
| 每帧 | `DLSSNR.{Depth,MVec}Subrect` | 0,0 / guide 尺寸（渲染分辨率，整张 guide 纹理） |
| 每帧 | `DLSSNR.UI / UIAlpha / ControlMask` 及其子矩形 | null / 0 |
| 每帧 | `DLSSNR.MVecScaleX/Y` | guide 尺寸（像素单位）；`nr.mvecScale` 可覆盖 |
| 每帧 | `DLSSNR.Enabled/Style/UseAutoMask/UICorrection/DepthInverted/Reset` | 1 / style / 0 / 0 / 深度约定 / 窗口首帧 1 |
| 每帧 | `DLSSNR.Intensity/LocalTone/LocalStructure/SkinStructure` | 配置值（TRP 默认 1.0） |

类型随运行时分：310.x 的 `Enabled/Style/Reset/DepthInverted/UseAutoMask/UICorrection/Hint.Render.Preset`
是 **int**，尺寸/子矩形是 **unsigned**，强度是 **float**。

**`DepthInverted` 是输入约定，不是画质偏好。** guide 深度是 `d = 1 - near/z`（近处 0、天空 1），
所以必须是 **0**；NXG 的语义（`e = DepthInverted ? d : 1 - d`，正比于 1/视距）与 TRP 的实现一致。
2026-10-29 之前这里写死 `1`（"1=反向 Z"），与实参相反。`nvngx_dlssnr.dll` 的字符串表里确实有
`DLSSNR.DepthInverted`（这个参数会被读）；而对 **DLSS-SR** 而言同一件事是**创建标志 bit 3**
（`nvngx_dlss.dll` 里没有 `DepthInverted` 这个参数名）——见 §9 P8。

固定/未启用项：`SkinStructureStrength`（`-1` 哨兵在 MC 内容上无可辨差异，正式版面板不提供，TEST 保留）、
`UseAutoMask` / `UICorrection`（没有 `ControlMask`/`UI`/`UIAlpha` 输入纹理，写了也是假开关）、
Style 3–7（310.x 上 ≥2 全等于 Cinematic）。

## 5. 数据流与实现

### 5.1 前档（Before upscaling，默认）

```
引擎 Color (linear HDR, 峰值 ~69)
  └─ 编码 pass：Reinhard(x/(1+x)) + gamma 2.2 → 私有 encoded 纹理
       └─ NR evaluate（core feature，cmdlist = 引擎的）
            └─ 合成 pass：TRP Ratio（唯一合成）
                 └─ 把引擎参数对象的 Color 指向我方纹理 → 引擎 DLSS 放大 → 调色 → UI
```

- **编码是必须的**：HDR 直接喂 LDR 特征会"发蓝、发灰"，主体来自**域不匹配**；编码后
  `|NR − 输入|` 平均绝对差从 4.11% 降到 1.48%。
- **Ratio 合成**：取比例/增益再合成，四个旋钮 `whitePoint / transferStrength /
  colourStrength / maxRatio`；`broad / detail` 是宽域/局部变化的分档（1.0/1.0 = 不改）。
  亮部永远取自原图，不取网络输出，所以不会被压平。
- **只有这一种合成**：早期的「增益合成」（`replace=5`，按 `NR_out/NR_in` 乘回原始线性 HDR，
  带 `gainBoost` 放大）已随代码一起删除；「只求值 0」更早删除。`nr.replace` 这个键保留只为
  兼容旧文件 —— 载入时任何值都归一到 6（`config::loadOrCreate()`），渲染侧不再有分支。

### 5.2 后档（After upscaling）见 §7

### 5.3 描述符堆：8 槽，两段互不复用

早期"幽灵地形/手臂"的根因不是合成方式，而是**编码纹理被冻结**：编码 pass 与合成 pass 共用同一个
4 槽描述符堆、各写一次；命令列表先记录后执行，GPU 执行时才读描述符内存，于是编码 dispatch 实际用了
合成 pass 那一套描述符，`gEncodedColor` 只在第一帧被写过。

修复：堆扩到 **8 槽，0–3 给编码 pass、4–7 给合成/解码 pass**，各自绑定自己那一段的 GPU 句柄。
判定手法可复用：把中间纹理按窗口 dump 出来逐字节比较（修复前相隔 11 秒的两个窗口完全相同，
修复后差 41.6/255）。

### 5.4 尺寸与生命周期

- **尺寸变化即重建**（窗口、全屏、超分档都会改渲染分辨率）：`nrEnsureRenderSize` 每个入世帧比一次，
  尺寸没变时两次比较即返回。
- **先建后拆**：新 feature 建成功后才把旧的移进退役队列；反过来每次改分辨率都要重载 264 MB 模型。
- **纹理只增不减**：引擎 Color 是「显示分辨率大小、内容在左上渲染子矩形」，输出/编码/解码都照它的
  desc 分配；只有新尺寸更大才重分配，变小只改子矩形。
- **退役对象等 GPU 空闲再释放**：overlay 的 `ExecuteCommandLists` 钩子拿到游戏直接队列
  （`ui::overlayGameQueue()`），Signal 一个 fence、最多等 3 s；队列未知或超时就留着，下次重建再试
  （泄漏一次比「GPU 还在用就释放」安全）。
- 每会话最多 **64 次**重建，两次重建至少隔 **20 次求值**：动态分辨率每帧变时只延迟新 feature 的创建，
  当前 feature 继续按原 extent 求值；不能在节流期停止求值，否则 20 次门槛本身永远不会到达（EXP-0124/0125）。
- **关闭 NR 会真正卸载**（`nr.enabled=false` + 保存为默认 → `nrUnload()`）：feature、输出、编码/解码
  纹理一起进退役队列，fence 后 Release；编码 PSO/根签名/描述符堆保留。**「应用」不卸载**（只停求值），
  这样调参时来回勾选不必每次重载 264 MB；重新启用走正常创建路径（~0.3 s 模型重载）。

### 5.5 代码结构（2026-12-07 拆分后）

拆分的起因与规则见 [ADR 0006](../decisions/0006-code-split.md)；这里是**当下**的文件地图，
新代码放错地方比写错更贵。公开接口只有一个头：`nr/D3D12Bridge.h`（被 `ui/`、`probe/`、`vv/`、`sr/`
共 16 个文件包含），拆分没有动它，所以调用方与日志文本都保持不变。

| 文件 | 职责 | 备注 |
|---|---|---|
| `nr/D3D12Bridge.h` | **唯一公开头**：`ResourceInfo`/`describe`、`nrSet*`/`nrCreate`/`nrRecord`/`nrUnload` 等对外入口、`PanelStats`/`NrFrameParams`/`SrStats`/`SrEngineStats`、TEST dump 声明 | 新增跨模块函数先想清楚放这里还是放内部头 |
| `nr/NrState.h` / `.cpp` | 全部模块级状态：`NrState`（feature/尺寸/失败记录）、`EngineFrame`、`gParamSlots` 三件套、引擎 Color 交接、编码资源、退役队列、TEST 的 `gFed*` | **状态只在这里定义一次**；其余 TU 只 `extern` 读取 |
| `nr/NgxApi.h` / `.cpp` | 实测 vtable 槽位表、`RuntimeApi`、`paramSet*`/`paramGet*`、`transition()` | 绕过 SDK 头，槽位来自 §3.3 的实测 |
| `nr/NrLog.h` | `nrLog`（inline）、`NR_DEBUG`、`getReason()` 声明 | `NR_DEBUG` 在 release 展开成 `((void)0)` |
| `nr/NrResource.cpp` | `describe()`（COM 指针合法性）、`getReason()`（`nr.result.*` 文案）、`readable`/`inImage` | 没有 d3d12 之外的状态 |
| `nr/NrEncode.h` / `.cpp` | HDR→LDR 编码 PSO 与纹理、`ensureEncoder`、exposure、描述符写入（`writeDescriptors`/`setPassConstants`/`gpuTable`）、`compositeRatio`（TRP Ratio resolve） | 编码与合成同一单元：它们共享同一个描述符堆 |
| `nr/EncodeShader.h` | `kEncodeHlsl`（一份着色器，mode 选编码/合成） | 不在 `vv/` 下，所以门禁只报 out-of-scope、不编译 |
| `nr/NrFeature.h` / `.cpp` | feature 生命周期：`nrCreate`、`nrEnsureRenderSize`、`nrShutdown`/`nrUnload`、extent 数学、退役/释放、重建节流常量、TEST 的 `GetFeatureRequirements` 诊断 | 1171 行，本模块最大单元；再长就按「创建 / 尺寸 / 卸载」拆 |
| `nr/NrRecord.cpp` | **每帧热路径**：`nrRecord`（evaluate + 交接 Color + 合成 + 时间戳）、reset、`nrRestoreEngineColor` | 不要在这里加日志以外的分支 |
| `nr/NrStats.cpp` | 面板快照：`nrPanelStats`/`nrFrameParams`/`srEngineStats`/`srPanelStats` | 只读，跨 NR/SR/时间戳三个子系统 |
| `nr/NrStamps.h` / `.cpp` | GPU 时间戳环：8 槽 × 6 段，harvest 延迟 3 帧，中位数发布 | `ensureStamps` 被创建路径调用 |
| `nr/NrDump.cpp` | TEST-only：读回 staging、BMP 写入、4 槽同帧捕获环 | 整个文件只在 `#ifdef TEST` 下有内容 |
| `nr/SrBridge.cpp` | 引擎 DLSS-SR 的**只读视图**：sizing 回调包装、参数回读、重建/诊断开关 | 不改引擎行为 |
| `nr/SrEngineControl.cpp` | 引擎放大配置的**驱动**：读改 FrameBuilder 的帧上下文、按档位重写请求 | 写引擎状态，只走公开参数路径 |
| `nr/SrState.h` / `.cpp` | SR 侧状态：48 个原子量（回调计数、重建阶段、尺寸/质量回读、日志预算）+ 浮点位转运的 inline 助手 | 与 NR 状态分开，避免 NR 路径拖着 SR 的原子量 |

规则：

- **状态先落 `NrState.h` / `SrState.h`**，函数才搬；否则跨 TU 的符号找不到定义点（ADR 0006 §决策 1）。
- 热路径函数**整体留在一个 TU**（`nrRecord`、`compositeRatio`、`onExecuteCommandLists` 等）：
  本仓库没有 LTO，跨 TU 调用不会内联。
- 新增文案仍然走 `"key"_tr(...)` + 两份 lang JSON（[ADR 0004](../decisions/0004-code-conventions.md)）。
- 拆分后的等价性靠 `flow.py verify` + `--test=y`/`--test=n` 双配置构建 + 字面量多重集比对，
  不靠实机；只有动到钩子注册的批次才补 L1 `smoke boot`。

## 6. 配置与面板

`<模组目录>/config/config.json`，`ll::config`，聚合 struct + `version`（当前 6），
文件缺失/缺键/版本不符 → 自动补默认并回写；写坏 → 记 error 后重写默认，不崩。
载入后 `config::loadOrCreate()` 还会归一化已删除的取值：`replace` 一律 6、
`nrEncode` 只保留 0/1/3（其余 → 3），`compare` 清零（会话内诊断）。
**只在启动时导入**，运行期不读文件（面板的「应用」写内存，「保存为默认」才落盘）。

| 键 | 默认 | 说明 |
|---|---|---|
| `nr.enabled` | `false` | 总开关（面板「神经渲染 → 启用神经渲染」） |
| `nr.runInMenu` | `false` | 出世界后仍运行 NR（面板「神经渲染 → 主界面也运行」）；关 = 出存档即停求值，进世界自动恢复 |
| `nr.placement` | `0` | 0 = 放大前，1 = 放大后；切档重建 feature |
| `nr.replace` | `6` | 只有 TRP Ratio 一种合成；键保留兼容旧文件，载入时任何值归一到 6 |
| `nr.style` / `intensity` / `localToneStrength` / `localStructureStrength` | 0 / 1 / 1 / 1 | 网络风格与强度 |
| `nr.skinStructure` | `1.0` | `-1..2`；MC 内容上无可辨差异，正式版面板不提供，TEST 保留 |
| `nr.inputPercent` | `100` | NR 工作尺寸 = 渲染尺寸 × 50/66/100，guide 仍全分辨率 |
| `nr.networkPreset` | `0` | 0 = 默认网络，1 = 上一版（创建时生效，需重启） |
| `nr.modelFile` | 空 | nr-runtime 里的模型文件名；下次启动落到 exe 目录 |
| `nr.compare` / `compareSplit` | 0 / 0.5 | 分屏对比合成：编码侧已实现，但**面板与热键都没有入口**，且 `Config.cpp:31` 在载入时清零——正式版等于不提供（2026-12-08 复查） |
| `nr.adaptiveExposure` / `exposureBias` | false / 0 | 自适应白点 + EV 偏置 |
| `nr.broad` / `detail` | 1 / 1 | Ratio 合成的宽域/局部分档 |
| `nr.whitePoint` / `transferStrength` / `colourStrength` / `maxRatio` | 1 / 1 / 1 / 2 | Ratio 合成旋钮 |
| `nr.mvecScale` / `nrEncode` | `-1` / `-1` | <0 = 自动（MV 用 guide 尺寸 / TRP 的 sRGB+肩部编码 3）；`nrEncode` 只认 0/1/3，其余载入时归一到 3 |
| `nr.depthInverted` | `-1` | -1 = 跟随引擎 |
| `nr.sweep` | 0 | TEST 探针：1 = Style 轮换，2 = Enabled 冻结测试，3 = SkinStructure −1/0/1；release 构建把这些分支编译掉（手改也不触发） |
| `nr.resetEveryFrame` / `srResetEveryFrame` | false | 诊断用，每帧清历史 |
| `nr.paramLog` | false | TEST 构建才有效：记录引擎 NGX 参数写入 |

面板热键（`ui.*Keys`，`Config.h` 的默认值）：`End` 面板、`[` NR 开/关、`]` 重置 NR+DLSS 历史、
`F2` 截图。热键是可重绑的**组合**，空数组 = 玩家主动解绑。

## 7. 位置轴：Before / After upscaling

### 7.1 两档语义

| | 前 NR（Before，默认） | 后 NR（After） |
|---|---|---|
| 输入 | 引擎 `Color`（渲染分辨率，linear HDR） | 引擎 `Output`（输出分辨率，引擎 DLSS 刚写完） |
| NR 工作尺寸 | 渲染分辨率（可 ×50/66/100） | **输出分辨率**（默认 100%） |
| guide | `Depth`/`MVec` 渲染尺寸，`MVecScale` = 渲染尺寸 | 同左（guide 比 color 小） |
| 结果去向 | 合成后改引擎参数对象的 `Color` 指针 | 合成后 `CopyTextureRegion` **写回引擎 `Output`** |
| 之后谁接手 | 引擎 DLSS 放大 → 调色 → UI 合成 | 引擎调色 → UI 合成（不再放大） |
| 成本（1440p） | 3.5 ms @1485×835；66% ≈1.5、50% ≈0.9（预期） | **9.78 ms @100%**；66% ≈4.6、50% ≈3.0（估算，P3 未开工） |

- 「拷回」的等价物：前档没有真的拷回放大器输入，而是换指针（Route A），对放大器是同一件事，
  且不碰引擎资源。
- 「接管最终图像」的边界：Bedrock 的调色与 UI 合成在 SR **之后**，所以我们接管的是**调色前的
  最终 HDR 图**，调色/UI/Present 仍归引擎——这正好符合「UI 不被 NR 处理」，也是阶段 3 FG 要的
  HUD-less 源。

### 7.2 为什么后来敢重开 After 档

旧结论是「不做」（旧 [G §4](../archive/2026-10/G-nr-customization-plan.md)：要接管 `EvaluateFeature` 输出、UI 合成与 present；旧 [K §3.5](../archive/2026-10/K-trp-feature-gap.md)：成本 4 倍）。
**判据变了**：RCAS 锐化已经在引擎 `Output` 上做过 `ALL → COPY_SOURCE → COPY_DEST → ALL` 往返，
两次实机画面正常、窗口缩放不崩 ⇒ After 只需要「读 `Output` + 写回 `Output`」，**不需要接管 UI 合成与
present**。于是它从「结构性不可做」降级为「一个待探针回答的契约未知」：guide（渲染分辨率）比
color（输出分辨率）小，310.x 运行时接不接受。

### 7.3 P0 探针结论（离线，`ngx_probe --after`）

走 core 的 `CreateFeature(0x12)`（和模组同一条路径），`R16G16B16A16_FLOAT`，两帧求值：

| 变体 | color/output | guides | MVecScale | create/eval | 输出 mean | 跨帧 meanAbsDiff |
|---|---|---|---|---|---|---|
| before（对照） | 1485×835 | 1485×835 | 1485×835 | 1 / 1,1 | 0.802 → 0.825 | 0.130 |
| after-guide | 2560×1440 | 1485×835 | 1485×835 | 1 / 1,1 | 0.768 → 0.793 | 0.169 |
| after-output | 2560×1440 | 1485×835 | 2560×1440 | 1 / 1,1 | 0.768 → 0.787 | 0.166 |

⇒ **`color > guide` 的 after 契约成立**，不需要 O1（自升采样 guide）或 O2（降采样）；
两档 `MVecScale` 的 frame1 输出不同 ⇒ 运行时确实消费它，默认取 **guide 尺寸**（TRP 310.x 契约同款）。
补测：模组真实参数组合（非前缀 `Width/Height` = guide、`DLSSNR.Width/Height` = feature）与首轮探针
逐位相同 ⇒ 运行时不吃那两个非前缀键。

### 7.4 实现要点

- `nr.placement`：0/1 互斥，同一帧只跑一个；后档 `DLSSNR.Color` = 引擎 `Output`（display），
  `Depth/MVec` = 渲染尺寸 guide；`Width/Height` = 输出尺寸 ×100%；Color/Output/Backbuffer subrect =
  输出尺寸，Depth/MVec subrect = guide；`MVecScale` = guide。
- 后档求值在引擎 `EvaluateFeature` 返回 1 之后、RCAS 之前（顺序固定 `NR → RCAS`）。
- 写回：`ALL → COPY_DEST → ALL`，用 **`CopyTextureRegion` + `D3D12_BOX`**（私有纹理只增不减，
  窗口缩小时 `CopyResource` 的等尺寸约束不成立）。
- 切位置：重建 feature（先建后拆）+ NR/引擎双侧 `Reset` + 合成渐入；0→1 前先把引擎 `Color` 指针还回去。
- 失败：after 创建/重建被拒 → `afterFallback`，回落 before（core→runtime 完整梯子）并保持旧 feature；
  `Output` 缺一帧跳过该帧；`Output` 非 RGBA16F → 回落并写 `nr.warn.afterFallback`。回落是本会话的。
- 面板：位置两档 + 成本提示；诊断页回读位置 / NR 处理尺寸 / guide 尺寸。

### 7.5 验收状态（2026-10-24 21:45–21:47，主目录 TEST 构建）

- 重建成功：`特征 1485x835 → 2560x1440（placement after，域 2560x1440，guide 1485x835，100%，第 1 次重建）`。
- 窗口 #1（240 帧）：NR median **9.782 ms**（evaluate 9.229 / encode 0.115 / composite 0.427），
  引擎 DLSS 1.841 ms；`evaluate` 无失败、无回落、无崩溃。
- dump：`color_ref` vs `nr2` mean 6.98/255（NR 确实改了画面）；`fed` 与 `base`（写回之后抓）逐字节相同
  ⇒ 写回成功。
- **未显式跑**：分屏对比、快速转视角鬼影、窗口缩小/内部分辨率切换——release 里继续观察；
  出现鬼影/花屏按 §11 处置。
- release 已部署主目录（DLL SHA-256 `fd90f578…`）；TEST 备份 `.bak-test-placement`，
  改动前备份 `.bak-before-placement`。

### 7.6 VV 路径（2026-10-29，EXP-0083 → EXP-0085）

VV 不加载引擎 NGX，但 VV 的 DLSS-SR 自己有一个 `Init_ProjectID` 会话。NR **完全由 RT 探针的
`ngxEvaluateDetour` 驱动**：它在 VV 的 DLSS evaluate 上看到参数对象里的
Color/Depth/MotionVectors/Output/Width/Height，于是用同一个会话 `nrCreate`，之后每帧
`nrEnsureRenderSize` + `nrRecord`，再调用 original DLSS。创建/求值用的是
`gNgxCreateOriginal`/`gNgxEvalOriginal`，所以 NR 自己的 evaluate 不会再次进入 detour。

- VV 侧**没有 NR 编排**：只把 prep 的 color/depth/MV 留在 `ALL_SHADER_RESOURCE`，其余交给
  detour；NR 的输入是 VV 的 RGBA16F/R32F/RG16F 私有纹理，输出 `gDecodedColor` 再交给 DLSS，
  `arg10` 输出路径不变；
- `nr.enabled` 门控，`nr.placement`（before/after）与 `nr.inputPercent` 在 VV 下同样生效；
- 失败/未合成时 detour 不改 `Color`，DLSS 读回 `colorHalf`（整帧无 NR）；
- **已知限制**：合成纹理「只增不减」，窗口缩小后大于 render size，而 VV 的 DLSS 不设 Color
  subrect；固定尺寸之外的 resize 行为未验证。

第一版曾在 VV 里自己调 `nrRecord`，与 detour 同一帧跑两次：固定描述符槽被后一次覆盖，
第二次又以 `gDecodedColor` 为 base 自反馈，画面数帧内全黑（EXP-0083）。修复是删掉 VV 侧
编排，只留 detour 这一份 NR 代码。详见 [vv.md §36](vv.md)。

EXP-0085 又暴露两条 NR 侧问题（均已修）：

- **退出崩溃**：`nrShutdown()` 曾在 `vv::sr::release()` 之后把已释放的 `colorHalf` 写回
  参数对象，下一帧 DLSS evaluate 在驱动里崩。退出路径不再回写 `Color`；`nrUnload()`（渲染
  线程）仍保留回写。
- **周期性闪动**：detour 曾在每个 600 次求值的诊断窗口起点发 `DLSSNR.Reset=1`，NR 历史
  每 ~12 s 被清空。窗口起点不再 reset；换世界时用 `nrRequestReset()` 做双侧重置。
- **移动才闪（MV 单位）**：`nrRecord` 默认把 `motionVectorScale = width/height` 当归一化
  MV；VV 的 `mvRg32` 已是像素（`MV.Scale=1`），而且 unprefixed `MV.Scale` 会被写成
  `guideWidth/Height`，连带 original DLSS 也按 1280× 重投影。现在 detour 从参数对象读
  `MV.Scale.X/Y` 传给 `nrRecord`，unprefixed 写同一个有效值；方向仍为 current→previous。

**EXP-0088 通过**（2026-10-29）：`[nr] MV scale 1.000,1.000 (guide 1280x720)`，用户确认
移动无闪动、退出不崩。NR 在 VV 的接入到此可用；`nr.enabled` 仍是 opt-in。

**EXP-0147/0148（2026-10-31）**：诊断窗口与一次性 `color_dump`/`output_dump` 会在 dump 帧
造成可见的「画面缩小、右侧/下方黑边」闪动。dump 对 Color/Output 做 `transition → copy →
transition` 时假定 `ALL_SHADER_RESOURCE`，并在渲染线程阻塞写 BMP。实测三次闪动逐次对上
窗口 #0 的 dump 风暴、`color_dump` 写出、`output_dump` 写出；全部 dump 关闭后站定与移动
均不再闪（注入保持 1:1）。`kNrDumps = false` 现在是默认；要重新启用 dump，先把
transition 的 StateBefore 换成资源的真实状态再验证。

## 8. 已完成 / 未完成

### 8.1 已完成

| 批次 | 内容 | 状态 |
|---|---|---|
| 批 1 | `Replace=6` 接通、参数回读、SkinStructure（→ 正式版隐藏）、网络预设、NR 热键、分屏对比、分阶段计时 | ✅ |
| 批 2 | 输入缩放 50/66/100（fail-safe 回 100）、HueGuard、broad/detail、失败求值不参与合成 | ✅ |
| 批 3 | 运行时模型选择、自适应曝光（1×1 白点 + 归约 pass）、求值失败计数 | ✅ |
| 批 4 | 位置轴 Before/After（P0 探针、P1 实现、P2 顺序与回读、P4 收尾） | ✅ 实机主路径通过，release 已部署 |

### 8.2 未完成 / 暂缓

| 项 | 原因 | 重新评估的触发条件 |
|---|---|---|
| ④ 隔帧（Model rate，3–4 天） | 需 MV+depth 重投影 + change 合成两个新 pass，鬼影风险中高；输入缩放落地后 NR 已 ~1 ms | 输入缩放后 NR 仍 >2 ms，或要把「100% 内部分辨率 + NR」变常驻 |
| ⑦ 稳态网格（1–2 天） | NR 参数表没有 jitter 输入，只能在自己降采样里反抖；且要在发布版装 `SetF` 钩子抓 `Jitter.Offset`。EXP-0134 已做 TEST A/B：天空植被 raw NR `Δ(R-B)` 开 −7.280 / 关 −7.571，**不是色移主因** | 仅在其他画质指标证明 jitter 确实让画面糊时；不为色调问题重开 |
| After 档 P3（66/50 降本档） | 等拍板 | 后档 9.78 ms 的卡顿不可接受时 |
| After 档观察项 | 分屏 / 快转鬼影 / 窗口缩放未显式跑 | 出现鬼影或花屏时按 §11 处置 |
| P7 自适应曝光回读探针 | 肉眼无差异；结构上 Ratio 合成让白点对最终亮度基本抵消 | 要做「可测量」的验收时，先加 1×1 白点纹理回读 |
| Style 3–7 / 原始 HDR 直喂 / 多 pass / 对象遮罩 | 见 §10 | 不做 |

## 9. 探针记录（结论）

| 编号 | 问题 | 结论 |
|---|---|---|
| P1 | 310.9.16 是否接受 `SkinStructureStrength=-1` | 三档都返回 1，但 MC 内容上看不出区别；TRP 把它和自动皮肤遮罩配对，我们没有皮肤分类 ⇒ 正式版不提供该滑条，TEST 保留 |
| P2 | 网络预设 0/1 是否真换网络 | 是。默认网络 evaluate 中位数 3.18/3.47 ms，上一版 5.85/5.84 ms（**慢 80%**）；默认仍 0 |
| P3 | 分屏对比两半是否公平 | 左半与引擎原图**逐字节相同**（max=0），右半 mean 2.6/255、36% 像素变化；w0 是加载帧（全黑）不能当结论 |
| P4 | 引擎是否每帧重写 `Color` | 是。整局没有出现"Color 仍是我方纹理"的 warn；加载帧参数对象给的是引擎自己的资源 ⇒ 合成不形成反馈环 |
| P5 | `Replace=6` 与 5 的画面差异 | 用户拍板默认 **6（TRP Ratio）**；删除「只求值」模式，不做配置迁移。2026-10-29 追加：用户拍板「增益合成删了，只留 TRP」，`replace=5` 与 `gainBoost` 一起从代码里删除，旧文件在载入时归一到 6 |
| P6 | 小 feature + 全分辨率 guide | 实机四条验收通过：创建日志/诊断回读/三行计时/画面正常 |
| P7 | 自适应曝光是否让室内外一致 | 用户反馈肉眼无差异；结构性原因见 §8.2，**搁置**，等白点回读探针 |
| P8 | 深度的正反向（`near/(1−d)` vs `DepthInverted`） | **非反向（flag=0）**。① TAA context 的 VP 反推 `z_ndc = 1.0010 − 0.1001/d`（near=0.1、远平面无穷）⇒ 近 0 远 1；② 60 份 `sr_depth_*_fmt44` dump：天空恒 1.000000、地面 0.9979–0.9996 随距离单调；③ 引擎自己的 SR 创建标志=3（bit3=0）。而 SR runtime 的字符串表里**没有** `DepthInverted` 参数（正对照 `Jitter.Offset.X`/`MV.Scale.X`/`DLSS.Feature.Create.Flags` 都在）⇒ EXP-0041 改的是死键；真凶是 VV 的创建标志 `11`（=IsHDR\|MVLowRes\|**DepthInverted**，注释误标成 AutoExposure=1<<6），NGX 创建日志写着 `Depth Inverted 1`。证据：`docs/agent/evidence/depth-flag-EXP-0109-scan.txt`、`depth-flag-EXP-0109-ngx-create.log` |
| P9 | 看天空时植被冷移在哪一级形成 | EXP-0131 同帧四级 dump：raw NR 已形成，Ratio 非起点；EXP-0133 Reset 前后 −6.894/−7.414，历史非必要条件；EXP-0134 稳态网格开/关 −7.280/−7.571，jitter 非主因；EXP-0135 离线重放同一 `color_ref` + 合成 depth/MV 仍 −7.225（游戏 −7.284）⇒ **style 0 对当前编码颜色内容的固有响应**，不是固定颜色公式、Ratio、历史或 jitter 翻译错误。证据：`2026-11-15-EXP-013{1,3,4,5}-*` |
| P10 | TRP 源路径（runtime 自导出 + module-path hook）在旧卡上能否 create 并出图 | 5070 上 Standard 310.8 与 310.9.16 均 `CreateFeature(0x12)=0x1`；`--no-hook` 对照 `Init_Ext=0xBAD00002`。**4070 SUPER（0x190）离线 evaluate 成立**（r=0.722，[demo](../agent/evidence/2026-12-09-nr-eval-demo-4070.log)）；**游戏内也成立**：hook 2 槽、`Init_Ext=1`、`NR 功能已创建（1408x885）`、`evaluate n=62 dropped=0`，且 310.9.16 在同一台机器上被 runtime 拒（`0xBAD00001`）。（此句为 12-09 上午的探测时点；同日 06017a4 起 40 系默认铺 310.8，见 §2.1。）工具：`_local/tools/selfcheck/`、`_local/tools/nreval/`。证据：[5070 create](../agent/evidence/2026-12-09-nr-trp-selfcheck-5070.log) / [4070 create](../agent/evidence/2026-12-09-nr-trp-selfcheck-4070.log) / [5070 eval](../agent/evidence/2026-12-09-nr-eval-demo-5070.log) / [4070 eval](../agent/evidence/2026-12-09-nr-eval-demo-4070.log) / [5070 开关-改窗口](../agent/evidence/2026-12-09-nr-ingame-toggle-resize-5070.log) / [4070 游戏内](../agent/evidence/2026-12-09-nr-ingame-4070.log) |

## 10. 不做（结构性，逐条给理由）

| 选项 | 为什么不做 |
|---|---|
| 多 pass（2–5） | 每多一 pass 就是 +3.5 ms；我们预算比 Skyrim 紧 |
| 对象遮罩（手/装备/人形/生物） | 要在 RenderDragon 里逐 draw 分类 + 深度预通过重放，周级工作量；NR 在 MC 的增量只有 1.5–2.5%，投入产出不成立 |
| `UseAutoMask` / `UICorrection` | 需要 `ControlMask` / `UI` / `UIAlpha` 输入纹理，我们显式传空；写了也是假开关 |
| Peripheral compression / Combined preparation | 是 TRP 两条自家 prepare pass 的优化；我们只有一条编码 pass，没有可合并的对象 |
| 天气/时段预设、战斗降 pass、返回延迟 | MC 没有对应概念；1 pass 也没什么可降 |
| Style 3–255 | 310.8 / 310.9.16 上 style ≥2 输出全部等于 Cinematic（TRP 源码注释），开放到 255 是假选项 |
| `.trpk` / INT8 / MFG 解锁 | 逆向 patch `nvngx` 内核，法律与稳定性风险高（[decisions/0002](../decisions/0002-no-kernel-patching.md)） |
| HDR 输出 / 输入是线性 HDR 的显示链 | 输出链（交换链 + UI 合成）不归我们；我们只有"线性 HDR → 显示域编码"这一层 |

## 11. 风险与处置

| 风险 | 表现 | 处置 |
|---|---|---|
| After 写 `Output` 与引擎后续 pass 打架 | 花屏 / 冻结 | RCAS 已证明可行；失败自动关 After 并回落 Before，不留死状态 |
| 切位置时历史错位 | 拖影 / 重影 | 切位置强制双侧 `Reset=1`，切换后首帧不合成 |
| NR 历史建立在「已放大」的图像上 | 快速转视角出现鬼影 | 验收单列一条；严重则加「移动时降低合成强度」作为收尾项 |
| 100% 成本 ≈9.6 ms | 帧率明显下降 | After 档的固有代价；P3 给 66/50 降本档，面板直接显示成本 |
| 描述符堆共用 / 纹理冻结 | 画面里出现不存在的地形/手 | 编码/合成各用一段堆槽（§5.3）；用 dump 逐字节比较判断中间纹理是否在更新 |
| DLSS 实例冲突 | 引擎 SR 输出冻结 | 不建第二个 SR feature（[sr](sr.md) §2） |

## 12. RR 地基（阶段 4，不做但留判据）

RR = NGX feature **13**（`0x0D`），runtime `nvngx_dlssd.dll`，参数 `DLSSD.*` + `DiffuseAlbedo` /
`SpecularAlbedo` / `Normals` / `Roughness` / `DiffuseHitDistance`。Skyrim/TRP 结构上不可能有 RR
（光栅化，没有 noisy radiance），所以「TRP 没有、无参考」是必然的。

Mac 1.26.32 全符号 IDB 实测：RenderDragon 的 RT 降噪集中在一个函数里

```
dragon::framerenderer::drawcommands::doAllRayTracing(
    ComputeCommandContext&, unsigned short, RayTracingFeatureConfiguration const&,
    RayTracingResources const&, ServerResourcePointer<ResolvedMaterialResource>,
    span<RtLightInfo>, span<uint>, unsigned, unsigned)
```

- Mac base `0x10b72e700`，大小 `0x1746`；引用 `TemporalDenoising`、`FinalizeDenoising`、
  `AdaptiveDenoiserCalculateGradientsInline`、`AdaptiveDenoiserGenerateReferenceInline`；
- `RayTracingResources` 持有 `Diffuse2Denoised` / `DiffuseChroma2Denoised` / `Specular2Denoised` /
  `AdaptiveDenoiserGradients{0,1}` / `AdaptiveDenoiserReference` / `AdaptiveDenoiserPlaneIdentifier`。

三条结论：

1. **引擎自带降噪** ⇒ 引擎的 `DLSSD.*` 参数位全 0 是「引擎不用 RR」，不是「没写完」；
2. **RR 的插入点不是 `SetPtr("Color")`**：现在的 Color 是降噪之后的 DLSS 输入，喂给 RR 只会双重降噪；
   真 RR 要 `doAllRayTracing` 内部的噪声 radiance + G-buffer ⇒ 与 NR 是两条独立路线，**不复用注入点**；
3. 这些地址来自 Mac/Metal 版，Windows 1.26.51 必须按字符串 / RTTI 重新定位。

**决定性判据**（1–2 天可在 IDB 里答掉）：能否拿到 `RayTracingResources`（或它背后的噪声 radiance /
G-buffer）。答不上来 ⇒ RR 不可做，NR 就是本平台唯一的神经渲染路线。

## 13. 参考

- 旧 `D`（NR 事实权威，807 行实测记录）：[archive/2026-10/D-rt-dlss-nr-plan.md](../archive/2026-10/D-rt-dlss-nr-plan.md)
- 旧 `L`（批次、验收、探针全文）：[archive/2026-10/L-nr-remaining-plan.md](../archive/2026-10/L-nr-remaining-plan.md)
- 旧 `N`（位置轴路线与验收）：[archive/2026-10/N-nr-placement-plan.md](../archive/2026-10/N-nr-placement-plan.md)
- 旧 `G`（TRP 客制化逐项推理）：[archive/2026-10/G-nr-customization-plan.md](../archive/2026-10/G-nr-customization-plan.md)
- Windows 定位与 NGX 参数读取全过程：[research/2026-10-22-windows-probe.md](../research/2026-10-22-windows-probe.md)
- 引擎侧 SR 参数契约与 SR 控制：[sr](sr.md)；TRP 对照：[trp](trp.md)
- 工具（不进 mod 仓库）：`D:\Documents\NeuroDragonWorkSpace\tools\ngx_probe.cpp`（含 `--after`、`--sizes`、`--sr`）
- 模型来源：`E:\V12\MO2\mods\DLSS5+6倍帧生成\SKSE\Plugins\TheosRenderPipeline\NVIDIA\nvngx_dlssnr_310.9.16.dll`
  （复制到 exe 目录并**改名**为 `nvngx_dlssnr.dll`）
