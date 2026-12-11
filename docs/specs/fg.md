# FG：VV 线 DLSS-G 帧生成

> **状态（2026-12-07）**：F0–F4 与正式 2–6x 已完成接口、回归与画质实跑，C0–C5 的判据与证据见
> §6「正式 2–6x」；4x 矿车拐弯鬼影的主因（翻转帧用上一帧车体变换）已定位并补偿进 release 路径（EXP-0255–0260），
> 但**未彻底消除**：0.3.0 发版验收 4x 骑矿车直行 + 拐弯，用户结论「矿车鬼影没有彻底修复」，
> 作为已知限制发布（EXP-0326），C5 不再视为完全达成。
> 仍有一项**没有任何实机样本**的路径：倍率切换被运行时拒绝后的回退（本机 2–6x 全部被接受，
> `rollback=1` 只有代码路径），实现与日志按「原样记录」写，不把「未触发」当已验证（§4.2）。
>
> **运动矢量对照（EXP-0229，EXP-0276 接入面板，2026-12-08 收回 TEST）**：FG-only MV 对照放在
> 「性能与诊断」的「帧生成测试」折叠区内，**只在 TEST 构建出现**；正式版保留后端与 `fg::diagnostic`
> 状态机，但不给玩家入口（正式版该折叠区只有运动矢量清理一项）。默认 Original，切换立即生效、
> 不保存、30 秒自动恢复。Copy control 全图原样复制；Zero/Negate/+32px X/+32px Y 只改变
> 屏幕下方 40% 的 FG MV，SR 输入不变。对照可以在面板中提前结束；资源准备失败时继续使用传入的运动矢量。
>
> **路线选择**：**VV + DLSS-G + Streamline**，公开接口提供 2–6x，实际可选范围受运行时上限约束；RT 线后排。
> **呈现语义**：按用户决定，**FG dispatch 放在全部游戏 UI 合成之后、原始 Present 之前**。
> pre-UI 只负责保存 hudless 与准备 Depth/MV，不在那里执行生成或呈现。
>
> 本文是当前 FG 的唯一实施依据。RenderDragon 的通用帧结构见 [renderdragon](renderdragon.md)，
> VV 的 SR 输入与资源桥见 [vv](vv.md)，Present 面板设施见 [ui](ui.md)。

## 0. 一句话

复用 VV 已验证的 Depth/MV 与 D3D12 注入链，在 P3/P5 保存最终 LDR hudless，
在 **P6 `flip()` / DXGI `Present`** 执行 DLSS-G dispatch；先解决交换链创建时机，
再标记输入，先验证固定 2x，再开放运行时支持的 2–6x 倍率。

## 1. 决策与边界

### 1.1 先选 VV，不先选 RT

| 维度 | VV 线 | RT 线 |
|---|---|---|
| D3D12 颜色 / Depth / MV | 已有并实机验证；SR 使用 `depthR32`、像素单位 `mvRg32` | 引擎 NGX 参数可直接给原生资源，省去 bgfx 桥 |
| 命令列表注入 | 已有 R3 注入与提交边界 | 有 NGX evaluate 钩子，但没有 VV 的同一套帧图注入边界 |
| 26.51 RE 状态 | TAAU、`arg10`、MV 语义与下游消费已定位 | RTX `frameImpl` 在 Windows 26.51 仍未解析 |
| FG 共同缺口 | Streamline、交换链创建、UI 后调度、hudless、输入生命周期 | 相同 |
| 结论 | **复用面最大，先做** | 等 VV 的呈现层打通后再复用 |

RT 的“资源更直接”不足以抵消新的帧渲染器和 UI 边界 RE；两条线最困难的交换链与帧节奏工作相同。

### 1.2 基础范围与正式倍率

- **默认关闭**：`fg.enabled = false`（2026-12-11，用户：安装后默认与原版一致，NR / VV 超分替换 /
  FG 都要手动开启）。此前默认 2x，装完第一次启动就多生成一帧；`kDefaultFgEnabled` 与
  `Config.h` 末尾的 `static_assert` 一起把这条钉住。已有 `config.json` 里的值不受影响。
