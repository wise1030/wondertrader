# WtOptionCore 项目运维手册

- **适用版本**：`fc4793a5` / 生产构建 `43ae9587`（2026-12-13 起，§7 为历史线上备忘）；**原生报价与 RFQ 运维章节（§2.2 增补行、§5 增补行、§6 增补命令、§8 专章）按 2026-12-23 `master` 代码（P4.1 + v6.3 + 终审修复）编写——相关代码在 `master` 中默认关闭 RFQ 自动回应，未经同批发布与 P5 授权灰度前，线上仍为 `buy_sell` 基线**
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
| RFQ 询价账本（未开自动回应） | `buy_sell` 下收到询价只在账本记 `Unsupported`（reason 含 `enable_rfq_response=false`），**零 RFQ pair 发单**，UI `RFQ` 面板只作审计 | 未开开关却出现 `RFQ pair sent` 或报价日志里非预期 `ReqQuoteInsert`（立即查 `quoting_mode`/`enable_rfq_response`） |
| RFQ 回应义务（灰度开启后） | UI `RFQ` 面板：`回应率`/`按时率` 符合灰度目标，`超时(expired)`/`被拒(rejected)`/`拦截(blocked)` 无异常突增，`RFQ活跃` 与 `continuousPairs` 合理；`om_quote` 日志偶发正常覆盖/回应记录 | `RFQ enqueue failed/dropped` 或 `AEP RFQ queue full`（队列超 4096 溢出丢询价）；`onTimeRate` 持续低于阈值；`BlockedByRisk` 因 `rfq_max_spread`/`rfq_min_qty` 单位配错而批量触发 |
| RFQ 网关与回声一致性 | 无 `ForQuoteSysID echo mismatch` / `EnquiryNo echo mismatch` 硬错误；CTP MD 会话无 `MD login failed` / `SubscribeForQuoteRsp batch failed` | 任何 `echo mismatch`（先保留真实订单跟踪并核对柜台回报，切勿手工伪造终态）；`OnRtnEnquiry skipped: unknown exchange` 持续出现（合约快照映射未就绪） |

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
# 注意：WtRunner/WtUftRunner 的 post-build 会复制可选插件，须先构建完整插件依赖再构建 Runner，
# 否则报 Error copying file ".../libTraderXTP.so"（2026-12-22/23 多次复现，非代码问题）
cmake --build ~/build/wt_rel_$REV --target ParserUDP ParserCTP ParserEsunny TraderCTP TraderCTPMini TraderCTPOpt TraderEsunny TraderXTP TraderFemas TraderMocker WtExeFact WtDataStorage WtDataStorageAD WtMsgQue WtRiskMonFact -j6
TEST_TARGETS=$(grep -oiP 'add_executable\(\Ktest_\w+' ~/wt_rel_src/WtOptionCore/CMakeLists.txt | tr '\n' ' ')
# 改动 OptionQuoteManager.h / OptionRfqLedger.h / UiSnapshotView.h 等公共头后必须同步重编全部 test_* 再跑（防 ABI 不同步假阳性）
cmake --build ~/build/wt_rel_$REV --target WtRunner WtUftRunner WtBtRunner WtOptionCore WtFutuCore WtHftStraFact WtUftCore WtBtCore TestUnits TestUnitsUft run_config_validator $TEST_TARGETS -j6
(cd ~/build/wt_rel_$REV/WtOptionCore && ctest --output-on-failure -j4)   # 须全部通过
python3 scripts/check_abi_headers.py ~/wt_rel_src/WtOptionCore          # 仅覆盖 WtOptionCore .h 闭包
# 凡改动 Includes/ITraderApi.h、IHftStraCtx.h、HftStrategyDefs.h、WtCore/TraderAdapter.h：
# 必须补 nm -DC / vtable 槽位抽查，并同批部署 WtRunner / WtUftRunner 与全部活动 Trader*.so（禁止只换 libWtOptionCore.so）

