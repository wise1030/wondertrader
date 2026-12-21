# WtOptionCore 项目运维手册

- **适用版本**：`fc4793a5` / 生产构建 `43ae9587`（2026-12-13 起）
- **生产主机**：`ubuntu@129.211.5.54`
- **项目根目录**：`/home/ubuntu/projects/wondertrader`（下文记为 `$ROOT`）
- **配套文档**：配置说明见 [`docs/OPTION_CONFIG_GUIDE.md`](OPTION_CONFIG_GUIDE.md)；UI 操作见 [`src/WtOptionCore/ui/optiontrader-ui/docs/USER-MANUAL.md`](../src/WtOptionCore/ui/optiontrader-ui/docs/USER-MANUAL.md)

---

## 1. 生产拓扑与进程边界

| 组件 | 进程 / 路径 | 端口 | 运维边界 |
|---|---|---|---|
| 期权做市策略 | `dist/WtRunnerOption/WtRunner -c config.yaml -l logcfg.yaml` | UiBridge `127.0.0.1:8710`（仅回环） | 本次运维对象 |
| 期权策略插件 | `dist/WtRunnerOption/hft/libWtOptionCore.so` | — | 由 `LD_LIBRARY_PATH=./hft` 加载 |
| 监控 UI 中间件 | `src/WtOptionCore/ui/optiontrader-ui/middleware/main.py`（hermes-venv `python3`） | `0.0.0.0:8002`（token 鉴权） | 独立进程，重启不影响交易 |
| 期货做市策略（**隔离，勿动**） | `dist/WtRunnerFutu/WtUftRunner` | — | **严禁** `pkill WtUftRunner` 或运行 `wt_restart.sh` |

> ⚠️ 停止期权进程只能匹配 `pgrep -f "WtRunner -c config.yaml"`（官方脚本已内置），**禁止** `pkill -f WtRunner` 这类模糊匹配。

### 1.1 关键目录与文件

```
$ROOT/dist/WtRunnerOption/
├── WtRunner
├── config.yaml                     # 线上主配置（注意保留线上热调值，见 §3.2）
├── tdtraders.yaml / tdparsers.yaml / actpolicy.yaml
├── hft/libWtOptionCore.so          # 运行插件（.bak-YYYYMMDD-* 为历史备份）
├── common/                         # commodities / contracts / holidays / hots / sessions / fees
├── storage/                        # 行情落地
├── generated/
│   ├── hot_params.json             # 热参持久化（启动回放，优先级高于 config.yaml）
│   ├── pnl_checkpoint_<tdate>.json # PnL 成本基差检查点（.good 为最近完好副本）
│   └── param_audit.log             # 热参修改审计
├── journals/                       # OrderJournal 按交易日订单流水（重启对账依据）
├── outputs_option/                 # oqm_counters_<tdate>.csv 等计数器持久化
└── Logs/
    ├── Runner_YYYY-MM-DD.log       # 框架日志（CTP 登录、结算确认、持仓快照、段错误栈）
    └── Strategy/om_*_YYYY-MM-DD.log# 分类策略日志（om_cmd / om_recovery / om_signal / om_fit / om_quote / om_risk / om_hedge）

$ROOT/dist/monitor/
├── wt_restart_option.sh            # 官方期权重启脚本（启动前查 YAML 重键，防重复实例）
├── channel_watchdog_option.sh      # 期权通道看门狗（cron */2 分钟，周一至五）
├── wt_update_contracts.sh          # 合约表更新（cron 08:25 / 20:25，周一至五）
├── check_yaml_dupkeys.py           # YAML 重复键检查
├── cfg_validator/                  # run_config_validator + libWtOptionCore.so（须与发布版本同步）
└── ui_middleware_guard.sh          # UI 中间件守护（cron */2 分钟，每天；:8002 不听则拉起）

$ROOT/src/WtOptionCore/ui/optiontrader-ui/
├── start_ui.sh                     # 仅支持 start | stop（不支持 restart 参数）
├── middleware/main.py
└── frontend/dist/                  # React SPA 静态产物
```

### 1.2 定时任务（`crontab -l`）

