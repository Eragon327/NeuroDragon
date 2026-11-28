# agentflow

执行纪律工具。协议在仓库根的 [AGENTS.md](../../AGENTS.md)，这里只讲实现与维护。

## 它拦什么

| 失败模式（2026-10-25 的实例） | 机制 | 硬/软 |
|---|---|---|
| 中间模块跑通当目标完成 | `claim --final` 要求契约里**所有**验收项都有未变的证据（不只 `final` 项） | 硬（命令拒绝） |
| 没证据的重复实机 | `exp new`：同一 unknown 上次失败 → 必须 `--postmortem` + 晚于上次的 `--from-evidence`；`deploy`：同树同 unknown 再跑必须 `--replicate --why` | 硬 |
| 绕过前置检查直接进游戏 | `xmake` 的 `before_build` 跑 `gate build`；`deploy` 要求当前树有通过的 `verify` | 硬（构建失败 / 部署拒绝） |
| 已验证契约被后续改动破坏 | `accept` 记录证据哈希；证据一变 `claim`/`review` 立即拒绝 | 硬 |
| 假设写成事实 | `exp close` 必须有证据文件；失败必须有 `--next` | 硬 |
| 把假证据塞进没跑的实验 | `exp cancel`：不加证据也能收尾，不占 attempt；`exp update` 事后补 runbook/tier | 硬 |
| 未授权扩大范围 | `contract set` 必须 `--user-authorization`，写入账本 | 硬（命令拒绝） |
| 声称通过但没有执行 | `claim` 当场重跑检查 + 重算哈希，通过才记 review+claim；`review` 可单独跑（不记账） | 硬 |
| 手抄 DLL 绕过部署 | `deploy` 记 sha256；`doctor` 比对实际部署文件 | 检测（不能阻止 cp） |
| 历史不可读（2102 行一个 commit） | `commit propose`：类型由文件组决定、subject 禁空话、trailer 从账本生成；`apply` 只执行批准过的那份内容（tree 一变就拒） | 硬 |
| 跨 session 丢意图 / 未提交归属 | `brief`（开局一个视图）+ `handoff write`（结束一句话）；`dirty` 的「未归属」= 没记账的手尾 | 视图 + `doctor` 警告 |
| 把能测的事甩给人 / 重复实机 | `smoke`：按 `smoke/*.json` 断言日志、锚定 byte offset、launch lease + 每 session 预算；`runbook` 把 L2 成批列出 | L1 硬（预算/lease），L2 靠视图 |

## 2026-11-29 精简

审查账本（10-25 → 11-18：243 个实验，L2 占 77%；`claim` 10 次、`review` 23 次；RE 队列服务 2 条）后做的减法：

- `claim` 不再要求先 `review --record`、也没有「review 必须晚于证据」的时序规则——它自己重跑检查、重算哈希再记账。
  `claim --final` 不再卡 stage 6，改为要求所有验收项都被接受且证据未变。
- `exp new` 的 `--expect-fail` / `--evidence-plan` 只对 L2 必填：L0/L1 的失败含义与证据位置已由退出码或 smoke 配置给出。
- 某次实验专用的分析脚本（`fg_pair.py` 等）移到 `scripts/analysis/`；结束了的 smoke 配置移到 `smoke/archive/`，
  `_load_profile` 仍按名字找得到（先 `smoke/`，再 `smoke/archive/`）。
- AGENTS.md 只留规则；下面「规则的来历」收拢原先散在正文里的事故与教训。
- L2 分「触发型」（日志判定）与「感知型」（鬼影等只有人眼能发现，用户结论词即判据，要写场景、尽量 A/B）。
- RE 锚点队列（`req` / `re_serve.py`）冻结为实验性，不再加功能。

## 规则的来历

- **一个 commit = 一个状态**：`9bc5c7b` 一次提交 17 个文件 2102 行，既 review 不了也回滚不了。
- **失败后先分析证据**：2026-10-25 的 VV/DLSS 会话 2h50m 里 26 次构建、约 20 次实机，不少只是为了发现
  源码、NGX 日志或上一轮证据里已经看得见的错误。
