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

## 阻塞项（需用户/服务器）
1. **T0.4/T0.5**：生产服务器访问（备份、冻结 `.new`）。
2. **T0.3 生产 config.yaml 本体**：当前 fixture 只有 `strategies.hft[0].params`；完整 `config.yaml`（含通道、orderManager 等根级段）尚未拉取，T9.4 前需补齐。