| 时间 | 任务 |
|---|---|
| 周一至五 `08:40` / `20:40` | `wt_restart_option.sh`（期权定时重启） |
| 周一至五 `08:25` / `20:25` | `wt_update_contracts.sh`（合约更新） |
| 周一至五 `*/2` 分钟 | `channel_watchdog_option.sh`（期权通道看门狗） |
| 每天 `*/2` 分钟 | `ui_middleware_guard.sh`（`:8002` 端口守护） |

> 脚本解释器说明：`wt_restart_option.sh` 会自动探测可 `import yaml` 的 Python（`/usr/bin/python3` 无 PyYAML 时回退 `/home/ubuntu/hermes-venv/bin/python3`）。手动执行 Python 校验时建议直接使用 `/home/ubuntu/hermes-venv/bin/python3`。

---

## 2. 日常巡检（每日开盘前 / 盘中）

### 2.1 一分钟健康检查

```bash
ssh ubuntu@129.211.5.54
ROOT=/home/ubuntu/projects/wondertrader
DIST=$ROOT/dist/WtRunnerOption

# 1) 进程与插件指纹（WtRunnerOption 与 WtRunnerFutu 均应存活）
pgrep -af "WtRunner -c config.yaml"
pgrep -af "WtUftRunner"
md5sum $DIST/hft/libWtOptionCore.so

# 2) 端口（8710 仅回环；8002 对外 UI）
ss -ltnp | grep -E ":8710|:8002"
curl -s -o /dev/null -w "UI HTTP %{http_code}\n" http://127.0.0.1:8002/   # 无 cookie 返回 403 属正常

# 3) 启动配置与状态摘要
DAY=$(date +%F)
grep -hE "ConfigDiagnostics summary|Effective OQM cfg|Alpha mode:|session begin|PANIC|ERROR" \
  $DIST/Logs/Strategy/*_$DAY.log | tail -25
```

### 2.2 盘中重点指标

| 检查项 | 正常表现 | 异常信号 |
|---|---|---|
| 配置校验 | `schema walk: errors=0 warnings=0 unknown=0`、`OQM: unknown=0` | `unknown>0` / `CONFIG-STRUCTURE ... MISSING` |
| 通道与行情 | `channelReady` / `underlyingReady` 就绪，Snapshot age < 3s | 顶部 `disconnected`、持续 `market stale` / `purge` |
| AEP 队列 | session 末 `dropsDelta=0`，`mdOverflowDepth=0` | `AEP trader queue full ... dropped` |
| 批延迟 | Release 构建通常数十至数百 µs | 持续 ms 级且伴随 tick 积压 |
| 报价义务 | `QuoteDuty session ...` 占比符合预期 | 非停盘/非风控时段 `QuoteDuty` 骤降或为 0 |
| 订单异常 | 无 `ORDER ANOMALY ESCALATION` / `OVERFILL` / `order-not-found fill` | 任一出现立即按 §5 处置 |
| 发送失败重试 | 偶发 `new-order send FAILED ... streak=k/5` | 同一合约持续重试至 `send-fail retries exhausted` |
| PnL 可信度 | 重启后快照交叉校验一致 | `PnL UNRECONCILED` / `DEGRADED` / `SWEEP` |
| 组合 delta | **看含期货腿的组合口径**（收盘 `HedgeSessionEnd: netDelta≈0`）；盘中 ±20~30 为 v3 分级+收盘 flatten 的正常带宽 | 误把期权裸 delta（+30，已由期货 -6 对冲）当未对冲敞口而收紧偏移参数 |
| 双风控线 | 启动 `Risk limits effective` 的 `maxLossPerDay` 与 `signals.risk.PnlLimit.max_daily_loss` 成梯度（告警 ≤ 止损） | 只改一处（另一处静默走缺省 100000 或旧值） |
| 节假日表 | 启动 `Holiday table loaded: ... latest 20271007`（覆盖当年+次年） | latest 年份早于当前+1 年（唯一节假日源，影响远期 T） |

---

## 3. 标准发布上线 SOP（原生构建 → 预检 → 原子晋升 → 验收）

