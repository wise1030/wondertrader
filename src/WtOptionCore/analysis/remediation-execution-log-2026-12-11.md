# 修复清单执行日志

- **清单**：`config-composition-remediation-checklist-2026-12-11.md` v1.1
- **分支**：`fix/option-remediation-20261211`（worktree：原生 ext4，无 `WtFutuCore` 未提交改动）

## Phase 0：基线与安全准备

### T0.1 修复分支 ✅
- [x] worktree `option-remediation-20261211` 从 `0cffcdaf` 建立并切换到修复分支。
- [x] `git status src/WtFutuCore` 干净（0 个改动文件）——主树上的 WtFutuCore 未提交改动不进入本分支。

### T0.2 测试基线 ✅（2026-12-11 记录）
| 项 | 结果 |
|---|---|
| CMake configure（Release, 原生 ext4） | OK，ABI hash `c81b53fb836459890070279b19ffd5b9c8e439e58684bcd35916ec21282ac6f1` |
| `ctest`（WtOptionCore 模块） | **20/20 passed**（0 failed, 2.34s） |
| `test_ema_slope_calibration`（未注册二进制） | rc=0 |
| `npx tsc -b` | rc=0 |
| `npx vitest run` | **8/8 passed** |
| `npx vite build` | OK（1.32s） |
| `check_protocol_sync.py` | OK，ts-only=0 |

注：`test_replay_benchmark` 为 benchmark（T7.3 定案保留不注册）；未纳入基线门禁。

### T0.3 生产配置证据 ✅
- [x] fixture：`analysis/evidence/prod_strategy_params_20261211.yaml`（来自 `/tmp/opencode/prod_strategy_params.yaml`，纯策略参数，无账户/连接信息，grep 验证 0 命中）。
- [x] `check_yaml_dupkeys.py`：OK，无重复键。
- [x] **修复前 ConfigValidator 输出**：`analysis/evidence/validator_before_20261211.txt` —— **35 条 UNKNOWN 告警**，与审计 D1–D6 分类完全对应：
  - `ui.*` 6 条（D2：真实消费键被误报）
  - `pricer.quoting` numLevels/baseSpread/baseQty 3 条（D5：dead key）
  - `riskLimits.pnlMarkGuard*` 2 条（D2）
  - `signals.alpha[].params.weight` 5 条 + `signals.risk[].params` 5 条（D1：generic walker 盲区）
  - `scanners[]` 14 条（D1 + D5：StrikeSpreadScanner 上出现 GARCH 私有键）
- [x] 新增 `tools/run_config_validator.cpp`（+ CMake 目标，不注册 add_test）：独立运行三个 validator；显式初始化 `WTSLogger` level=warn——**实证 `m_logLevel` 默认 `LL_NONE` 时全部告警静默丢弃**（T1.1 缺陷确认）。

### T0.4 生产运行证据 ⛔ 需服务器访问
- 服务器备份 config/`.so`、进程版本、启动日志、UI snapshot 快照：**需要生产服务器访问或用户提供**，本地无法执行。

### T0.5 冻结当前 `.new` ⛔ 需服务器访问
- 本地 `dist/WtRunnerOption/hft/` 仅有 `libWtOptionCore.so`（11-17 构建），无 `.new` 文件；生产服务器上的 `.new` 标记/删除需服务器操作。
- **纪律提醒**：本分支发布前必须重新构建新 `.so.new`，不允许直接重启旧 `.new`。

### T0.6 风控默认关 ✅（基于生产 fixture 验证）
- [x] 无 `gammascalp` 段、无 `pricer.type: gammascalp` → gamma off。
- [x] 无 `predictor` 段 → predictor off。
- [x] `signals.alpha[]` 全部 `enable: false`（Toxicity/PnlLimit 风控信号 enable: true——为既有生产行为，非本期新能力）。
- [x] option/future `enable_quote_api: false` → futures QuoteMode off。
- [x] 无 Scanner 新参数（`params` 子树）。