(cd src/WtOptionCore/ui/optiontrader-ui/frontend && npm ci --offline && npm run check && npm run build)   # tsc -b（非裸 tsc --noEmit）+ vitest + 协议同步 + 打包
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

**原生报价 / RFQ 插件与 SDK 动态库同批核对（涉及 RFQ 或报价接口发布时必查）**：

- **同批文件范围**：本次 RFQ 链路改动了 `ITraderApi.h`（`quoteInsertRfq`）、`IHftStraCtx.h`（`stra_quote_rfq`）、`HftStrategyDefs.h`（`on_rfq`）、`OptionQuoteManager.h`/`OptionRfqLedger.h` 等布局。部署必须**同批替换** `WtRunner`（含静态链接的 `WtCore`）、`hft/libWtOptionCore.so`、`traders/libTraderCTP.so`（以及启用的 `libTraderEsunny.so`/`libTraderCTPOpt.so`），严禁只换 `libWtOptionCore.so`。
- **SDK 动态库文件名与目录**：
  - `libTraderCTP.so` 位于 `dist/WtRunnerOption/traders/` 时，同目录必须有 **`thosttraderapi_se.so`**（TD）和 **`thostmduserapi_se.so`**（MD，注意**没有 `lib` 前缀**，MD 询价会话默认按这个名字经 `dlopen` 加载）；
  - `libTraderEsunny.so` 同目录必须有 **`libdstartradeapi.so`**（有 `lib` 前缀，默认 `esunnymodule` 拼出）；
  - 检查命令示例：
    ```bash
    ls -l dist/WtRunnerOption/traders/{libTraderCTP.so,thosttraderapi_se.so,thostmduserapi_se.so}
    ldd dist/WtRunnerOption/traders/thostmduserapi_se.so | grep 'not found' && echo "MISSING DEP" || echo "SDK ldd OK"
    ```