- **世界门**：`fg.enabled` 只表示「世界内要不要」。没有 level（主界面/加载）时默认
  停止请求 DLSS-G 并把它置回 off，不再保持「请求着但空转」；`ClientJoinLevelEvent` 后自动恢复。
  `fg.runInMenu`（默认 `false`，2026-12-11 用户）打开后主界面也保持请求。
- 固定 2x 基线：`numFramesToGenerate = 1`。
- 正式功能开放 2–6x：总呈现倍率为 N 时 `numFramesToGenerate = N - 1`；默认 2x，
  配置随“保存为默认”持久化，运行时按 `numFramesToGenerateMax + 1` 限制实际可选范围。
- Streamline 加载 DLSS-G、Reflex、PCL；Reflex Low Latency 随 FG 开启。
- 帧生成页「呈现与延迟」组随「应用」生效，不是立即生效的诊断项。
- **低延迟（Reflex）是开关，不是帧生成的第二档**：`fg.reflex` 0/1 对应 `sl::ReflexMode::eOff / eLowLatency`，不开帧生成也能单独生效：有有效 token 且 Reflex 接口就绪时，每个真实 flip 在 PresentEnd 后调用一次 sleep。
- 帧生成**必须**启用 Reflex，所以打开帧生成时它自动打开并随「应用」保存：那一行显示为开、不可点，标签后的「!」说明原因。界面不给一个点了没用的「关」，也不靠「存着开、显示灰」保留偏好——面板显示的就是运行的。`eLowLatencyWithBoost` 已退役：2026-12-08 实测运行时接受该请求（`[fg] Reflex requested=2 result=0 active=2`）、无可感知变化，本产品也无从读回驱动是否应用。
- **垂直同步**只作用于本模组生成的帧：钩子只能重定它自己生成的那几帧，其余帧由游戏自己决定。因此帧生成关闭时该偏好为 false（存下的就是 false，不是"存着开、显示灰"），开启后才能打开；开启且运行时报告支持时，代理透传游戏请求的间隔，正间隔清除 present tearing 标志；无效输入帧透传。实验步骤见 [VSync 与 Reflex 对照](../research/2026-12-08-vsync-reflex.md)。
- 两项都受运行时能力约束，所以能力是三值（`streamline::Support::Unknown / Yes / No`）：设备未就绪或帧状态查询未成功时为 `Unknown`（面板写「进入世界后由运行时报告」），运行时明确拒绝时写一句可操作的说明（Reflex 无接口 = fg-runtime 文件版本不对）。不可用的控件变灰，标签后的「!」给出同一句话。
- 面板**不**读回延迟模式与呈现方式（2026-12-08 用户决定）：那两行只是复述上面的开关，唯一的增量是运行时实际接受的值，而它与开关不一致时读起来像自相矛盾。实际接受值与转发结果仍在日志里（`[fg] Reflex`、`[fg] vsync`、`[fg] state`）。
- 先支持 VV 世界内渲染；菜单、加载帧和无有效世界输入时直通。
- 失败时恢复上一组已接受的模式与倍率，或关闭 FG 走原始 Present，不以黑屏、重复帧或旧输入继续运行。

**仍不在范围**：动态自动倍率、FSR-FG、XeFG、RT 线、绕过运行时上限的驱动内核补丁、
`.trpk`/INT8/MFG 解锁。既有禁令见 [decisions/0002](../decisions/0002-no-kernel-patching.md)。

## 2. 外部代码给出的契约

调查版本：

- RTXPT：`303b408ab81790a5051abd7573830b7a4112eb8e`（v1.9.0），Streamline 2.14.16。
- OptiScaler：`e57377fc75831d5c2fbb58d6a057a75702d78a95`（2026-10-28）。
- 两个本地检出的相关子模块/DLL 均未完整落地，不能把“源码存在”当成“运行时已可加载”。

### 2.1 RTXPT：算法与每帧顺序

本机路径：`D:\Documents\RTXPT`。