## 已识别的实证补充
- 生产 params 中 StrikeSpreadScanner 带 `garch_omega/alpha/beta/warmup_returns/annualization_factor`——T1.7 D5 dead key 问题在生产配置中真实存在，T9.4 生产 config 准备时必须清理。

## Phase 1：Config / Schema / Validator 治理 ✅（代码侧全部完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T1.1 结构化校验结果 | ✅ | `20e127c5` | ValidationIssue/ValidationResult；strict 门禁（默认 off）；stderr 独立输出通道；depth>8 显式 ERROR；golden 35 条逐条一致 |
| T1.2 ownership 表 | ✅ | 本文件 | 见下表 |
| T1.3 D1 专用 validator 接管 | ✅ | `405aef50` | generic walker 退出 signals/scanners 子树；validateSignals 补入口键检查；新增 validateScanners；predictor 走 component schema（单一权威） |
| T1.4 D2 补真实消费键 | ✅ | `405aef50` | pnlMarkGuard*、max_open_per_expiry_day、hard_flat_after_n_new_orders、batch_validate.*、ui.* 全部入 schema（消费者已核实） |
| T1.5 D3 补读取 | ✅ | `76ee6a9b` | use_cross_expiry_corr/trade_shock_interval/panic_blackout_interval 实装（默认=结构体默认，行为等价）；order_delay_ms 出 schema |
| T1.6 D4 热参隔离 | ✅ | `405aef50` | trade_shock_ticks 出 config schema |
| T1.7 D5 GARCH 作用域 | ✅ | `2422ffd9` | scannerGarch() 专属 schema；loader/validator 双侧按类型作用域；quoting dead key 精确报出 |
| T1.8 D6 ForwardSpread | ✅ | `e2ea036e` | signalParams 补 ForwardSpread{weight}；注册表盘点测试 alpha=7/risk=2 全覆盖 |
| T1.9 三向一致性 | ✅ | `e2ea036e` | 注册↔schema + schema↔parser 消费测试 |
| T1.10 golden 校验 | ✅ | evidence | `validator_before_20261211.txt`(35) → `validator_after_t13_t14.txt`(8)；剩余 8 条全部为生产配置待清理项（T9.4） |
| T1.11 启动汇总 | ✅ | `20e127c5` | stderr 横幅 + om_cmd summary；UI 显示归 T6 |

**golden 演进**：35 → 8 条告警。剩余 8 条：pricer.quoting.numLevels/baseSpread/baseQty（D5 dead key）+ 5 条 GARCH 键误配（非 GarchScanner）——均为生产配置清理项，代码侧无残留。

### T1.2 ownership 表（生效版）
- root skeleton（含 ui 显式 schema 后的例外见下）：`ConfigValidator::schema()`
- 组件段：`ComponentSchemas::forSection()`（pricer/gammascalp/orderManager/riskFilters/scannerThrottle/signals/predictor/ui/pricer.batch_validate）
- signals/scanners 子树：专用 validator（validateSignals/validateScanners），generic walker 不进入
- predictor 子树：component schema（`predictor.*`），generic walk 覆盖，typo 可检出
- 注册↔schema↔parser 一致性：`test_config_schema` 5 个测试（no_dual_authority / zero_false_positives / structured_result / registered_signals / keys_consumed）

**验收**：`ctest` 20/20 通过（每步提交前均验证）；真实生产 params 校验 0 新增误报、dead key 精确报出、typo 精确报出。

## 阻塞项（需用户/服务器）
1. **T0.4/T0.5**：生产服务器访问（备份、冻结 `.new`）。
2. **T0.3 生产 config.yaml 本体**：当前 fixture 只有 `strategies.hft[0].params`；完整 `config.yaml`（含通道、orderManager 等根级段）尚未拉取，T9.4 前需补齐。