- **校验器同批**：`dist/monitor/cfg_validator/run_config_validator` 必须与它旁边的 `libWtOptionCore.so` 同批更新（`run_config_validator` 在 `src/WtOptionCore` 构建目录产出，拷贝时连同 `.so` 一起替换）。
- **旧插件隔离**：远程 `traders/`、`parsers/` 下历史 `.so` 备份/旧插件不要直接散落在活动加载目录（或确认扩展名非 `.so` 不被扫描），备份统一放 `dist/backup/<TAG>/`。
- 若本次发布**仅做二进制升级而不开启 RFQ**，保持线上 `quoting_mode` / `orderManager` 配置不变，验收时确认 `buy_sell` 下行为与升级前完全一致（4 日回放 `default.golden` 零 diff 是代码侧基线）。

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
| RFQ 全部 `Unsupported`（开启期望不符） | ① 策略总开关未开（`reason: enable_rfq_response=false (orderManager.option)`：`option` 的 `enable_rfq_response` 未开或其自身 `quoting_mode` 非 `quote` 被强制关闭；若写进了 `future` 节点会直接报 `unknown` 而不生效）；② 目标标的自身 OQM 非 `quote` 或基数非法（`reason: target OQM RFQ not enabled...`）；③ 合约无对应 OQM（`contract not managed by OQM`）；④ 网关 `quoteInsertRfq` 同步返回非 0（reason `gateway quoteInsertRfq unsupported or failed`） | 按 `reason` 前缀对号入座：①核对 `orderManager.option` 的 `quoting_mode: quote` 与 `enable_rfq_response: true`；②把该标的 OQM 自身 `quoting_mode` 设为 `quote`（`max_side_orders: 1`）；若启动报 `orderManager.future` 含策略级 `rfq_*` unknown，把 5 个策略键移到 `orderManager.option` 下 |
| RFQ 启动报 `unknown_key`（`orderManager.future` 下 `rfq_response_window_ms`/`rfq_warn_ms`/`rfq_max_*`/`enable_rfq_response`） | **P4.2 契约保护**：这 5 个是策略级参数，只允许写在 `orderManager.option`；放在 `orderManager.future` 会被 Schema 判 `unknown`（`unknown=5`）并由 Loader 打印明确 WARN（值不被读取） | 把错放在 `orderManager.future` 的该键剪切到 `orderManager.option`（已存在同名值时先合并确认，勿留重复键）；`orderManager.future` 下只保留 `rfq_min_hold_ms`/`rfq_max_spread`/`rfq_min_qty`/`rfq_pair_counts_as_continuous`/`rfq_cffex_continuous_covers` 本地键 |
| RFQ 批量 `BlockedByRateLimit` | `rfq_max_inflight_replaces` 切换中全局并发预算耗尽（`orderManager.option` 下值过小或设置后残留异常） | 这是自动入队即拒终态（区别于每秒限速的留队重试）；核对 `rfq_max_inflight_replaces` 配置值（`0`=不限）与切换耗时；预算在进 `Quoted` 或终态即释放 |
| RFQ 批量 `Expired` / 留队迟迟不发 | ① 通道未就绪 `m_rfqChannelReady=false`（队列保留直到窗口到期，**不会**误标 `Unsupported`）；② `rfq_max_responses_per_sec` 每秒预算不足留队重试；③ 双边报价风控 `blockBid/blockAsk` 未解除（风控块则直接 `BlockedByRisk`）或目标价无效 | 先查 TD `channelReady` 与报价风控门禁；核对 `rfq_response_window_ms`（ms，非秒）是否被误写成几十毫秒 |
| RFQ 刚发出又撤掉 / 留场时间不对 | `rfq_min_hold_ms` 内受保护不撤（除风控）；过 `minHold` 后若连续目标偏离（`!same`）撤旧；若目标 `same` 但 `rfq_pair_counts_as_continuous=false` 且 `heldMs > rfq_response_window_ms`（从 pair 发出时刻起算）也撤旧回落 | 核对 `rfq_min_hold_ms`（默认 3000ms）与 `rfq_response_window_ms`（默认 5000ms）的配比及 `rfq_pair_counts_as_continuous` 预期；调整须重启 |
| CTP DCE/CZCE 收不到询价（SHFE 正常） | 官方规则：DCE/CZCE 走 **MD `SubscribeForQuoteRsp`**，未开 `md_rfq_enabled` 或未订阅该合约；或 `thostmduserapi_se.so` 放错目录/`md_rfq_front` 写成 TD 地址/拼错 `md_rfq_*` 键名被静默忽略 | 按 [`OPTION_CONFIG_GUIDE.md` §5.4](OPTION_CONFIG_GUIDE.md) 跑键名自检脚本；确认 `thostmduserapi_se.so`（无前缀 `lib`）与 `libTraderCTP.so` 同目录；查日志 `[CtpMdRfqSession] MD RFQ session logined` 和 `RFQ subscription pass done` |
| `RFQ ForQuoteSysID echo mismatch` / `RFQ EnquiryNo echo mismatch`（`LL_ERROR`） | 柜台报价回报中的询价号与发送时记录不一致（柜台映射异常/串号）；CFFEX 已豁免比对（wire 不填） | **不要清状态或强平伪造终态**：代码保持真实订单跟踪、不自动解冻，立即收集前后 `QuoteRef`/`userTag`/`Reference` 日志联系券商核查回报映射 |
| `[TraderEsunny] OnRtnEnquiry skipped: unknown exchange`（`WARN`） | `DstarApiEnquiryField` 不带交易所字段，`ContractNo` 尚未在合约快照 `m_mapContractExchg` 建立映射 | 确认启动时合约快照（`OnRspContract`）已完成；偶发启动早期几条可接受（不伪造裸码路由），盘中持续出现则查 Esunny 合约表同步 |
| `AEP RFQ queue full` / UI `Overflow` 状态激增 | AEP `_rfq_queue` 超 4096 丢弃（5s 节流日志）或单合约 RFQ 超 64 条记 `Overflow` | 查是否有异常询价风暴或 worker 被长任务阻塞（同时看 `batchP99` / `mdOverflow`）；立即评估暂停该品种报价保护 |