- `Rtxpt/Sample.cpp:2397`：设置 `DLSSGOptions`，查询 `DLSSGState`、实际呈现倍率和输入完成 fence。
- `Rtxpt/Sample.cpp:3160`：在 tonemap 后、UI 前复制 `PreUIColor`。
- `Rtxpt/Sample.cpp:3663`：设置相机、jitter、深度方向、MV scale、reset 等常量。
- `Rtxpt/Sample.cpp:3714`：标记 Depth、MotionVectors、HUDLessColor。
- `Rtxpt/Sample.cpp:2865`：下一帧重写输入前等待 `inputsProcessingCompletionFence`。
- `Rtxpt/SampleUI.h:180`：FG 开启时关闭普通 Vsync/FPS limiter，帧节奏交给 FG/Reflex。

### 2.2 OptiScaler：交换链与资源生命周期

本机路径：`D:\Documents\OptiScaler`。

- `OptiScaler/framegen/dlssg/DLSSG_Dx12.cpp:78`：创建交换链前升级 Streamline factory，
  启用 DLSS-G，并加入 `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`。
- 同文件 `:599`：Depth/MV/Hudless 通过 `slSetTagForFrame` 按帧标记，
  区分 `eOnlyValidNow` 与 `eValidUntilPresent`。
- `OptiScaler/hooks/FG_Hooks.cpp:1157`：FG dispatch 位于原始 Present 之前。
- Resize 必须保留创建期添加的 tearing 标志，否则 DXGI 可拒绝尺寸变更。

OptiScaler 是 GPLv3 项目。本文只把它当行为参照；若要直接复制实现，先确认许可与发布方式，
不默认把它的全局钩子、资源追踪和 UI 系统一起搬进 NeuroDragon。

## 3. Mac / Windows 的 UI 后点位

### 3.1 Mac 1.26.32 已有符号

| 点位 | 地址 | 判断 |
|---|---:|---|
| `bgfx::mtl::RendererContextMtl::flip()` | `0x10b850b20` | **P6，推荐**。全部游戏 UI 后、真正 Present 前，每帧一次 |
| `DefaultUIRendererCompositorStage::postRender()` | `0x1040be980` | 不是最终边界；函数内部仍遍历 UI mesh 并绘制，返回也只代表该 stage 完成 |
| `GameRenderer::renderCurrentFrame()` | `0x1040c74c0` | 可做粗粒度尾部钩子，但不如 `flip()` 精确 |
| `FrameBuilder::endFrame()` | 虚调用 | 太早，后面还有 UI compositor stage |

证据：[renderdragon-passmap §7.5](../research/2026-10-22-renderdragon-passmap.md)。

### 3.2 Windows 26.51 对应关系

Windows 使用 bgfx D3D12 后端，语义对应 `bgfx::d3d12::RendererContextD3D12::flip()`。
第一版可以直接复用现有 DXGI `Present/Present1` 钩子执行 FG dispatch，避免为调度再解一层 bgfx；
交换链创建仍必须单独处理。

**输入标记与 FG dispatch 是两个位置，不要合并：**

```text
VV 渲染期：准备 / 标记 Depth、MV
P3/P5：保存 tonemap 后、UI 前的最终 LDR hudless
引擎 UI 合成
P6 flip / Present：FG dispatch → 原始 Present
```

如果只把 UI 后的最终帧当唯一颜色输入，链路实验可以做，但 HUD、准星和文字可能插值变形或闪烁；
正式路径仍保留 pre-UI hudless。

## 4. 当前已确认与未解决

### 4.1 已确认

- VV 的 DLSS-SR 已跑通，自有 D3D12 资源、引擎 MV、命令列表和提交边界可复用。
- `arg10` 是 tonemap 前的 HDR 中间面，**不是** RTXPT 的 `PreUIColor`，不能直接当 hudless。
- UI 在 SR 后合成；Mac 的 P6 `flip()` 是明确的 UI 后呈现边界。
- 现有面板已有 `Present/Present1/ResizeBuffers*` 与游戏 direct queue。
- 现有 NGX 日志出现过 `nvngx_dlssg.dll doesn't exist in any of the search paths`；
  驱动目录里存在文件不等于 NGX/Streamline 的搜索路径能找到它。
