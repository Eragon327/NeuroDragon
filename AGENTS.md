# AGENTS.md — 本仓库的执行纪律

只写「必须做 / 不许做」。每条规则的来历与工具实现见 `scripts/agentflow/README.md`。

## 0. 开局

```bash
python scripts/agentflow/flow.py brief     # 开局唯一必跑：阶段/构建/等你跑的/未提交归属
python scripts/agentflow/flow.py doctor    # 有没有人绕过流程（脏部署、失效豁免、陈旧实验）
```

- 碰**地址 / 签名 / hook / 反编译**前先 `re_kb.py find <关键词>`（§10），别为了"看一眼"开 idb。
- 长任务必须有契约 `docs/agent/contract.json`（goal / criteria / out_of_scope），不在对话里口头约定。
  改目标或范围：`contract set --user-authorization "<原话>"`；**改计划文档不算授权**。

## 1. 实验 = 一条账本记录

```bash
python scripts/agentflow/flow.py exp new --unknown U-xxx --hypothesis "…" --change "…" \
  --expect-pass "…" [--expect-fail "…" --evidence-plan "<原始文件>"] --tier L0|L1|L2 [--runbook "步骤1|步骤2"]
python scripts/agentflow/flow.py exp close EXP-xxxx --pass|--fail --result "<原话/原始值>" \
  --evidence <文件> --conclusion "…" [--next "…"]
```

- 一个实验只消除**一个**未知项。`--expect-fail` / `--evidence-plan` 只有 L2 必填。
- 同一 unknown 上次失败后再来：必须 `--postmortem` + 晚于上次记录的 `--from-evidence`。
  超过 3 次要 `--user-authorization`。**换个 unknown 名字绕过它 = 违规。**
- `exp close` 必须有证据文件；失败必须写 `--next`。没跑成用 `exp cancel --why`（不算失败、不占次数），
  **别为了收尾塞假证据**。步骤事后才想清楚用 `exp update`。
- 没有可失败假设的改动（重构、文档、门禁、typo）不开 exp，跑 `verify` 就够。
- **失败后不许直接猜下一版**：先读原始日志 / diff，再开新 exp。流程拒绝时补证据，不绕过。

## 2. 测试分级

| 级 | 谁触发 | 谁判定 | 用途 |
|---|---|---|---|
| L0 | agent | 退出码 / 日志（`verify`、构建、`smoke --replay`） | 离线能回答的 |
| L1 | agent（`smoke` 启动客户端） | `smoke/*.json` 日志断言 | 日志能回答的 |
| L2 | 用户 | 日志断言，**或**用户的结论词（感知类） | 只有人能触发或只有人眼能看出的 |

- **L2 有两种，要写清是哪种**：
  - **触发型**：人只负责进世界、按步骤操作，判据是日志断言。能加一行断言解决的必须降成 L1；
    反过来为了不写断言把 L1 抬成 L2 = 违规。
  - **感知型**：鬼影、拖影、闪烁、HUD 扭曲这类**只有人眼能发现**的问题，用户的结论词就是判据。
    但必须写明场景（倍率、动作、画面区域），并尽量做 **A/B**（改动前后各看一次），不问笼统的"好点了吗"。
- **人发现，机器守住**：感知型问题一旦找到能复现它的原始证据（如帧对 MV/颜色重投影的不一致块），
  就把那个指标做成 L0/L1 回归检查；之后只在新场景或最终验收时再请人看。
- L1 的闸：游戏已在跑默认拒绝（`--interrupt` 才杀）；一次一个 launch lease；`l1_max_per_session` 用完要授权；
  同树失败重跑要 `--replicate`。smoke 只看本次启动后的日志增量。
- L2 触发没发生（没进世界/没按步骤）：记 ABORTED，实验保持打开，不记失败。
- 实机成本：构建约 1 分钟，一次 L2 约 5–10 分钟。请求 L2 前先问：这个未知项能不能靠静态检查、
  构建、已有日志解决？这次改动有没有顺带引入别的未验证变量？
- 多个 L2 用 `flow.py runbook` 一次列全，不要一个 exp 打断一次。

## 3. 请求 L2 时 agent 必须给全