---

## 6. 常用运维指令速查

UI 命令面板或 CommandBus 支持（详见 UI 手册）：

- `STOP` / `RESUME` / `PANIC`：停报价（保留撤单）/ 恢复 / 熔断；
- `QMODE,<mode>`（全局报价模式，`on/off/close/auto`）、`QMODES,<code>,<mode>`（**单合约**报价模式，如 `QMODES,SHFE.cu2612C100000,off`；旧写法 `QMODE,<code>,...` 是错的，会被判参数个数不足拒绝）、`QMODEE,<expiry>,<mode>`（单到期月报价模式）；
- `FUTQMODE,<code|ALL>,<on|off>`：期货对冲腿报价开关（`off` 会同步撤销该腿挂单）；
- `ORDER,<code>,<B|S>,<price>,<qty>`、`CANCEL,<code>`、`CANCELONE,<localid>`：手动下单/撤单；
- `SETPARAM,<key>,<value>`：热参修改（写入 `hot_params.json` 并记 `param_audit.log`；**RFQ `rfq_*` 配置不在热参白名单，`SETPARAM` 修改无效**）；
- `RFQRESPOND,<rfqKey>`、`RFQIGNORE,<rfqKey>`：人工优先回应 / 忽略单笔询价（`<rfqKey>` 为完整身份键 `交易日|stdCode|rfqId`，含 `|` 分隔符，无逗号）：
  - `RFQRESPOND`：要求 RFQ 已入账且未终态、`orderManager.option` 已开 RFQ 与 quote 模式、在窗口内、全局切换预算未满；将 OQM 队列中该笔置顶（`prioritizeRfq`），**价格由策略 worker 用当前实时理论价/风控计算，命令不接受外部价格参数**；
  - `RFQIGNORE`：从待回应队列移除该笔；若对应活跃 RFQ pair 在场则发撤单（等待真实终态，绝不伪造），并记账本 `Manual` 终态与 `AUDIT RFQIGNORE` 日志；
  - JSON 方式（供直连 `UiBridge` `127.0.0.1:8710` 的脚本使用）：`{"cmd":"rfq_respond","rfqKey":"<完整rfqKey>","cmdSeq":1001}` / `{"cmd":"rfq_ignore","rfqKey":"<完整rfqKey>","cmdSeq":1002}`，桥内转线格式并回 `ack`（直连桥时 `ack.cmdSeq` 等于原 `cmdSeq` 可精确关联）。**若经过浏览器 middleware，middleware 会把 `cmdSeq` 重编为其自身单调序号**（前端按钮因此仍走裸 CSV 并按时间窗提示错误），桥会拒绝 `rfqKey` 含逗号/换行/制表符或长度 `>200` 的请求。

---

## 7. 当前线上状态备忘（2026-12-15 更新）

- 运行版本：`43ae9587`，`.so` md5 `062fdbfebeeb45ba91aa09fa7a40d077`；期权进程 PID `2661360`（12-14 22:06 重启），中间件独立运行；`WtRunnerFutu` 独立运行不触碰；
- 线上 `config.yaml` 保留：`alpha.caps = 5/50/60`、5 个 alpha 暂全部 `enable: false`（`FrontFutSkew` 量纲修复前勿开）、`marketFreshTimeoutMs: 8000`、`sticky_base=0.5 / improve_retreat_ratio=3.0`；
- **双日亏线现状**：`signals.risk.PnlLimit.max_daily_loss = 500000`（PANIC 线）+ `riskLimits.maxLossPerDay = 500000`（12-14 补齐，告警线；如需预警梯度可调 400000，见 §2.2/§5）；
- **风控/标定冻结项**：`risk_prem_opt=1000`、`bail_pgn=0.8`、`Toxicity panic_adverse_fills=6` 维持不动（±20~30 盘中 delta 为设计稳态，勿收紧偏移参数）；
- **holidays.json**：线上 302 条覆盖至 `20271007`；本地仓库 `dist/common/holidays.json` 与 `src/WtOptionCore/replay/replay_common/holidays.json` 已补齐 2026–2027 共 302 条（2026-12-15）；
- 若后续开启 `riskLimits.maxStressLoss`：注意压力测试 vega 腿已修正 ×100，需按新量纲重新标定阈值。