- 2026-10-30（EXP-0119）：模组 `load()` 早于游戏创建 swapchain（probe install t=11.07 s，
  游戏 `CreateDXGIFactory1` t=14.25 s，`CreateSwapChainForHwnd` t=15.42 s，首次 flip t=15.47 s）；
  创建请求 = 2560x1494、3 buffers、`FLIP_DISCARD`、`flags=0x42`
  （`ALLOW_MODE_SWITCH | FRAME_LATENCY_WAITABLE_OBJECT`，**没有 `ALLOW_TEARING`**）；
  首次 Present 时后缓冲已是 2560x1600（创建后、面板装钩子前发生过一次尺寸变化）。
  `enable()` 太晚（首次 flip t=15.0 s，enable t=17.0 s），factory 钩子必须放在 `load()`。
- 2026-10-30（EXP-0121）：世界帧 71 个 list；在 `listCount-3`（世界写入后缓冲的 1-draw list
  之后、UI list 之前）拷贝得到**无 HUD 的最终 LDR**；`listCount-2`（UI list，44 draws）
  之后含 HUD（toast / 头像 / 快捷栏 / 准星全在）。`listCount-6` 读到的是上一帧（仍带 UI），
  所以边界必须晚于世界写入。
- 2026-10-30（EXP-0125）：Streamline 2.14.1（2.11.1 头）在游戏进程内 `slInit 0`、
  `DLSS_G loaded=1`；`nvngx_dlssg` 用驱动仓库的 310.2.1（`versionNGX=0.0.0` 是该版本不回报）。
  **`slInit` 不能在 `load()` 里调用**：LoadLibrary/WinVerifyTrust 在 LeviLamina 的加载上下文
  死锁（0 字节日志、无窗口）；改到第一次游戏 factory 调用（loader lock 之外）后正常。
- 2026-11-29（EXP-0255–0259）：4x 骑乘拐弯的「第二个矿车」残影来源是**半圈翻转帧的上一帧
  变换**，不是新显露背景或清理窗。原始帧对里同一车体纹理的四个位置双向对应、原始 MV 端点偏
  283–335 存储像素（EXP-0255）；近景主刚体场拟合 88.62%，四点 model-to-raw ≤0.067 存储像素，
  即偏差来自**一个刚体整体的三维位移**（EXP-0256）；把 description 自带的当前/上一骨骼 span 与
  World 组合可定量复现端点——普通 156/156、留出普通 160/160、留出翻转 22/22，翻转中位 0.231
  存储像素而 world-only 为 360.6（EXP-0258）；翻转帧误差的平移项就是骨矩阵的水平偏移，把它
  补回 PrevWorld 后同弯 A/B：关有鬼影、开无肉眼可见，可对齐翻转帧近景回投颜色+深度一致率中位
  0→23.26%、屏内率 3.09→40.75%，两段自身普通帧不变（EXP-0259）。
- 2026-11-29（EXP-0260）：补偿**已进 release 路径**（[PrevWorldProbe.cpp](../../src/neurodragon/probe/PrevWorldProbe.cpp)
  的 `compensateOffset`/`rigidTranslation` 在 `#ifdef` 深度 0），守卫不再用机型魔数，改看骨骼
  数据本身（两段 span 都是纯平移、共用水平偏移、1–8 根）；同一录制回放显示新旧守卫选中的绘制
  完全一致（87/87）。release `--test=n` 构建含 `pivots=`/`unmapped=` 标记、不含 TEST 标记；
  实机 19:15:54 requested=4 accepted=1 到 19:18:22 requested=2 之间持续 4x（约 148 s），计数窗口
  覆盖 140 s 内翻转 584 次、补偿 583 次、守卫未命中 0 次；无 crash 文件、`shutdown result=0`，用户结论词
  「好了，看不出鬼影」。