> 推荐在**休市窗口**（周末 / 节假日 / 日盘收盘后）执行。全程约 10–15 分钟。

### 3.1 本地构建与门禁（Linux 原生 ext4，禁用 `/mnt/d` 增量构建）

```bash
cd /mnt/d/gf_pc/WonderTrader/wondertrader
git status --short -- src/WtOptionCore   # 确认无遗漏未提交改动
REV=$(git rev-parse --short HEAD)

rm -rf ~/wt_rel_src ~/build/wt_rel_$REV && mkdir -p ~/wt_rel_src
git archive HEAD src | tar -x -C ~/wt_rel_src --strip-components=1
cmake ~/wt_rel_src -B ~/build/wt_rel_$REV -DCMAKE_BUILD_TYPE=Release
# 注意：WtRunner/WtUftRunner 的 post-build 会复制可选插件，须先构建插件依赖再构建 Runner（或全量默认构建）
cmake --build ~/build/wt_rel_$REV --target ParserUDP ParserCTP ParserEsunny TraderCTP TraderCTPMini TraderCTPOpt TraderEsunny WtDataStorage WtMsgQue WtRiskMonFact -j6
cmake --build ~/build/wt_rel_$REV --target WtRunner WtUftRunner WtBtRunner WtOptionCore WtFutuCore WtHftStraFact WtUftCore WtBtCore TestUnits TestUnitsUft -j6
(cd ~/build/wt_rel_$REV/WtOptionCore && ctest --output-on-failure -j4)   # 须全部通过
python3 scripts/check_abi_headers.py ~/wt_rel_src/WtOptionCore          # 仅覆盖 WtOptionCore .h 闭包
# 凡改动 Includes/ITraderApi.h、IHftStraCtx.h、HftStrategyDefs.h、WtCore/TraderAdapter.h：
# 必须补 nm -DC / vtable 槽位抽查，并同批部署 WtRunner / WtUftRunner 与全部活动 Trader*.so（禁止只换 libWtOptionCore.so）

(cd src/WtOptionCore/ui/optiontrader-ui/frontend && npm run check && npm run build)      # tsc -b + vitest + 协议同步 + 打包
```

### 3.2 配置增量合并（严禁用本地模板盲覆盖线上配置）

线上 `config.yaml` 含运维实时调优（如 `alpha.caps`、`marketFreshTimeoutMs`、alpha 启停、分月热参）。**必须先拉取线上配置做语义 diff**：

```bash
scp ubuntu@129.211.5.54:$ROOT/dist/WtRunnerOption/config.yaml /tmp/prod_before.yaml
# 编辑 /tmp/prod_after.yaml 后，用 Python 对比 params 树，确认只有预期键变化：
python3 - <<'PY'
import yaml
a=yaml.safe_load(open('/tmp/prod_before.yaml'))['strategies']['hft'][0]['params']
b=yaml.safe_load(open('/tmp/prod_after.yaml'))['strategies']['hft'][0]['params']
# 递归打印 ADDED / REMOVED / CHANGED，逐项人工确认
PY
```

### 3.3 备份、上传与服务端预检（不中断旧进程）

