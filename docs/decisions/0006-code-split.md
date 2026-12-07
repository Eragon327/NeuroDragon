# 0006. 代码拆分：按职责单元切 god file，不动行为

- **状态**：已采纳（2026-12-07）
- **相关**：[0004-code-conventions.md](0004-code-conventions.md)、
  [../specs/nr.md](../specs/nr.md)、[../specs/vv.md](../specs/vv.md)、[../specs/ui.md](../specs/ui.md)

## 背景

2026-12-07 盘点 `src/`：81 个文件 30979 行，**前 7 个文件占 51%**。

| 文件 | 行数 | 混在一起的三件事 |
|---|---|---|
| `nr/D3D12Bridge.cpp` | 4391 | NGX 绑定、feature 生命周期、编码/合成、时间戳、引擎 SR 视图与驱动 |
| `probe/VvProbe.cpp` | 2683 | 设备/命令列表钩、屏障观察、预 UI 切点、bgfx 纹理桥 |
| `ui/Overlay.cpp` | 2323 | 交换链钩安装、窗口输入、热键捕获、ImGui 渲染 |
| `probe/RenderProbe.cpp` | 1773 | NGX 导出钩、参数契约日志、FrameBuilder 驱动 |
| `ui/Menu.cpp` | 1738 | 面板四页签、三方状态、布局 |
| `vv/VvSr.cpp` | 1615 | VV SR 管线与逐帧记录 |
| `fg/FrameInputs.cpp` | 1319 | 矩阵数学、帧解码、资源收集、present |

代价不是"看着累"，是三条具体的：

1. **review 与回滚不可行**：一次改动碰到 4000 行文件里的 5 处，diff 无法判断影响面；
   历史反例是 `9bc5c7b`（17 文件 2102 行）。账本里 `EXP-0172`（退出死锁）与
   `EXP-0151`（ACCESS_DENIED）都出现过"改动面比假设大"的归因困难。
2. **TEST 诊断机器与产品路径同 TU**：`Overlay.cpp` 35 处、`D3D12Bridge.cpp` 28 处、
   `RenderProbe.cpp` 19 处、`VvProbe.cpp` 13 处 `#ifdef TEST`。含诊断的 TU 只要动一行，
   整个文件都要重新判断"这行是 release 还是 TEST"。
3. **钩子/绑定/热路径混编**：运行时绑定（vtable 槽位、导出地址）常写死在热路径旁边，
   任何一次"顺手整理"都可能改掉槽位或触发顺序。

## 决策

**按职责单元拆，不按行数机械切**；每一批都是**纯移动**，不改行为、不改语义、不改日志文本。

1. **先抬状态，再移函数**。跨文件共享的全局状态（`gNr`、`gGameQueue`、`gSr*`、`gDump*`…）
   先集中进 `*State.h`（extern 声明）+ `*State.cpp`（定义），函数再成块搬走。
   原因：状态是这些文件的**真实耦合**，先切函数会造出大量找不到定义点的符号。
2. **共享状态离开匿名 namespace**，定义进模块 namespace（`neurodragon::nr` 等），
   调用点因为同 namespace 不需要改动——这让"纯移动"可以用逐字节比对验证。
3. **钩子注册位置不动**：`LL_STATIC_HOOK` / `LL_TYPE_INSTANCE_HOOK` 的宏展开与所在 TU 的
   静态初始化顺序相关，拆文件时整块搬迁（连同其锚点常量与注释），不重新排列。
4. **TEST 机器单独成文件**：dump、诊断读数、日志追踪这类 `#ifdef TEST` 实现搬进独立 TU，
   产品 TU 只留调用点。批 1 已按此把 NR 的 dump 机器搬进 `nr/NrDump.cpp`。