---

## 8. RFQ 询价回应与原生报价灰度运维专章（2026-12-23 新增）

### 8.1 生产安全基线与分交易所通道速查

- **默认基线**：策略 `buy_sell`（普通双腿报单）+ `orderManager.option.enable_rfq_response: false`；即便券商把询价推过来，策略也只入 `OptionRfqLedger` 审计并标 `Unsupported`，**不发任何 RFQ 回应单**。`maxLossPerDay=500000` 等风控参数不因开 RFQ 调整。
- **柜台通道对照（代码已完成部分与外部依赖分开看）**：

| 柜台 / 交易所 | 询价下发通道 | 代码接收实现 | 报价接口与 `ForQuoteSysID`/`EnquiryNo` | 上线前外部确认 |
|---|---|---|---|---|
| CTP：SHFE / CFFEX | **TD 免订阅直推** | `TraderCTP::OnRtnForQuoteRsp`（已接入 `onRtnRfq`） | `ReqQuoteInsert`：DCE/CZCE 规则外默认填 `ForQuoteSysID`；**CFFEX 不填**（按时间窗报价认定） | 做市权限账号登录 TD 权限已开通（券商确认） |
| CTP：DCE / CZCE | **MD `SubscribeForQuoteRsp`** | 独立 `CtpMdRfqSession`（`TraderCTP` 内建，默认关） | 同上，`DCE/CZCE` **必须填** `ForQuoteSysID` | 券商允许做市账号同时开独立第二个 MD 会话订阅询价 |
| CTP：INE / GFEX | V3.5 官方指南未列 | 默认 `md_rfq_exchanges` 不含二者；TD 收到则 TD 路径也可接 | 默认填 `ForQuoteSysID`（可参数覆盖） | **必须先授权窗口实测/券商书面确认走 TD 还是 MD** |
| Esunny（各交易所） | **交易接口通知流 `OnRtnEnquiry`**（非行情接口） | `TraderEsunny::OnRtnEnquiry`（已接入 `onRtnRfq`） | `ReqOfferInsertNew` 填字符串 `EnquiryNo`，`ReplaceId=0` | 易盛交易席位报价权限与做市报价权限确认 |

- **CFFEX 特殊规则**：CFFEX 不依据 `ForQuoteSysID` 统计，而按“询价发出后交易所指定时间窗内是否对该合约报价”认定（官方指南举例 1 分钟，具体秒数以交易所现行规则为准）。本代码默认 `rfq_cffex_continuous_covers: true`（有健康活跃连续 pair 满足义务时直接记 `CoveredByContinuous` 不切换 pair）；若券商/交易所确认要求窗口内必须有**新发出的报价动作**，置 `rfq_cffex_continuous_covers: false` 即可逐笔发出 CFFEX 专用报价 pair（wire 上 `ForQuoteSysID` 仍为空）。另注意 CFFEX 期权报价只保证首笔 `OnRtnQuote`，后续状态以子单 `OnRtnOrder` 为准（框架现状一致）。

### 8.2 分阶段灰度 SOP（严格顺序，不得跳步）

> **前置硬条件**：独立测试/灰度账号与授权维护窗口；券商做市报价权限与席位书面确认；完成步骤 A/B 授权 Probe；CFFEX/DCE/CZCE 的窗口秒数、`ForQuoteSysID` 口径、`riskmon` 撤销/报价频率限制已标定。全程保持 `maxLossPerDay=500000` 等既有风控线不动。

