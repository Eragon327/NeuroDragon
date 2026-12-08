# VSync 与 Reflex 对照实验

主实例为 `E:\LeviLauncher\Instances\1.26.51.01`。以下实验使用同一版 Windows x64 release + TEST 构建。执行前用 agentflow 部署并登记 DLL 哈希及部署时间。以下判据均待实机验证。

## 两个本地样例

| 检出 | 可复查的位置 | 本轮采用的行为 |
| --- | --- | --- |
| OptiScaler `e57377fc` | `OptiScaler/hooks/FG_Hooks.cpp:1305–1332,1387–1399` | 同步呈现清除 `DXGI_PRESENT_ALLOW_TEARING`。该样例自行发送标记时，把同一 token 的 PresentEnd 和 sleep 放在真实 Present 返回后。 |
| RTXPT `303b408` | `Rtxpt/SampleUI.h:177–181`、`Rtxpt/Sample.cpp:2351–2392` | FG 开启时至少启用 LowLatency，同时允许 FG 关闭时独立选择 Reflex。RTXPT 自身在 FG 下关闭常规 VSync。其延迟统计直接读取 Reflex report 的分段时间戳。 |

本实现默认沿用 FG 下 interval 0。跟随游戏的实验路径额外检查 `DLSSGState::bIsVsyncSupportAvailable`，不会主动开启 tearing。两个开关均在「帧生成」页，通过「应用」切换。实验完成后恢复原配置，实验中只点「应用」。

## EXP-0274 · 同步请求与实际倍率

1. 固定同一世界、视角、分辨率、刷新率、窗口模式、VRR 与限帧状态。记录驱动 VSync 策略；使用应用控制的环境。游戏请求 VSync，模组 FG 2×，Reflex 保持随 FG 启用。
2. A 关闭「帧生成时跟随游戏垂直同步」，B 开启。按 A/B/B/A 各取 30 秒稳定画面，丢弃各段前 5 秒切换样本。各段同步保存 FrameView CSV、时间范围与游戏日志，采集窗口内不要 F11 或拖窗。
3. 核查 `[fg] vsync`。能力真、ready 真、游戏 requested=1 时，A 应 forwarded=0，B 应 forwarded=1 且 flags 没有 present tearing 位。用同时间段的 DLSS-G state、cadence 检查真实 2× 和错误；按 CSV 实际 PresentMode 分组。
4. B 正确转发且稳定保持 2× 为通过。若转发 1 后稳定段持续退至 1× 或出现 Present 错误，保留日志和 CSV，关掉「跟随」回退。游戏始终请求 0、能力为假或未进入有效世界时，该对照未触发。呈现模式变动则按模式分段或重采。预计 4–6 分钟。

## EXP-0275 · 关闭 FG 后的独立 Reflex

1. 关闭 FG，保持同一 GPU 负载、相机路线、分辨率、游戏 VSync 与限帧；记录窗口模式和刷新率。A 关闭「关闭帧生成时也启用 Reflex」，B 开启。先预热，再以 A/B/B/A 各跑 30 秒稳定段。预计 4–6 分钟。
2. 保留各段 `latest.log` 和 CSV。核查 TEST 抽样 `[fg] Reflex sleep` 的 token 在前进、fg=false、A/B 的 reflex 分别为 false/true、result=0；切换时核对 `[fg] Reflex requested` 和周期性 `presented=1`。初始 Off 可以没有设置调用。若设置被拒、sleep 失败或实际产生插帧，功能判失败。
3. 延迟单独判读。采集器若提供有效 PC Latency，就对每段有效样本报告数目、中位数、P95 与相邻 A/B 的差值，并同时列渲染帧率。字段空、全零或两轮差值方向不一致时保留原始结果，延迟收益待定。只采到 Present 时长或 FPS 时只判功能。若需验证点击至显示，另用可重复的点击与光学测量。
4. 关掉独立 Reflex 并应用，恢复原 FG 与倍率。遇到崩溃就结束该段，保留日志和转储。若需比较 sleep 放置位置，先取得输入采样与模拟线程对应同一真实帧的证据，再另开单变量实验。
