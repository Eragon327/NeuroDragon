# EXP-0312 结果分析（2026-12-11 08:12）

## 原始证据

`docs/agent/evidence/smoke-defaults-vanilla-EXP-0312.log` 里，默认导入本身已经成立：

- `NR 未启用：config/config.json 里 nr.enabled = false`
- `[fg] inputs: ready=1 token=1 const=1 tag=1 state=1 off=1`
- `[fg] state: frame=1 state=off reason=off requested=0 req=2 max=2 active=0 presented=1 reflex=0 code=0`
- 该次运行写出的实例 `config/config.json`：`nr.enabled=false`、`sr.vvEnabled=false`、
  `sr.sharpening=false`、`fg.enabled=false`。

失败点是断言「安装游戏内面板：完成」：日志停在 `frame=1` 之后，180 s 内进程没有新行、窗口 UI
不响应，画面停在 97% 加载屏。

## 定位

- 主实例 12-11 07:04 的 boot smoke（同一构建、Streamline 在场、`fg.enabled=false`）在
  `[fg] state frame=1` 之后 276 ms 正常打出「安装游戏内面板」，说明不是本次默认值改动引入的
  启动问题（`docs/agent/evidence/smoke-boot-EXP-0311.log`）。
- 两次启动的环境差异：agent2 实例多了一份从主实例复制来的 `fg-runtime/`，且游戏根目录没有
  `nvngx_dlssg.dll`（主实例有）。
- 移除 `fg-runtime/` 后手动启动（08:03）：`nr.enabled = false` → `[fg] state … requested=0`
  → `安装游戏内面板：完成，用时 567 ms`，进入主菜单；随后按一次 F11（08:04）正常透传并触发窗口
  重建（`[vv] frame time` 里 max=128.76 ms），没有崩溃。新写出的 `config.json` 四项仍是 false。
- 结论：卡屏是「agent2 实例 + Streamline 运行时在场」的环境问题（具体是缺 `nvngx_dlssg.dll`
  还是别的路径差异未定位，另记），与本轮默认值改动无关。

## 下一轮

正式 smoke 用收窄后的 `defaults-vanilla` profile：只要求「安装游戏内面板」与
`nr.enabled = false`，禁止 NR 启用行、`[vvsr] sr pick` 与 FG 请求；`config.json` 作次要证据。
无需进世界，也不需要 F11——启动即可回答。