```bash
SSH="ssh ubuntu@129.211.5.54"
TAG=$(date +%Y%m%d)-pre-$REV

REL=~/build/wt_rel_$REV/build_x64/Release/bin
BK=$ROOT/dist/backup/$TAG
$SSH "set -e
  mkdir -p $BK/WtRunnerOption/hft $BK/WtRunnerOption/parsers $BK/WtRunnerOption/traders $BK/WtRunnerFutu/uft $BK/monitor/cfg_validator
  cp -a $DIST/WtRunnerOption/WtRunner $BK/WtRunnerOption/
  cp -a $DIST/WtRunnerOption/hft/libWtOptionCore.so $BK/WtRunnerOption/hft/
  cp -a $DIST/WtRunnerOption/libWtDataStorage.so $BK/WtRunnerOption/
  cp -a $DIST/WtRunnerOption/parsers/libParserCTP.so $BK/WtRunnerOption/parsers/
  cp -a $DIST/WtRunnerOption/traders/libTraderCTP.so $BK/WtRunnerOption/traders/
  cp -a $DIST/WtRunnerFutu/WtUftRunner $DIST/WtRunnerFutu/libWtUftCore.so $BK/WtRunnerFutu/
  cp -a $DIST/WtRunnerFutu/uft/libWtFutuCore.so $BK/WtRunnerFutu/uft/
  cp -a $DIST/WtRunnerFutu/parsers/libParserEsunny.so $DIST/WtRunnerFutu/traders/libTraderEsunny.so $BK/WtRunnerFutu/
  cp -a $ROOT/dist/monitor/cfg_validator/* $BK/monitor/cfg_validator/
  cp -a $DIST/config.yaml $DIST/config.yaml.bak-$TAG
  (cd $DIST && sha256sum WtRunnerOption/config.yaml WtRunnerFutu/config.yaml) > $BK/configs.sha256"

# 上传至同文件系统暂存目录（旧进程继续运行，禁止只上传 libWtOptionCore.so）
STAGE=/tmp/wt_stage_$TAG
$SSH "rm -rf $STAGE && mkdir -p $STAGE/opt/hft $STAGE/opt/parsers $STAGE/opt/traders $STAGE/futu/uft $STAGE/futu/parsers $STAGE/futu/traders $STAGE/validator"
scp $REL/WtRunner/WtRunner ubuntu@129.211.5.54:$STAGE/opt/WtRunner
scp ~/build/wt_rel_$REV/WtOptionCore/libWtOptionCore.so ubuntu@129.211.5.54:$STAGE/opt/hft/libWtOptionCore.so
scp $REL/libWtDataStorage.so ubuntu@129.211.5.54:$STAGE/opt/
scp $REL/libParserCTP.so ubuntu@129.211.5.54:$STAGE/opt/parsers/
scp $REL/libTraderCTP.so ubuntu@129.211.5.54:$STAGE/opt/traders/
scp $REL/WtUftRunner/WtUftRunner $REL/libWtUftCore.so $REL/libParserEsunny.so $REL/libTraderEsunny.so ubuntu@129.211.5.54:$STAGE/futu/
scp $REL/WtUftRunner/futu/libWtFutuCore.so ubuntu@129.211.5.54:$STAGE/futu/uft/
scp ~/build/wt_rel_$REV/WtOptionCore/{run_config_validator,libWtOptionCore.so} ubuntu@129.211.5.54:$STAGE/validator/
scp /tmp/prod_after.yaml ubuntu@129.211.5.54:$DIST/config.yaml.new-$TAG

# 服务端预检（新 run_config_validator 必须搭配同批 libWtOptionCore.so；ldd 零 not found）
$SSH "set -e
  PY=/home/ubuntu/hermes-venv/bin/python3
  \$PY $ROOT/dist/monitor/check_yaml_dupkeys.py $DIST/config.yaml.new-$TAG
  \$PY -c \"import yaml;d=yaml.safe_load(open('$DIST/config.yaml.new-$TAG'));yaml.safe_dump(d['strategies']['hft'][0]['params'],open('/tmp/p.yaml','w'))\"
  LD_LIBRARY_PATH=$STAGE/validator $STAGE/validator/run_config_validator /tmp/p.yaml | tail -2
  for f in $STAGE/opt/WtRunner $STAGE/opt/hft/libWtOptionCore.so $STAGE/futu/WtUftRunner $STAGE/futu/libWtUftCore.so $STAGE/futu/uft/libWtFutuCore.so; do
    ! LD_LIBRARY_PATH=$STAGE/opt/hft:$STAGE/futu ldd \$f | grep -q 'not found'
  done"
```

### 3.4 原子晋升、重启与验收