- 2026-12-09（设备丢失崩溃与修复）：FG 4x 生效时设备丢失（`GetDeviceRemovedReason` 报
  `0x887a002b`，18:36:21）后，游戏重建 device/factory；此前每个新 factory 都被升级成 Streamline
  代理，DLSS-G 用失效队列重建 fake swapchain（`CreateSwapChainForHwnd device=0x0` → `0x887A0001`），
  随后崩在 `d3d11 ← sl.common ← sl.dlss_g`（dump `2026-12-09_18-36-22`，12-08 22:37 同一栈）。
  修复：第一次失败即锁存 `deviceLost`——新 factory 保持原生、空设备创建直接
  `DXGI_ERROR_INVALID_CALL`、proxy Present/Present1 回落原生链、`ensureDevice`/`setDlssgEnabled`/
  `FrameInputs::presentFrame` 全部短路，面板 `reason=device-lost`；原生设备持一个引用，避免
  `GetDeviceRemovedReason` 撞上已释放对象。**未证伪**：崩溃栈里仍没有本模组的帧，因果是失败链
  日志与「锁存后不再复现」的一致推断。
  **真实触发不可得（2026-12-09/10 实测）**：混合显卡下面板挂在核显，`Win+Ctrl+Shift+B` 只重启
  显示输出——23:58 会话整段 4x 连续（`state=active active=4`），没有 `device lost` 行、没有链重建，
  系统事件日志也没有 TDR/4101（证据
  [2026-12-09-fg-device-lost-trigger-missing.log](../agent/evidence/2026-12-09-fg-device-lost-trigger-missing.log)）。
  因此回落链路用 TEST 强制丢失验证（EXP-0306：`0x887a0006` + `presenting the native chain` +
  面板安装完成、无崩溃）；真实 TDR 后的引擎重建**未验证**，只是同一条锁存后的代码路径。
  为避免再把「检测空转的沉默」读成「没有设备丢失」，release 打两行诊断：
  `[fg] device: removed-reason watch armed 0x…`（首次登记设备）与
  `[fg] device: no device recorded yet at <when>; the removed-reason check is idle`（flip 时还没有设备）。

### 4.2 未解决，不能当事实写死

- ~~Windows 26.51 的 P3/P5 精确签名，以及 Gameface/常驻 UI 是否都落在同一 hudless 边界之后~~
  **已答（2026-10-30，EXP-0121）**：不需要 UI pass 的符号；list 级边界 `listCount-3`
  已经给出无 HUD 的最终 LDR，观感上的 UI 全在它之后。UI 之后还有一条 170-draw list
  （绑定另一个 handle），不影响 hudless。
- ~~游戏实际使用哪个 swapchain 创建入口~~ **已答（2026-10-30，EXP-0119）**：
  `CreateDXGIFactory1` → `CreateSwapChainForHwnd`；钩子装在 `load()` 就早于创建。
  剩下的是 Streamline 包装这条已存在的链（F1），不是时序。
- ~~Streamline DLSS-G 与当前直连 NGX 的 VV DLSS-SR 是否能在同一进程稳定共存~~
  **已答（EXP-0200/0202/0203）**：三槽与逐槽描述符下 SR/FG 持续推进，空载及外部 GPU 高负载均成立。
- ~~SL 常量与 VV 矩阵、MV 坐标、reversed-Z 的完整对应~~ **已答（F2/F3）**：
  常量来自同帧 TAA 快照并携带引擎 jitter；实际 `presented=2` 与新鲜输入已验证。
- MPO/DWM、VRR 与输入延迟仍是观察项；F11、全屏和拖窗回归已通过，不扩大为新的画质或延迟承诺。
- 倍率切换**被拒**的路径（Streamline 拒绝 transition 后的回退）在 26.51 + 2.14.1 本机没有实机样本：
  能力上限 6x 以内 2–6 全部 `accepted=1 rollback=0`，现有日志里没有 `rollback=1`。代码与日志字段
  按「接受值/rollback 原样记录」实现，但不能把「未触发」当作已验证。

