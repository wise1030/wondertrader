# FutuConsole P1-Lite（期货做市只读实时 Web UI）

> 设计修订落地自 `docs/design/FUTU_UI_DESIGN_2026-12-07.md`（原方案 v1.0 评审修订，对比与取舍见同目录修订说明或 `docs/FUTU_OPS_MANUAL.md`）。
> 定位：**盘中实时只读监控**；MonSvr（`:8080`）保留做日级回顾/资金曲线/历史成交。UI 参数写回与控制指令 **P1 不做**。

## 一、架构与延迟隔离

```
WtUftRunner（每个策略实例各自的 FutuUiBridge，仅绑 127.0.0.1）
  futu_mm_ma_live ── 127.0.0.1:8721 ──┐
  futu_mm_ec_live ── 127.0.0.1:8722 ──┼──► FastAPI middleware (:8003，仅回环监听源)
                                      │        ├─ REST GET /api/health /api/state
                                      │        ├─ WS /ws（1Hz 合并推送，token cookie 鉴权）
                                      │        └─ 静态页面 web/（纯原生 HTML/JS/CSS，零 npm 构建）
                                      └──► hotparams_*.yaml / config.yaml（5s 只读解析，供对照展示，绝不写回）
```

- **热路径零锁零 I/O**：
  - 快照：策略回调尾每 `intervalMs`（默认 1000ms）一次 SeqLock 保护的 POD `memcpy`（≤16 合约定长字符数组，无堆分配）。实测均值 **~100 ns/次**（远优于 ≤500ns 预算）。
  - 事件：无锁 Vyukov MPMC 环形队列（1024 格），满即丢弃计数 `_dropped` 绝不反压；实测均值 **~550 ns/笔**（含满队列丢弃路径，远低于一次普通函数调用链）。
  - 关闭或回测：`ui.enabled=false`（默认）或回测不启动，回调尾只做一次布尔判断（~1ns）。
- **全部 socket 与 JSON 序列化在独立 IO 线程**：客户端慢/断开时合并快照或断开慢客户端（缓冲 >256KB 断开），策略侧不感知。
- **物理只读**：C++ 桥无命令队列，`set_param`/`halt_resume` 等任何写命令在 socket 上直接回复 `readonly bridge: write commands disabled`；middleware 无任何 POST 命令端点，WS 上行非 pong 消息直接忽略。
- **MonSvr 数据桥异步化**：同轮把 `MonitorBridge` 改为后台写盘线程，原 `on_trade` 逐笔 `open/write/close` 与 `on_tick` 同步 JSON+落盘移出策略线程（输出文件格式完全不变），策略热路径负担净减少。
- **端口隔离**：策略桥只监听 `127.0.0.1`（MA `8721`、EC `8722`，避开期权 `8710`）；浏览器连 middleware `:8003`（token cookie 鉴权）。

## 二、策略侧配置（`config.yaml` 各策略 `params.ui`）

```yaml
# config.yaml -> strategies.uft[] -> params.ui（每策略独立）
ui:
  enabled: true          # 默认 false；回测即使配 true 也强制不启动
  port: 8721             # MA 用 8721，EC 用 8722（仅监听 127.0.0.1；0 表示随机临时端口仅测试用）
  intervalMs: 1000       # 快照周期 ms，夹取 [500, 5000]
  token: "<共享口令>"     # 可选非空时客户端必须 auth；生产建议填写
```

- 静态启动配置（改后重启生效）；桥 bind 失败只写 ERROR 日志，**不影响策略正常启动与交易**。
- 启动成功日志：`FutuUiBridge listening on 127.0.0.1:8721 (readonly, interval 1000ms)`。
- 审计：`ui.*` 键经 `FutuConfig` 统一插桩读取，不会报 `unknown` / `read_missing`。

## 三、Middleware 环境变量（`futu_ui.env`，`chmod 600`，token 不进 `ps` 命令行）

| 变量 | 默认值 | 说明 |
|---|---|---|
| `WTFUTU_UI_TOKEN` | 空 | 浏览器访问共享口令；非空时 `?token=...` 首次访问种 `HttpOnly` cookie 并 302 去除 URL 参数 |
| `WTFUTU_BRIDGE_TOKEN` | 同 `WTFUTU_UI_TOKEN` | middleware 连接策略桥时使用的 token（需与 `params.ui.token` 一致） |
| `WTFUTU_BRIDGES` | `MA:127.0.0.1:8721,EC:127.0.0.1:8722` | 聚合桥列表：`标签:端口` 或 `标签:主机:端口` 逗号分隔 |
| `WTFUTU_HOTPARAMS` | `MA=.../hotparams_ma.yaml,EC=.../hotparams_ec.yaml` | 热参 yaml 只读对照路径（标签须与 `WTFUTU_BRIDGES` 标签一致） |
| `WTFUTU_MAIN_CONFIG` | `.../config.yaml` | 主配置静态 `quoting`/`contracts` 对照只读来源 |
| `WTFUTU_MONSVR_URL` | `http://127.0.0.1:8080/console` | 右上角 MonSvr 回顾链接（建议设为浏览器可达地址） |
| `WTFUTU_LISTEN_HOST` / `WTFUTU_LISTEN_PORT` | `127.0.0.1` / `8003` | 监听地址；非回环建议务必设置 token |
| `WTFUTU_PYTHON` | `/home/ubuntu/hermes-venv/bin/python3` | Python 解释器（需 fastapi/uvicorn/PyYAML） |

## 四、公网访问与部署

### 4.0 公网访问入口（当前生产已配好）

- **首选（无需腾讯云安全组放行 8003）**：`http://129.211.5.54:8080/futu/?token=<口令>` —— 挂在已放行的期货 MonSvr（`:8080`）的 `/futu` 子路径反代下，token/cookie 鉴权与直连完全一致（首次带 token 访问种 cookie 后自动跳干净 URL `/futu/`）。
- **直连入口**：`http://129.211.5.54:8003/?token=<口令>` —— 需要在腾讯云安全组放行入站 TCP 8003（或走 `ssh -L 8003:127.0.0.1:8003` SSH 隧道后用 `http://127.0.0.1:8003`）。
- 若升级了 `middleware/` 或 MonSvr 反代补丁：先跑 `deploy_ui.sh --no-restart`，再 `bash start_ui.sh restart`；如改动了 MonSvr 挂载代码，执行 `sudo systemctl restart wt-monitor-turtle.service`（详见 `docs/FUTU_OPS_MANUAL.md` §9.4，严禁手工 kill+nohup）。

## 四附、部署脚本说明

```bash
# 1) 仓库根目录或本目录执行部署（只部署 middleware+前端，不碰 Runner）
SSHPASS='密码' src/WtFutuCore/ui/futu-ui/deploy_ui.sh

# 2) 在服务器上写入 env（token 与 config.yaml 的 params.ui.token 一致）后重启 middleware
#    /home/ubuntu/projects/wondertrader/dist/monitor/futu-ui/futu_ui.env (chmod 600)

# 3) 浏览器访问（首次带 token 种 cookie 后自动 302 到干净 URL）
#    http://<host>:8003/?token=<口令>     或 SSH 隧道 ssh -L 8003:127.0.0.1:8003 ubuntu@<host>
```

- 启停：`bash start_ui.sh {start|stop|restart|status|logs}`（只操作 `uvicorn main:app`）。
- 自检：`curl http://127.0.0.1:8003/api/health`（或带 cookie）查看 `upstreams` 状态。