5. **分批表**（每批一条 `EXP` + 一次 `verify`，按批回滚）：

   | 批 | 内容 | 状态 |
   |---|---|---|
   | 1 | `D3D12Bridge.cpp` 的 TEST dump / `nrLog` / `kEncodeHlsl`；`VvSr.cpp` 的三个 HLSL 字面量 | ✅ 2026-12-07（`36171b32`） |
   | 2 | `D3D12Bridge.cpp` 按 NGX 绑定 / 编码合成 / feature 生命周期 / 逐帧记录 / 时间戳 / 引擎 SR 视图 / SR 驱动切分 | ✅ 2026-12-07（`01f82b1`、`66b1c22`、`c27eeb9` 三笔；4391 行 → `nr/` 13 个实现单元，最大 1171 行） |
   | 3 | `VvProbe.cpp` 按 设备与命令列表钩 / 屏障 / 预 UI 切点 / 纹理桥 / 状态查询 切分 | 待 |
   | 4 | `RenderProbe.cpp` 按 NGX 导出 / 参数契约 / FrameBuilder 驱动 / 诊断产物 / 安装 切分 | 待 |
   | 5 | `fg/FrameInputs.cpp`（矩阵、解码、资源、present）、`vv/VvSr.cpp`（管线、记录）、`sr/SrSharpening.cpp`（HLSL） | 待 |
   | 6 | 文档行号引用重扫、`checks.py` 扫描路径确认、`docs/specs` 追加 | 待 |
   | 7 | 跨 TU 复制的 `readable` / `transition` / `halfToFloat` 收敛到 `utils/`（可选，改调用点，单独一批） | 待 |
   | — | `ui/Overlay.cpp`、`ui/Menu.cpp`、`ui/Widgets.cpp` | **2026-12-07 用户指示：UI 暂不动** |

6. **验证协议**（每批都跑，缺一不算完成）：
   - `flow.py verify`（门禁：NGX 参数名、DLSS-SR 必需参数、`vv/`+`fg/` 内联 HLSL 编译）；
   - `xmake -y` 的 `--test=y` 与 `--test=n` **两套配置**都必须 `build ok`；
   - **多重集比对**：拆分前后对 `src/` 求 HLSL 字面量分块与 C 字符串字面量的多重集，
     除新增文件里的 `#include` 路径外必须完全相等（批 1 实测：分块 7/7 一致，字面量仅 +6 条 include）；
   - 搬移的代码块与 `HEAD` 逐字节比对一致；
   - 触碰钩子/热路径的批次（2/3/4）额外跑一次 L1 `smoke boot`。

## 不做什么

- **不顺手重构**：改名、去重、抽接口、改语义、改日志文本一律单列，不与搬移混在同一批。
- **不按行数切**：没有清晰职责边界的段落不切，宁可留在原文件。
- **不动已验证行为**：`docs/agent/contract.json` 的验收项与证据哈希不受影响；
  拆分批次不产生 `deploy`，也不改 `config.json` 的版本语义（[0004](0004-code-conventions.md) §4）。
- **不在拆分里做性能优化**：`EXP-0151`/`EXP-0172` 那类问题的修复走自己的实验，不搭车。

## 理由

- **状态先行的顺序**来自实际耦合：这批文件的耦合是"同一组全局量被五个职责读写"，
  不是"函数太长"。先抬状态能把后续每一步都变成"搬函数 + 改 include"，
  而改 include 与搬函数都能用多重集和逐字节比对兜底。
- **多重集比对是这类工作唯一的低成本真实性检查**：它不能证明行为没变，
  但能确定性地抓住"搬着搬着改了字符串/着色器"这一类最常见的走样，
  且不依赖实机。行为面由双配置构建 + 门禁 + （必要时）smoke 覆盖。
- **允许 2/3/4 批中途出现 `L1 smoke`**：钩子文件的搬运是唯一可能改变启动顺序的操作，
  其余批次靠静态比对就够——这条分级本身就是成本控制。

## 后果

- 单文件上限不再是目标；代价是文件数变多（批 1 已从 81 → 87），
  找东西从"在一个大文件里 grep"变成"先看目录职责"。
- `docs/specs/*.md` 里 19 处 `*.cpp:行号` 形式的引用会在批次推进中失效，
  批 6 统一重扫；在那之前以符号名（函数名/`EXP-xxxx`）为准，不以下标为准。
- 每批一条 `EXP`：账本里会出现一串 `U-refactor-batchN` 的 L0 实验，
  `result` 必须写清"哪几个文件、多重集是否一致、两套配置是否都构建成功"。
