# FutuConsole（期货做市实时监控 + 热参工作台）

定位：期货做市策略（`UftFutuMmStrategy`）唯一实时监控与热参工作台（独立监听 `:8080`）。**交易/撤单通道物理只读**（桥内不存在任何下单、撤单或风控停机命令）。原期货 MonSvr 已停服并禁用开机自启；本地巡检 `/wd/alert` 告警由本中间件直接接管并在页面展示。

## 架构

```
浏览器（实时监控 / 热参工作台两个页签）
  └─ 直接访问 FutuConsole 中间件 :8080（HTTP + WS，Cookie HttpOnly 查看口令；写请求另需 X-WT-Control-Token 写口令；不经任何反代）
       └─ 中间件（middleware/main.py，FastAPI，直接监听 0.0.0.0:8080）
                 ├─ 监控连接 FutuUiClient（只读：快照/事件/param_state；绝不发 admin_auth）
                 └─ 写连接 writer_client（admin_auth(controlToken)；只发热参命令，on_frame 空操作）
                      └─ 策略进程内 FutuUiBridge（仅 127.0.0.1 回环 TCP JSON Lines；每个策略一个 ui.port）
                           └─ _cb_mtx 内 drainLiveHotParamsLocked → FutuHotParamManager 统一执行器
                                ├─ 纯内存试算/边界/区间倒置/risk_tier 校验 → dry_run 直接回预览
                                └─ 正式提交 → 分组刷组件 → 组件回读校验（失败自动回滚）→ version+1
                                     ├─ param_ack（组件已生效）回发起连接
                                     └─ 后台写盘线程原子写 JSON 快照 + history + audit.jsonl
```

## 持久化与恢复

- **静态基线**：`config.yaml` / `coordinator_*.yaml`（回测唯一来源；回测不读快照、不启动写盘线程）。
- **运行态快照**：`generated/param_store/hotparam_state_<sid>.json`（`tmp+fsync+rename` 原子写，失败自动每 2 秒重试最新版本；`.bak` 存上一份完好版本）。
  - `fixed` **只写显式覆盖键**（`overridden=1`），未覆盖键重启时跟随最新 `config.yaml` 静态基线；
  - `per_contract` 只写存在合约级覆盖的合约与字段。
- **历史与审计**：`generated/param_store/<sid>/history/v_<version>.json`（保留最近 50 版；版本号跨重启严格单调递增）与 `generated/param_store/hotparam_audit_<sid>.jsonl`（10MB 轮转保留 5 代）。
- 回测与持久化快照恢复语义受 `params.hotparam.restorePersisted`（默认 `true`）控制；无快照时从静态基线启动（不使用任何 yaml 热参种子）。

## 多品种自动发现与安全护栏

- 默认 `WTFUTU_AUTO_DISCOVER=1`：优先读 C++ 自注册 `ui_bridges.json`（OS 自动端口/实际 `boundPort`、按 `pid` 存活过滤），并每 `WTFUTU_DISCOVER_INTERVAL_SEC` 秒（默认 8s）读主 `config.yaml`，自动接入/下线 `active:true` 且 `params.ui.enabled:true` 的策略桥；`WTFUTU_BRIDGES` 留空即为纯 config 单源（线上默认）。
- 标签推导：`ui.label` > `anchorCode` 品种字母大写（如 `CZCE.MA701→MA`、`SHFE.ag2606→AG`）> 策略 `id` 非通用段；CLI `--label` 同源。
- **config 读取/结构异常不拆现有连接**（跳过本轮对齐）。
- **桥 `sid` 身份核验**：桥 `hello.sid` 与期望策略 `id` 不符进入 `sid_mismatch` 隔离（不展示对方缓存、HTTP 409 拒写）；前端选中与请求以唯一 `sid` 定位目标。

## 主要环境变量（`futu_ui.env`，0600）