- **smoke 锚定 byte offset**：4.4 MB 的 `latest.log` 里还躺着上一局的 `ret=0xbad00005`，不锚定就会当成本次的。
- **否定断言要 `dwell_s`**：EXP-0016 里 loader 的 session 行一出现就判 pass（17 s），渲染器还没开始写日志。
- **`scripts/agentflow/` 不放标准库同名文件**：加过一个 `re.py`，`argparse` → `import re` 命中它，`flow.py` 起不来。
- **签名要足够长**：序言 `55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC` 在 26.51 exe 里出现 48182 次；
  `taau` 的入口签名要到 48 字节才唯一。
- **地址分模块**：把 26.51 的地址记成 mac 的，下一个 agent 就会去错库里找。
- **不写 HANDOFF.md / 不在文档里抄地址**：第二份副本必然漂移（AGENTS.md 自己就曾留着已删除的 `r3` 检出）。

## 文件

- `flow.py` 命令行（实验专用的分析脚本不放这里，放 `scripts/analysis/`）；`checks.py` 静态检查；`ngx_keys.txt` 由运行时 DLL 字节生成；
  `ngx_required.json` DLSS-SR evaluate 的必需参数（每条带证据说明）；`waivers.json` 有期限的豁免；
  `smoke/*.json` L1 的日志断言（`requires`/`forbids`/`min_occurrences`/`timeout_s`/`dwell_s`）；
  `dwell_s` 是「requires 首次满足后再读多久」——**否定断言**（比如「taau 一次都不出现」）必须给窗口，
  否则 loader 的 session 行一出现就判 pass，渲染器还没开始写日志（2026-10-26 EXP-0016 实测 17 s 就误判）；
  `config.json` 预算（`l1_max_per_session`、`commit_hint_hours`）。
- **实例路径是每检出自己的**：`config.json` 跟着 git 走，两个检出（`main` / `agent2`）却部署到不同实例，
  所以它故意把 `instance` 留空；每个检出在 `scripts/agentflow/config.local.json`（git-ignored）写自己的
  `{"instance": "E:\\LeviLauncher\\versions\\..."}`。两边都没有时 `deploy` 拒绝而不是猜目标。
- 工作区状态：`docs/agent/contract.json`（契约）、`docs/agent/ledger.jsonl`（只追加账本）、
  `docs/agent/evidence/`（原始产物）。

## RE 知识库（`re_kb.py` / `re_serve.py`）

两半：`re_kb.py` 是离线 CLI（**不碰 idb**）；`re_serve.py` 是 IDAPython，只在**锚点会话**里跑
（File > Script file… / Alt+F7）。协议与字段表在 [docs/agent/re/README.md](../../docs/agent/re/README.md)，
纪律在 AGENTS.md §13。这里只记维护要点：

- **不开 idb 也能做的**：签名唯一性校验、`rva → 文件偏移 → 取字节 → 最短唯一签名`（`re_kb.py sig --rva`）、
  PE 头取 imagebase/SizeOfImage、地址分空间（mac / win / other-module / 运行期堆指针）。都只读 exe。
- **IDA 的搜索 API 是最不稳的一环**：9.3 删了 `idc.find_binary`，还把 `ida_bytes.find_bytes` 的参数
  顺序改成「pattern 先」。所以 `find_sig` 默认**扫磁盘上的模块**（复用 `re_kb.scan_matches`）再把文件
  偏移翻成 EA，并**回读校验**「这个 EA 在数据库里确实是同一串字节」——文件在 idb 之后被换过会当场报出来
  而不是悄悄指到别的函数。IDA 搜索 API 只作兜底（9.x / 8.x 两种调用序都试）。
- **一个请求崩了不许带走整批**：每个请求在 `main()` 里包一层 try/except，异常连同 traceback 写进
  `served.jsonl` 并继续下一条。