IDB 工作遵守现有协议：主 agent 使用 canon/已服务反编译快照；新函数由锚点会话服务，
不为 FG 单独并发打开库。

## 5. 目标架构

实现为独立 `fg/` 模块，不把 FG 塞进 NR 或 VV SR：

```text
fg/Streamline.*      DLL 搜索、slInit/slSetD3DDevice、feature 函数绑定、日志与关闭
fg/SwapchainProbe.*  factory/swapchain 创建、FG Present、Resize 与直通回退
fg/FrameInputs.*     帧号、Depth/MV/hudless 标记、SL 常量、输入 fence
fg/HudlessProbe.*    世界写入后、UI 前的最终 LDR hudless
```

与现有代码的接线：

- `NeuroDragon::load()`：FG 的 factory 早期钩子装在日志级别设置之后、任何 bootstrap
  之前（EXP-0119 证明早于游戏创建）；`enable()` 太晚。Overlay 的临时 DXGI 对象必须绕过
  升级后的 factory（F1）。
- `vv/VvSr.cpp`：只发布已经验证的 Depth/MV 与帧常量，不让 SR 拥有 FG 生命周期。
- `fg/HudlessProbe.cpp`：按 list 边界复制最终 LDR hudless；不拿 `arg10` 冒充。
- `ui/Overlay.cpp`：在原生 Present 绘制诊断面板；FG dispatch 由 Streamline 代理 Present 完成，
  诊断面板不作为 hudless 输入。原生链则完整留给 Overlay，不安装 FG 的代理链钩子。
- `NeuroDragon::disable()`：先停新帧与 FG，再按 GPU/fence 依赖释放输入、Streamline 和 SR。

## 6. 实施阶段

### F0：静态点位与启动时序（stop/go）

**唯一目标**：证明“能创建 FG 交换链，也能在正确边界取得 hudless”。

1. ✅ 已答（EXP-0121）：不走 P3/P5 符号；list 级边界 `listCount-3`（世界写入后、UI 前）
   给出无 HUD 的最终 LDR，toast / 头像 / 快捷栏 / 准星都在 UI list（N-2）里。
2. ✅ 已答（EXP-0119）：`CreateSwapChainForHwnd`；请求 2560x1494 / 3 buffers /
   `FLIP_DISCARD` / `flags=0x42`，没有 `ALLOW_TEARING`。
3. ✅ 已答（EXP-0119）：factory 钩子装在 `load()` 开头，早于游戏首次创建
   （11.07 s vs 14.25 s）；`enable()` 太晚。

**通过**：创建钩子命中游戏链；hudless 取得正确 LDR（两条都已满足，2026-10-30）。  
**停止**：模组加载已经晚于链创建（已排除：`load()` 早于创建），或找不到可靠 pre-UI LDR 点。
先修启动/点位，不强毁现有交换链，不拿 `arg10` 或带 UI 后缓冲冒充正式输入。

### F1：Streamline 与交换链透传

- ✅ 2026-10-30（EXP-0125）：初始化已在游戏内通过（`slInit 0`、`DLSS_G loaded=1`，SL 2.14.1，
  `nvngx` 用驱动仓库 310.2.1）。`slInit` 必须放在第一次游戏 factory 调用，不能放 `load()`。
- ✅ 2026-10-30（EXP-0130）：**代理链透传通过**——游戏链由 SL proxy 创建（`flags=0x42`），
  面板 Present 钩子仍命中（`[vv] frame time`），游戏不退出。
- `ALLOW_TEARING` 暂时移除：创建时补 `0x800` 后，游戏的 `ResizeBuffers1` 仍传 `0x42`，
  而 SL proxy 的 resize 绕过 overlay 的 vtable 钩子，DXGI 返回 invalid call（EXP-0129）。
- **DLSS-G 的早期加载阻塞已解**：EXP-0132/0133 曾出现 `cmdQ.pacer` 与 device removed；
  当前运行时已可加载并实际固定 2x。退出先卸载 DLSS-G 再完整 `slShutdown`，
  由 EXP-0198–0200 验证，不再停在“代理链 + 不加载 DLSS-G”的临时基线。