1. 唯一未知项 + `EXP-xxxx` + 跑的是哪个构建（部署时间/哈希）。
2. 3–5 步操作，含「**不要做什么**」。
3. 预期看到什么；失败时**分别意味着什么**（日志由 agent 读）。
4. 崩了/不对时用户做什么（多数是「什么都别做，说一声」）+ 怎么退回已知状态。
5. 预计耗时。

**Agent 不可以**：让用户判断日志能确认的事（例：F11 是否生效看 `[vvsr] sr pick: … colourTargets=`）；
让用户调试（试别的按钮、改配置找原因）；无新证据再问同一个未知项。

**用户只有三条义务**：照做（偏离就说明）→ 报可见异常 → 给一个结论词。

| 用户说 | Agent 必须做 |
|---|---|
| 「好了」 | 读日志下结论；触发型以**日志为准**，不能拿「好了」推翻日志 |
| 「好了，看不出区别」 | 先看日志（如 `eval=`）；感知型就是判据，照记 |
| 「崩了，在 X 之后」 | 读日志尾与 crash 文件，不猜 |
| 「不对：…」 | 记进账本，先定位引入变更，不叠加猜测 |
| 「没跑」/「现在不行」 | 不算失败：`exp cancel` 或改走不需要实机的路径 |
| 「我改了步骤：…」 | 本轮不作该判据的证据，重跑或降级为探索 |

用户的话**原样**进账本（`--result "<原话>"`），不许改写成「已验证」。

## 4. 构建、部署、提交

- **构建** `xmake -y`（msys 下配置要 `-p windows`）。`before_build` 跑 `flow.py gate build`，违反即失败：
  NGX 参数名不在 `ngx_keys.txt`（只能从运行时 DLL 字节加）；DLSS-SR evaluate 缺 `ngx_required.json` 的必需参数；
  `src/neurodragon/vv/` 与 `src/neurodragon/fg/` 里的独立 HLSL 编不过（d3dcompiler_47）。
- **部署**只能 `flow.py deploy --exp EXP-xxxx`（要求本树 `verify` 通过、实验打开、构建比源码新、无未批准豁免）。
  **不要手 `cp`**，`doctor` 会对不上账。豁免写在 `waivers.json`（理由 + 过期日 + 批准人），部署还要 `--allow-waived "<理由>"`。
- 改了 DLL 必须重开游戏或 reload。
- **commit 必须先批准**：`flow.py commit propose` → 用户回 ok → `commit apply --approved "<原话>"`。
  一个 commit = 一个通过 `verify` 的状态；类型由文件组决定（`exp`=src、`flow`=agentflow/xmake/AGENTS、`docs`），
  三者不混。subject 是可检查的行为，`update/improve/enhance/misc/changes` 会被拒；trailer 由工具从账本生成。
  有 open exp 动 `src/` 时要中途留存用 `--checkpoint`。`bin/` 永不进。

## 5. 验收与回归

- 中间模块跑通 ≠ 目标完成。验收项靠 `flow.py accept <ID> --evidence <文件>` 挂证据（记哈希）。
- `flow.py claim --stage N` / `claim --final` 会**当场**重跑检查并重算证据哈希，通过才记账；
  `--final` 要求契约里**所有**验收项都已接受且证据未变。证据文件一改，验收即失效。
- 审查者不读执行者的自述：跑 `flow.py review`（不记账）或直接 `claim`，看重算结果。
  执行与审查是同一个模型时，角色分离不算独立验证——靠原始日志、确定性检查、不同路径复核。
- 动到已验证行为的代码：重跑 `verify`，在 exp 里说明影响面；回归了先定位引入点，不叠加猜测性修复。
- 两套功能重叠的实现（如 `vv/VvBypass` 与 `vv/VvSr`）不许各自演进：改一套，另一套要么删、要么写明为何保留。

## 6. 证据

- 证据是**原始产物**：日志相关段、NGX feature 日志、dump `.bin`、截图、构建日志。不要手写「已通过」当证据。
- 结论分三类：**已确认**（有原始证据）/ **未解决**（列出下一步判据）/ **已证伪**（保留反例，防止重走）。
- 图片与 bin 不进 git，留在 `docs/agent/evidence/`，账本记路径 + sha256。
- 保留：被 `accept` 引用的证据永久保留；其余超过 30 天的大文件（dump/视频/帧对目录）移到
  `_local/evidence/<日期>-<EXP>/`，账本里的 sha256 照旧可核。