- 新增任何 IDA 调用前先跑
  `tests/test_re_kb.py::test_every_ida_api_used_by_re_serve_exists_in_the_stub`——
  它拿本机 IDA 的 Python 存根核名字（没有 IDA 时自动 skip）。
- **`re_serve.py` 是读操作**：不 save、不 rename、不 retype、不 patch；一批 40 条，
  状态在 `served.jsonl`，断了按一次 Alt+F7 就续上。
- **append-only + last-wins**：`requests/*.jsonl`、`served.jsonl`、`canon/*.jsonl` 从不改已有行。
  事实改正是追加同 key 一行（`--amend`）；key 改名是追加墓碑行（`canon rename` 顺带把队列里
  未服务的请求重指到新 key）。这样多个 agent 并发写也不会互相撕行。
- **测试**：`tests/test_re_kb.py` 用合成 PE（5 KB）驱动真实 CLI，覆盖模糊签名、重复 key、
  堆指针、无证据、签名漂移——不需要 296 MiB 的客户端，也不需要 IDA。
  `python -m unittest discover -s scripts/agentflow/tests -v`
- **别在 `scripts/agentflow/` 放与标准库同名的文件**：它是 `sys.path[0]`（曾用 `re.py` 打挂了 `flow.py`）。

## 检查怎么加

`checks.py` 里每个 check 返回 findings（`check/id/level/message/where`）。
**不允许「看不见就通过」**：抽不出 HLSL、找不到 evaluate 函数、键表为空，都要报 error。
加检查前先问：这个错误类别真的发生过、或真会在本仓库发生吗？没有就別加。

现有三条检查的来历：

- `ngx.unknown-name`：`JitterOffsetX` 写成裸名，运行时只认 `Jitter.Offset.X`；
  键表用 `flow.py keys --dll <dll> --verify/--add` 维护，只能从 DLL 字节里加，不许手编。
  本机有测试实例的 DLL 时，gate 还会直接拿运行时字节复核源码里用到的每个名字，
  手改键表绕过也会被抓（有测试）。
- `ngx.missing-required`：eval 路径删掉了 float 写入，于是必然缺 `Jitter.Offset.*`。
- `shader.compile`：`src/neurodragon/vv/` 里的 HLSL 用 d3dcompiler_47 离线编（`main` / `cs_5_0`），
  和运行时同一套参数。NR/SR 的 shader 片段与引擎代码拼接，明确列为 out-of-scope 警告。

## 已知限制（别假装它们是硬的）

1. **不能阻止 bash**：权限是 `danger-full-access`，`cp` 到游戏目录、直接开游戏都拦不住。
   能做的只有 `doctor` 事后发现「部署哈希对不上」。
2. **启动期自检没有做**：根签名 64 DWORD 预算、寄存器重叠、DSV 钩子缺失、枚举与 shader 常量不一致，
   这些要么是运行期错误、要么需要改 mod 代码加自检。静态检查覆盖不到，AGENTS.md 里只能作为纪律要求。
3. **豁免机制是双刃**：`waivers.json` 可以合法压掉一条错误，但有过期日、要写理由、部署还要额外确认；
   过期后自动恢复为错误（有测试覆盖）。仍然需要人定期看它。
4. **契约的「完成」判定依赖人写好的验收项**；验收项写得太松，门禁就只能拦流程、拦不住内容。
5. **smoke 是正则，不是判据**：profile 写得松（例如只要 `[eval]` 出现）就会让坏构建通过。
   每个 `requires` 必须来自「只有成功路径才会打的日志」，改 profile 时先用
   `smoke --profile X --replay <log> --tail 300000` 在已知好/坏日志上各跑一次。
   `--replay` 只证明正则能匹配，不证明本次构建——真正的判定靠 byte offset 之后的增量。
6. **L1 仍然要重启客户端**：`smoke` 会启动 `Minecraft.Windows.exe`（或 `--no-launch` 等你启动），
   默认不杀已在跑的游戏；`--interrupt` 才会 taskkill。lease 只防两个 agent 同时启动，
   不防你手动开游戏。