```bash
$SSH "set -e
  cp $STAGE/opt/WtRunner $DIST/WtRunnerOption/.new && mv -f $DIST/WtRunnerOption/.new $DIST/WtRunnerOption/WtRunner
  cp $STAGE/opt/hft/libWtOptionCore.so $DIST/WtRunnerOption/hft/.new && mv -f $DIST/WtRunnerOption/hft/.new $DIST/WtRunnerOption/hft/libWtOptionCore.so
  cp $STAGE/opt/libWtDataStorage.so $DIST/WtRunnerOption/.new && mv -f $DIST/WtRunnerOption/.new $DIST/WtRunnerOption/libWtDataStorage.so
  cp $STAGE/opt/parsers/libParserCTP.so $DIST/WtRunnerOption/parsers/.new && mv -f $DIST/WtRunnerOption/parsers/.new $DIST/WtRunnerOption/parsers/libParserCTP.so
  cp $STAGE/opt/traders/libTraderCTP.so $DIST/WtRunnerOption/traders/.new && mv -f $DIST/WtRunnerOption/traders/.new $DIST/WtRunnerOption/traders/libTraderCTP.so
  cp $STAGE/futu/WtUftRunner $DIST/WtRunnerFutu/.new && mv -f $DIST/WtRunnerFutu/.new $DIST/WtRunnerFutu/WtUftRunner
  cp $STAGE/futu/libWtUftCore.so $DIST/WtRunnerFutu/.new && mv -f $DIST/WtRunnerFutu/.new $DIST/WtRunnerFutu/libWtUftCore.so
  cp $STAGE/futu/uft/libWtFutuCore.so $DIST/WtRunnerFutu/uft/.new && mv -f $DIST/WtRunnerFutu/uft/.new $DIST/WtRunnerFutu/uft/libWtFutuCore.so
  cp $STAGE/futu/libParserEsunny.so $DIST/WtRunnerFutu/parsers/.new && mv -f $DIST/WtRunnerFutu/parsers/.new $DIST/WtRunnerFutu/parsers/libParserEsunny.so
  cp $STAGE/futu/libTraderEsunny.so $DIST/WtRunnerFutu/traders/.new && mv -f $DIST/WtRunnerFutu/traders/.new $DIST/WtRunnerFutu/traders/libTraderEsunny.so
  cp $STAGE/validator/* $ROOT/dist/monitor/cfg_validator/
  mv -f $DIST/config.yaml.new-$TAG $DIST/config.yaml
  bash $ROOT/dist/monitor/wt_restart_option.sh
  bash $ROOT/dist/monitor/wt_restart.sh
  bash $ROOT/src/WtOptionCore/ui/optiontrader-ui/start_ui.sh stop
  bash $ROOT/src/WtOptionCore/ui/optiontrader-ui/start_ui.sh start
  sleep 8
  test \$(pgrep -x WtRunner | wc -l) -eq 1
  test \$(pgrep -x WtUftRunner | wc -l) -eq 1
  ! grep -E 'libWt(OptionCore|UftCore|FutuCore).*\(deleted\)' /proc/\$(pgrep -x WtRunner)/maps /proc/\$(pgrep -x WtUftRunner)/maps
  (cd $DIST && sha256sum -c $BK/configs.sha256) || true   # 若本次无配置变更，配置哈希必须一致
  ss -ltnp | grep -E ':8710|:8002'"
```

**验收清单**（全部打勾才算上线完成）：

- [ ] 新 `WtRunner` PID 存活，`WtUftRunner` PID 未变；
- [ ] 运行 `.so` md5 与本地构建产物一致；
- [ ] `Logs/Strategy/om_*_$(date +%F).log` 中 `schema walk` 与 `OQM` 均 `unknown=0`；
- [ ] `Alpha mode`、`Effective OQM cfg`、`sticky_base` 与预期一致；
- [ ] `8710` / `8002` 端口 LISTEN，UI 带 token 可打开且快照龄期正常；
- [ ] 启动后无 `PANIC` / `ERROR` / 段错误。

---

## 4. 回滚 SOP