## 7. 仓库约束（别踩）

- Hook 用 LeviLamina 的 8 个 Hook 宏，不手写 MinHook 注册（热函数会在 `enable()` 里死锁）。
- 测试实例只由本检出的 `scripts/agentflow/config.local.json`（git-ignored，`instance` 字段）给出：
  `main` → `E:\LeviLauncher\Instances\1.26.51.01`，`agent2` → `E:\LeviLauncher\Instances\1.26.51.01-agent2`。
  不写回 tracked 的 `config.json`，不用 `--instance` 指向别人的实例。
- 引擎设备与渲染目标建在 `load()` 之后、`enable()` 之前（`smoke-boot-EXP-0308.log`：钩子 17.7 s / 设备 22.8 s /
  enable 28.8 s）：`enable()` 里装的钩子看不到启动期创建，RTV/DSV 清单要等引擎重建一次（进世界或按 F11，二者任一）才有渲染分辨率资源。
  `D3D12CreateDevice` 只归 `fg/SwapchainProbe`（`load()` 安装），别处再钩同一目标只会得到 `MH_ERROR_ALREADY_CREATED`。
- `scripts/agentflow/` 是 `sys.path[0]`：里面的文件不能和标准库同名（`re`/`json`/`types`/`code`/`copy`/`io`/`abc`…）。
- `scripts/agentflow/` 只放流程工具。某次实验的分析脚本放 `scripts/analysis/`；
  实验结束后不再用的 smoke 配置移进 `smoke/archive/`（按名字仍可 `--profile` 找到）。

## 8. 跨 session 交接

- 开局只跑 `brief`。结束时**只有状态变了才写** `flow.py handoff write --next "…" [--awaiting …] [--note …]`。
- 不维护 `HANDOFF.md`：账本 + `brief` 是唯一来源。`brief` 里「未归属」的脏文件 = 上一轮没记账的手尾，先确认再处理。

## 9. 协作与 IDA

- **Subagent 默认使用 Deepseek Flash**。委派按"块"不按"步骤"：路线判断、实验设计、代码串联、最终证据复核由主 agent 做；
  subagent 只接边界清楚、能一次产出整块结论的任务（离线反编译、批量日志/二进制分析、独立审查），
  一次给全背景（目标、路径/地址、判据、禁止事项、预期输出）。纯跑命令、读一段已知日志、改一处代码不委派。
- 两个 IDA 库：`minecraft-edu.i64`（Mac 1.26.32 全符号，`13337`，base `0x100000000`）与
  `Minecraft.Windows.exe.i64`（26.51，`13338`，base `0x140000000`）。**MCP 默认连 13337**；
  判据永远是 `ida_nalt.get_input_file_path()`。
- IDA 单写者：同一时刻只一个 `idb_open`，不让多个 subagent 同时操作；subagent 不开 idb。
  只读分析不改名、不改类型、不 patch、不保存。

## 10. RE 知识库

`docs/agent/re/` 里的文本是真相，`.i64` 是派生产物。

```bash
python scripts/agentflow/re_kb.py find taau            # 动手前必跑
python scripts/agentflow/re_kb.py sig --rva 0xb74f860  # rva -> 最短唯一签名（离线）
python scripts/agentflow/re_kb.py canon add --key k --addr 0x14... --sig ... --evidence docs/x.md:12
python scripts/agentflow/re_kb.py canon verify         # 新 build 来了先跑
```

- 签名必须唯一（下单时离线扫模块，0 次或多次都拒绝）。地址必须分模块：mac `0x10…` / win `0x14…` /
  其它 DLL `0x18…` / 运行期堆指针 `0x1f…`（直接丢弃）。
- 没有证据不进 canon；改正用 `--amend` 追加同 key，改名用 `canon rename`。证伪进 `canon/refuted.jsonl`。
  **不在 research 文档里再抄一遍地址**。
- 主 agent 与 subagent 都不开 idb；要新函数就 `req add`，由人在锚点会话里按 Alt+F7 跑 `re_serve.py`。
  这条队列**冻结为实验性**：照常能用，但不再给它加功能（用量太低）。协议见 `docs/agent/re/README.md`。
- 静态分析产物不是实验证据：`exp` 记实机，`canon` 记静态，两者不互相冒充。