- **当前基线**（EXP-0200 及 F4 回归）：三命令槽、VvSr/NR 逐槽描述符、有效 jitter、
  原生链直通回退，以及正常代理链上的固定 2x。
- 固定 Streamline 版本，准备 `sl.interposer/sl.common/sl.dlss_g/sl.reflex/sl.pcl` 与可发现的 `nvngx_dlssg`。
- 使用 manual hooking、frame-based resource tagging、DXGI factory proxy。
- 创建 Streamline 包装链，但保持 `DLSSGMode::eOff`。
- 验证与现有直连 NGX 的 VV SR 共存。

**通过**：普通画面不变，FG feature 可用，连续 Present、F11、拖窗和全屏切换无新错误。  
**回退**：任何初始化失败都使用原 factory/原 Present，不影响 SR。

### F2：只标记输入，不开 FG

- 复用 `depthR32` 与像素单位 `mvRg32`，按 VV 的坐标契约设置 `mvecScale/depthInverted`。
- 从 TAAU current/previous VP 形成重投影矩阵；缺失投影参数单独核实，不填猜测默认值。
- P3/P5 复制并标记 hudless。
- 下一帧重写共享 Depth/MV 前等待 DLSS-G 输入完成 fence；正确后再考虑环形缓冲优化。
- 记录每次 `slSetConstants/slSetTagForFrame` 的返回码与帧号。

**通过**：标记持续成功，SR 输出不变，无 D3D12 错误、陈旧帧号或资源竞争。

### F3：开启 FG 与倍率切换

- 基线为 `DLSSGMode::eOn`、`numFramesToGenerate=1`、Reflex Low Latency。
- 正式倍率为 `fg.multiplier = 2..6`，选项只在开关或倍率变化时调用一次；
  请求失败时恢复上一组已接受选项，日志分别记录 `accepted` 与 `restored`，不把回退冒充新请求成功。
- FG 开启时关闭普通 Vsync/FPS limiter。
- 顺序固定为：游戏 UI → NeuroDragon 面板 → FG dispatch → 原始 Present。
- 无有效世界输入、菜单、加载、Resize 或标记失败时直通。

**通过**：固定 2x 日志显示实际呈现 2 帧、真实帧持续推进、无 stale tag/设备错误；
HUD 不随生成帧扭曲，FG 关闭立即恢复原呈现。正式 2–6x 验收见下节。

### F4：回归与交付

覆盖静止、移动、快速转视角、开关 FG、进出世界、菜单、暂停、F11、拖窗、截图和长时间运行。
记录光栅帧率、实际呈现倍率、FG 错误、回退次数；观感只作次要信号，不替代日志判据。

**通过（2026-11-17）**：EXP-0207 覆盖完整交互矩阵、F2 截图与正常退出；
EXP-0205/0206 证明缺失运行库时原生直通且面板/SR 恢复；EXP-0209 的实际日志覆盖
13:48:41–13:55:56 的连续 soak 与 `shutdown result=0`；EXP-0210 对最终重建 DLL
再次通过代理链、固定 2x、输入和 SR 启动回归。

### 正式 2–6x：C0–C4

- **C0 能力**：本机 Streamline 2.14.1 返回 `numFramesToGenerateMax=5`，即总呈现倍率最高 6x；
  TEST 记录能力，release `--test=n` 不含 F0 探针标记。
- **C1 配置**：配置版本升级为 9，新增 `fg.multiplier`，默认 2x，非法值回退 2x；
  旧版本文件由现有加载路径补齐。EXP-0213 保存 `multiplier=4`，EXP-0215 重启后首次世界切换即请求 4x。
- **C2 面板**：下拉框只列出运行时支持的倍率（`count = min(maxMultiplier,6)-1`），显示设备上限和
  当前生效值；未接入或能力不足时禁用选择并显示 `unavailable`。判据是每次变化的
  `[ui] fg panel: node=… row=… max=… enabled=…` 一行（EXP-0240/0242 记录 4x/off/max=6，
  EXP-0251 记录 `node=unavailable row=off max=0`），不靠截图；中英文文案由 `src/lang/*.json` 的
  同名键核对，日志不承载语言信息。