| 变量 | 默认/线上值 | 说明 |
|---|---|---|
| `WTFUTU_UI_TOKEN` | 必配（非空） | 查看口令（种 HttpOnly Cookie `wtfutu_ui`） |
| `WTFUTU_CONTROL_TOKEN` | 启用写时配置 | HTTP `X-WT-Control-Token` 校验口令（未配置时写接口 503 fail-closed），同时作为桥写口令兜底 |
| `WTFUTU_BRIDGE_TOKEN` | 回落 `WTFUTU_UI_TOKEN` | 静态 env 桥的默认查看 token（自动发现优先用各策略自己的 `ui.token`；尊重 `hello.auth_required`，免密桥不发 `auth`） |
| `WTFUTU_BRIDGES` | 线上留空 `` | 可选静态固定桥列表（格式 `LABEL:PORT,...`）；留空则纯 `config.yaml` 自动发现 |
| `WTFUTU_AUTO_DISCOVER` | `1` | 是否从 `config.yaml` 自动发现策略 |
| `WTFUTU_DISCOVER_INTERVAL_SEC` | `8` | 自动发现轮询间隔秒 |
| `WTFUTU_PARAM_STORE_DIR` | `<dist>/generated/param_store` | 快照/审计/history 目录（rollback 与 audit 接口读取） |
| `WTFUTU_PRESET_DIR` | `<dist>/presets` | 场景套参 yaml 目录（被动一次读取，绝不监听） |
| `WTFUTU_LISTEN_HOST` / `WTFUTU_LISTEN_PORT` | `0.0.0.0` / `8080` | 中间件直连监听地址（端口兼容旧变量 `WTFUTU_UI_PORT` 回退）；非回环无查看口令拒绝启动 |
| `WTFUTU_WATCHDOG_ALERTS_FILE` | `<futu-ui>/logs/watchdog_alerts.jsonl` | `/wd/alert` 巡检告警落盘 JSONL（超 ~2000 行截尾保留最近 1000 行，启动回放最近 200 条） |

## 告警、连接角色与写命令并发口径

- **按策略写口令**：writer 连桥 `admin_auth` 口令优先取该策略 `config.yaml` 的 `params.hotparam.controlToken`，缺省回落 `WTFUTU_CONTROL_TOKEN`。
- **连接角色与流量裁剪**：monitor 连接声明 `want_market_data=true`（收 `snapshot`/`events`/`param_state`），writer 连接在 `auth`/`admin_auth` 携带 `role:"writer"`、`want_market_data=false`（只收 `param_state`/`param_ack`/`admin_authed` 等控制帧，不重复拉 `get_params`）。monitor 仅在 `authed` 后 2s 内未收到桥主动推来的 `param_state` 时兜底发一次 `get_params`。
- **告警来源与合并**：`/wd/alert` 支持可选 `source`（默认 `external`）、`project`（默认 `futu`）；`/api/state` 保留 `watchdogAlerts`（每条带 `source`/`project`）并提供过滤掉期权来源（`project=="option"` 或 `source` 以 `option` 开头）的 `futu_watchdog_alerts`（及驼峰别名 `futuWatchdogAlerts`），另含桥 `risk_alert` 事件 `riskAlerts`。前端默认隐藏期权来源（勾选「显示期权来源」可显示），合并展示桥 `risk_alert` 并对 `CLOSEOUT_FAILED_FINAL` / `closeout_failed_final` 标红。
- **乐观并发 CAS**：前端确认弹窗按钮按 dry-run 返回的 `changed` 启用；正式提交携带预览时的 `version` 作为 `ref_version`，C++ 执行器校验 `ref_version == 当前版本`，不符返回 `version_conflict`（前端提示版本冲突并重新拉取参数状态，绝不盲目重发旧值）。`rollback` 的历史目标版本放 `history_version`，与 CAS `ref_version` 分离。

## 构建/测试自检

- 前端无构建步骤（原生 JS/CSS/HTML），修改后通过 `deploy_ui.sh` 同步并重启 UI 中间件（绝不重启交易 Runner）。
- 协议字段自检：`python3 src/WtFutuCore/ui/futu-ui/check_fields_sync.py`（核对 C++ JSON 输出键、前端引用与 `node --check`）。
- 中间件 / 写通道 / 告警持久化 / 应急 CLI 隔离集成测试（全部在 127.0.0.1 临时端口，不触碰线上端口）：
  `cd src/WtFutuCore/ui/futu-ui/middleware && python3 test_hotparam_api.py`