```bash
$SSH "set -e
  DIST=$ROOT/dist/WtRunnerOption
  TAG=20261213-pre-<rev>     # 替换为发布时使用的备份标签
  cp -a $DIST/hft/libWtOptionCore.so.bak-$TAG $DIST/hft/libWtOptionCore.so
  cp -a $DIST/config.yaml.bak-$TAG $DIST/config.yaml
  bash $ROOT/dist/monitor/wt_restart_option.sh
  cp -a $ROOT/src/WtOptionCore/ui/optiontrader-ui/middleware/main.py.bak-$TAG $ROOT/src/WtOptionCore/ui/optiontrader-ui/middleware/main.py
  rm -rf $ROOT/src/WtOptionCore/ui/optiontrader-ui/frontend/dist
  cp -a $ROOT/src/WtOptionCore/ui/optiontrader-ui/frontend/dist.bak-$TAG $ROOT/src/WtOptionCore/ui/optiontrader-ui/frontend/dist
  bash $ROOT/src/WtOptionCore/ui/optiontrader-ui/start_ui.sh stop && bash $ROOT/src/WtOptionCore/ui/optiontrader-ui/start_ui.sh start"
```

> 注意：若故障版本运行期间产生过新成交，`generated/pnl_checkpoint_<tdate>.json` 与 `journals/` 会继续累积；回滚 `.so` 不会回滚成交与持仓，重启后依靠 SWEEP 门控等待柜台快照交叉校验。

---

## 5. 常见故障与处置

| 现象 / 日志关键字 | 根因 | 处置 |
|---|---|---|
| 重启后长时间无报价（非休市） | SimNow 结算确认固有延迟约 8–16 分钟；或恢复门等待首 tick / 快照突发静默 | 看 `Runner_*.log` 确认 CTP 登录与 `Trading channel ready`；确认 `channel_ready` 后已有新 `Position data updated` |
| `TradingState: Panic -> fill_price_deviation` | 成交价偏离发单价超阈值（实盘多为极端滑点/错价；**回测按对手价成交必误触发**） | 实盘：检查发单价格与流动性，人工确认后 RESUME；回放：设 `panic.enable_fill_price_checker: false` |
| `OQM: ... cancel ack stuck` / `instrument frozen` | 撤单确认丢失，看门狗重试耗尽后 `cancelAll` 并冻结该合约 | 检查交易通道回报；确认交易所侧无残留挂单后用 `RESUME` / 重启对账恢复（回测压缩时钟下属伪影） |
| `new-order send FAILED ... streak=k/5` → `retries exhausted` | 网关返回 0 且无回调；连续失败达到上限后暂停该价位重发 | 检查 `_forbiddenBackoff`、价格限值、通道状态；改变报价或下一 session 自动重置预算 |
| `FUTQMODE,<code>,off` 后仍有期货挂单 | 仅可能出现在 `a048b230` 之前旧版本 | 当前版本 `FUTQMODE off` 会清 desired 触发 `UT_CANCEL`；若仍残留，检查是否还有其他策略实例持有该合约 |
| 修改 `config.yaml` 重启后未生效 | `generated/hot_params.json` 启动回放覆盖了 YAML | 检查 `generated/hot_params.json` 的 `params`；用 UI `SETPARAM` 修改或在休市时备份并清理对应持久化键 |
| `quoting` 粘性消失、价差异常收窄 | `pricer.quoting:` 块存在但漏写 `sticky_base` / `improve_retreat_ratio`（缺键取 0.0） | 显式补齐 `0.5 / 3.0` 并校验重启 |
| `expiries missing underlyingCode: YYYYMM` | 12-07 强校验：`future` 类型必须逐月显式指定定价标的 | 为该 expiry 补 `underlyingCode` 与 `hedgeCode` |
| `aepInline=true REJECTED` | 生产误配回测内联开关 | 从生产配置删除 `aepInline`（代码已自动保持异步 worker，无需紧急处理） |
| 页面 `disconnected` / HTTP 403 | 未种 token cookie / **URL 把占位符尖括号 `< >` 也复制进了 `?token=%3C...%3E`** / 旧标签页失效 / `:8002` 进程退出 | 按 [`USER-MANUAL.md` §1](../src/WtOptionCore/ui/optiontrader-ui/docs/USER-MANUAL.md) 带**不带尖括号**的 `?token=ws-...` 重开（对照 `middleware.env` 的 `WTOPTION_UI_TOKEN`）；检查 `ui_middleware_guard.sh` |
| 收盘 `HedgeSessionEnd: close-flatten STILL ARMED ... flatten incomplete` | **时序误报**：disarm 在 close-passed 检测（session_end 之后）才执行，告警只看旗标 | 看同行 `netDelta≈0` 且 `hedgeOrdersLive=0` 即 flatten 成功（另 `non-zero gross position` 为按设计保留的期权腿，非 delta 未平） |
| `RiskSource risk_limits_ex BREACH: max_loss_per_day` | **告警线**（alarm-only）越限——顶层 `riskLimits.maxLossPerDay` 未配或与止损线脱节 | 核对 §1.3 双风控线表；修改后重启并核对 `Risk limits effective` 日志行（勿只改 `PnlLimit.max_daily_loss`） |
| `Auto-panic triggered by market risk signal` + `Toxicity <code> adverse_fills=6` | **毒性流保护**（60s 窗口单合约连续 6 笔不利成交，夜盘流动性差/单边行情易触发） | 属正常环境保护，约 300s（`recovery_sec`）自动恢复；**不要立即反复 RESUME**（状态未过期会立即再 Panic）；频繁误触发再评估上调 `panic_adverse_fills` |
| debug 日志 `iv=-1.0000 / -2.0000 / -3.0000` | **IV 求解哨兵**（`OptionPricer2::computeImpliedValues`）：`-1`=无盘口/远期或期限无效/单边盘口；`-2`=双边盘口但买卖 IV 价差 ≥ `bid_offer_vol_spread_cap`；`-3`=IV 求解抛异常（价格越出无套利边界） | 非垃圾内存；未启用远月（流动性差、宽价差）大量出现属预期；启用月若出现 `-2/-3` 需检查盘口质量与求解输入 |