- **C3 倍率**：EXP-0214 的完整日志 replay 证明 2x/3x/4x/5x/6x 均为
  `options=0 reflex=0 accepted=1 rollback=0`，`numFramesActuallyPresented` 分别为 2/3/4/5/6；
  返回 4x 后实际呈现重新为 4。该运行时的 options readback 可保持 `frames=1`，
  因此接受日志与实际呈现是判据，readback 不是。请求被拒的切换在本机没有样本：能力上限内的
  2–6 全部 `accepted=1`，唯一 `accepted=0` 是 `mode=0` 的关闭（EXP-0213）；缺运行库时走直通并
  如实标记 `reason=exports-missing` / `unavailable`（EXP-0217），不伪报已生效。
- **C4 回归**：EXP-0215 原始日志覆盖 4x 持久化、2x 关闭/恢复、F11/拖窗和正常退出；
  EXP-0216 在 16:45:27–16:50:58 保持 4x 超过五分钟，输入与 SR 持续，
  随后 `shutdown result=0`；EXP-0217 证明缺失运行库时原生直通、面板和 SR 正常，
  且运行库目录已恢复。最终 TEST DLL 为 `96a254aecf0705bf`。
- **C5 画质**（2026-11-29）：4x 矿车直行与拐弯、站立快速转视角、低头近景无可见鬼影/拖影/HUD
  扭曲。拐弯残影由帧对 MV/颜色重投影定位到翻转帧的上一帧变换（EXP-0255/0256），用骨骼+World
  组合定量复现（EXP-0258），补偿经同弯 A/B 验证（EXP-0259）后**进 release 路径**并用骨骼结构
  守卫取代机型魔数（EXP-0260）；release `--test=n` 与 TEST 双构建通过。实机跑的是同一源码的
  TEST 构建（补偿函数与 release 相同，TEST 只多一个默认为开的会话开关；`--test=n` 仅构建与标记
  扫描、未单独上机）：4x 持续约 148 s，计数窗口覆盖 140 s 内翻转 584 次、补偿 583 次（差 1 次在
  19:15:55.186 源验证完成前，按设计跳过）、守卫未命中 0；无 crash 文件、`shutdown result=0`，
  用户结论词「好了，看不出鬼影」。不是置零/固定区域掩盖：补偿量由数据自身的骨骼水平偏移算出。

## 7. 验收矩阵

| 场景 | 必须确认 |
|---|---|
| FG 开 / 关 | 实际倍率切换；关闭后原始 Present，无残留 FG 帧 |
| 静止 / 移动 / 快速转视角 | Depth/MV 新鲜，无持续旧输入；HUD/文字不变形 |
| 4x 骑乘直行 / 拐弯 | 翻转帧近景 MV 从正确位置出发，无旧车体残影；补偿次数与翻转次数相符、未命中为 0 |
| 进出世界 / 菜单 / 加载 | 无有效输入时直通，不用菜单资源创建世界 FG |
| F11 / 拖窗 / 全屏 | tearing 标志一致；旧引用释放；Resize 不触发引擎 abort |
| 面板与截图 | 面板位于游戏 UI 后；截图语义明确，不把诊断面板当 hudless |
| 禁用 / 退出 | 先停帧再释放；无 Streamline、驱动或 SR 退出崩溃 |
| 运行时缺失 / 不支持 | 明确日志与 UI 状态，自动直通，不影响原游戏与 SR |

## 8. 参考

- [roadmap §4](../roadmap.md)：FG 为阶段 3。
- [renderdragon §4–§5](renderdragon.md)：P1–P6 与 bgfx Present。
- [vv §34–§35](vv.md)：R3、`arg10`、引擎 MV 与输出语义。
- [ui §1–§2](ui.md)：现有 Present/Resize/queue 设施。
- [2026-10-22 RenderDragon passmap](../research/2026-10-22-renderdragon-passmap.md)：Mac 符号与 P6 证据。