1. **阶段 0：只观测审计（当前生产默认形态）**
   - 保持 `buy_sell` + `enable_rfq_response: false` 不变（但需部署已包含网关接收的发布版本并确认券商实际向该账号推送询价）；
   - 在交易时段观察 UI `RFQ` 面板：`收到(received)` 是否按预期增长、记录是否全部干净地标为 `Unsupported`（reason `enable_rfq_response=false`）、`direct`（`0`/`66`/`83`）与 `stdCode` 是否全部正确映射到预期交易所合约；
   - 验收点：连续一个完整交易日**零自动回应单**、无非预期 `Unsupported` 原因（特别是 `contract not managed by OQM` 比例过高说明网关收进了大量非策略管理合约询价，需在网关侧收敛或评估口径）、无 `RFQ enqueue failed/dropped`。
2. **阶段 1：单品种切连续 `quoting_mode: quote`（先验证连续原生报价本身，不开 RFQ 回应）**
   - 仅对灰度标的在 `orderManager.option` 配 `quoting_mode: quote`、`max_side_orders: 1`，保持 `enable_rfq_response: false`；确认 `run_config_validator` `errors=0 warnings=0 unknown=0`；
   - 同批发布后在休市窗口重启；核对 `Effective OQM cfg` 日志 `option: quoting_mode=quote valid=1`、UI `continuousPairs` 与原生报价在场正常、子单撤单/终态/成交归因无异常（CTP 重点观察 DCE 期货 / CFFEX 期权只首笔 `OnRtnQuote` 下子单状态跟踪是否正常；Esunny 重点观察合并 `OnRtnOffer` 与子单去重、成交量不回退）；
   - 验收通过后再进入阶段 2；若连续原生报价本身存在稳定性问题，立即按 §8.3 回退 `buy_sell`，不得带病开 RFQ。
3. **阶段 2：小预算开启单标的 RFQ 自动回应**
   - **按 P4.2 分层契约配置**（详见 [`OPTION_CONFIG_GUIDE.md` §5.3.1](OPTION_CONFIG_GUIDE.md)）：
     - 5 个策略级参数只写在 **`orderManager.option`**（**不要写进 `orderManager.future`**，否则判 `unknown`）：`enable_rfq_response: true`（同时 `orderManager.option.quoting_mode` 须为 `quote`）、`rfq_max_inflight_replaces: 1`、`rfq_max_responses_per_sec: 1`（首轮保守各 1）、`rfq_response_window_ms`（P5 实测窗口，默认示例 5000ms 仅起点，OQM 本地窗口会自动同步该值无需各处重复写）、`rfq_warn_ms`（默认 2000ms）；
     - 参与回应的标的 OQM 自身须设 `quoting_mode: quote`（`max_side_orders: 1`）；`rfq_min_hold_ms`（最小留存 ms）与 `rfq_max_spread`/`rfq_min_qty` 等本地义务参数写在**对应 OQM 所在节点**（`orderManager.option` 或 `orderManager.future` 均可，窗口会自动对齐 master 且同步时复核 `minHold < window`）；
   - 按交易所设 `rfq_max_spread`（**先换算为价格绝对单位**：`跳数 × tick_size`，例如 CFFEX 10 跳×0.2 点=`2.0`）和 `rfq_min_qty`（每腿手数）；若开 CFFEX 且已确认窗口内新报价口径，按需设 `rfq_cffex_continuous_covers`；
   - CTP 若含 DCE/CZCE：在 `tdtraders.yaml` 对应 `TraderCTP` 条目加网关配置（**范围收敛到策略管理合约**）：
     ```yaml
     # dist/WtRunnerOption/tdtraders.yaml -> traders: 下对应 module: TraderCTP 条目内追加（示例）
     md_rfq_enabled: true                 # YAML 原生布尔，不加引号
     md_rfq_front: "tcp://<MD前置IP>:<端口>"  # MD 前置地址（字符串），非 TD 地址
     md_rfq_exchanges: "DCE,CZCE"         # 字符串！不是数组
     md_rfq_instruments: ["<原生合约代码1>", "<原生合约代码2>"]  # 可选；非空时优先于按交易所枚举，精确收敛范围
     # 若不写 md_rfq_instruments，建议至少写品种白名单收敛：
     # md_rfq_products: "m,c"
     # 可选覆盖默认值（一般无需改）：
     # md_rfq_batch_size: 1000            # 合约条数/批 [1,2000]
     # md_rfq_batch_interval_ms: 1000     # 毫秒，批间间隔
     # md_rfq_periodic_sec: 300           # 秒！周期重订阅秒数，<=0 关闭
     ```
     保存后运行 §5.4 自检脚本确认 `unknown_keys=[]`，确认 `thostmduserapi_se.so` 与 `libTraderCTP.so` 同目录，`tdtraders.yaml` 通过重复键检查。
   - 休市重启后验收：`[CtpMdRfqSession] MD RFQ session logined` → `RFQ subscription pass done: N instruments`（核对 `N` 与预期管理合约数一致！如果 `N` 远大于预期说明漏配 `md_rfq_instruments`/`md_rfq_products` 导致全所枚举）；盘中观察首笔 RFQ：状态从 `Queued` → `Quoted`（发出后 `minHold` 内不撤）、`bidLocalId/askLocalId` 与 OQM 挂单一致、账本预算占用回落（后续新 RFQ 能继续进入切换）、`responseRate`/`onTimeRate` 合理、零 `echo mismatch`。