---

## 6. 常用运维指令速查

UI 命令面板或 CommandBus 支持（详见 UI 手册）：

- `STOP` / `RESUME` / `PANIC`：停报价（保留撤单）/ 恢复 / 熔断；
- `QMODE,<code>,<on|off|close|auto>`、`QMODEE,<expiry>,<mode>`：单合约 / 单到期月报价模式；
- `FUTQMODE,<code|ALL>,<on|off>`：期货对冲腿报价开关（`off` 会同步撤销该腿挂单）；
- `ORDER,<code>,<B|S>,<price>,<qty>`、`CANCEL,<code>`、`CANCELONE,<localid>`：手动下单/撤单；
- `SETPARAM,<key>,<value>`：热参修改（写入 `hot_params.json` 并记 `param_audit.log`）。

---

## 7. 当前线上状态备忘（2026-12-15 更新）

- 运行版本：`43ae9587`，`.so` md5 `062fdbfebeeb45ba91aa09fa7a40d077`；期权进程 PID `2661360`（12-14 22:06 重启），中间件独立运行；`WtRunnerFutu` 独立运行不触碰；
- 线上 `config.yaml` 保留：`alpha.caps = 5/50/60`、5 个 alpha 暂全部 `enable: false`（`FrontFutSkew` 量纲修复前勿开）、`marketFreshTimeoutMs: 8000`、`sticky_base=0.5 / improve_retreat_ratio=3.0`；
- **双日亏线现状**：`signals.risk.PnlLimit.max_daily_loss = 500000`（PANIC 线）+ `riskLimits.maxLossPerDay = 500000`（12-14 补齐，告警线；如需预警梯度可调 400000，见 §2.2/§5）；
- **风控/标定冻结项**：`risk_prem_opt=1000`、`bail_pgn=0.8`、`Toxicity panic_adverse_fills=6` 维持不动（±20~30 盘中 delta 为设计稳态，勿收紧偏移参数）；
- **holidays.json**：线上 302 条覆盖至 `20271007`；本地仓库 `dist/common/holidays.json` 与 `src/WtOptionCore/replay/replay_common/holidays.json` 已补齐 2026–2027 共 302 条（2026-12-15）；
- 若后续开启 `riskLimits.maxStressLoss`：注意压力测试 vega 腿已修正 ×100，需按新量纲重新标定阈值。