4. **阶段 3：逐步放量**
   - 只有在小预算连续多日稳定、回报无丢终态（遵守既有保守冻结原则，不自动查询/解冻/合成终态）、交易所义务完成率达标后，才逐步放宽 `rfq_max_inflight_replaces` / `rfq_max_responses_per_sec` 与品种范围。

### 8.3 回退与应急 SOP（重要：配置键非热参！）

- **`rfq_*` 与 `quoting_mode` 都不是 `SETPARAM` 热参**，`hot_params.json` 也不会存它们。盘中仅修改磁盘上的 `config.yaml` **不会立即生效**：
  - **盘中立即止血（无需重启进程）**：用命令面板 `PANIC`（熔断全撤停报，风险最小）或 `STOP`（停报价）/`QMODES,<code>,off`（单合约停报价）暂停相关合约报价；对单笔不想要系统回应的询价可在 RFQ 面板点“忽略”（或 `RFQIGNORE,<rfqKey>`，停止该 `rfqKey` 自动回应并撤其在场 RFQ pair）。通道异常时若出现 `CancelStuck`，按保守冻结原则处理，不要反复强撤或伪造终态。
  - **休市 / 维护窗口永久回退配置**：
    1. 若只退回“不开 RFQ 但保留连续原生 quote”：将 **`orderManager.option.enable_rfq_response`** 改为 `false`（只有这一处需要改；`orderManager.future` 下不要放 `enable_rfq_response` 等同名策略键，否则触发 `unknown` 校验告警），休市重启进程生效；
    2. 若连连续原生报价也回退：将 `quoting_mode` 改回 `"buy_sell"`（Loader 会自动把 `enable_rfq_response` 强制 `false` 并 WARN），同时把 `tdtraders.yaml` 里 `md_rfq_enabled` 改回 `false`（避免关闭策略后仍维持无用途的 MD 订阅会话）；
    3. 若是二进制整体回滚：严格按 **§4 回滚 SOP** 整套回滚同批 `WtRunner` + `libWtOptionCore.so` + `libTraderCTP.so`（+ `libTraderEsunny.so`）等文件并重启，禁止只回滚其中一个 `.so` 造成 vtable/ABI 混配；
    4. 回滚前核对持仓、未成交挂单与 PnL 快照交叉校验（`generated/pnl_checkpoint_<tdate>.json` / `journals/` 含故障期间真实成交，回滚二进制不回滚成交）。
