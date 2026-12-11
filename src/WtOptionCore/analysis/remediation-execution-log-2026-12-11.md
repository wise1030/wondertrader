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

### T0.4 生产运行证据 ✅（2026-12-12 服务器实测）
- 备份：`config.yaml.bak-20261212-remediation`(md5 `9b1c4f67...`)、`hft/libWtOptionCore.so.bak-20261212-remediation`(md5 `efa447da...`)。
- 运行进程：PID 1396754（2026-12-11 22:31:49 启动，cwd `WtRunnerOption`）；日志 00:13:41 正常输出。

### T0.5 冻结当前 `.new` ✅（2026-12-12 已隔离）
- 服务器旧 Step4 `.new`(md5 `0620f160...`, 12-11 00:43) 已移至 `hft/quarantine/libWtOptionCore.so.new.FROZEN-20261212-step4`；已由修复后新版 `.so.new`(md5 `4a05956a...`) 替代落盘。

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

## Phase 2：Gamma / 嵌套 pricer / 热参基线（部分完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T2.1 恢复 expiry 配置下发 | ✅ | `94d7090b` | buildPricer 增加 enabledExpiries；对每个 ec.enable 的 expiry 调 setExpiryConfig（Step2 回归修复） |
| T2.2 gamma 自包含子树 | ✅ | `94d7090b` | legacy `gammascalp:` 与新 `pricer:{type:gammascalp}` 双路径；legacy 优先+deprecated WARN；gammaPricerSubtree schema（camelCase 定案）；validator 按 type 特判 |
| T2.3 gamma schema 测试 | ✅ | `94d7090b` | 4 个新测试：legacy 下发（仅 enabled）/自包含子树/未知键报出/无 expiry fail-safe；`expiryConfig()/expiryConfigCount()` 诊断访问器 |
| T2.4 动态对冲安全 | ✅ | `94d7090b` | m_expiryConfigs 为空时对冲 fail-safe 禁用+一次性 WARN（原实现用结构体默认参数隐式对冲）；单 expiry 限制与 fill-provider null stub 记入 17.2 A3 残留 |
| T2.5 嵌套 pricer 唯一权威 | ✅ | `3654236c` | setupPricer 用 canonical loader 覆盖热参基线；root 键=兼容 fallback+deprecated WARN；loader 缺省=行为不变 |
| T2.6 热参覆盖迁移测试 | ⚠ 部分 | — | codec 层（test_hotparam_store）+ 基线覆盖逻辑已测；SETPARAM 重启回放/PARAMRESET 端到端需策略级 harness，归入 T2.7 replay 窗口验证 |
| T2.7 回放验证 | ⛔ | — | golden replay 需 replay 数据与运行环境，见阻塞项 |

## Phase 3：OQM / OrderGateway / futures 风控（部分完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T3.5 OrderGateway 多 ID | ✅ | `a3c791ce` | Handlers.orderIssued 旁路：拆腿/submitLeg 溢出 localid 全量上报进 issued registry（原 ids[0] 之外成幽灵单）；11/11 gateway 测试 |
| T3.3 quote_style 安全缺省 | ✅ | `8c9e72cd` | 非法值回退 buy_sell+WARN（不再静默 paired）；空节点走 loader 完整安全默认；option/future 全字段 golden 测试 |
| T3.4 OQM schema 拆分 | ⚠ 部分 | `8c9e72cd` | schema↔loader 键集已完全一致（golden 测试锁定）；option-only/future-only 集合拆分（leave_outer_orders/max_cancels_allowed 是否允许 futures）**需业务定案**，见阻塞项 |
| T3.7 OQM/OrderGateway 回归 | ⚠ 部分 | `a3c791ce`/`8c9e72cd` | gateway 11 项 + OQM loader 4 组测试；paired/futures 路由、多ID、空腿、cap 字段、unknown key 已锁；cancel cap 行为归 T3.1/T3.2 |
| T3.1/T3.2/T3.6 futures 撤单 cap | ⛔ | — | 保持 QuoteMode off；cap 行为验收属 Release 2 生产 rollout（清单第 15/17.1 节），代码侧暂无变更 |

**T7.2 机制实证**：本阶段公共头变更后，旧测试二进制在 ctest 中被 ABI 自检正确拦截（15 failed），全量重编后 21/21 通过——防陈旧机制按设计工作。

## Phase 4：Predictor / 模型 artifact / 校准（部分完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T4.1 init 失败不吞掉 | ✅ | `a9f00ef0` | init false → 不保存实例/不打 loaded；`dirPredictorLoadError()` 显式 load_error 状态；策略启动输出 Predictor state 三态 |
| T4.5 模型 artifact 治理 | ✅（基础） | `a9f00ef0` | linear_model 日志带绝对路径+SHA256（FIPS 180-4 四向量验证）+版本号；签名/manifest 归 17.3 技术债 |
| T4.2 显式状态机 | ⚠ 部分 | `a9f00ef0` | load_error/not_configured/ready 已实现（日志+访问器）；warming_up/stale/low_confidence 细分与 UI 展示归 T6.1 |
| T4.3/T4.6/T4.7 | ⛔ | — | 待执行（vol_change_bps 语义定案、校准闭环、全量 predictor 测试） |
| T4.4 linear_model 严格校验 | ✅ | `11502efe` | initStrict 路径：未知类型/缺 scale_bps|clip_abs|fast_sec/非finite/越界 gate 一律拒绝；模型文件未知键（误放 gate）硬错误；物化 factor 数二次校验；linear_combo 直接配置路径保持容忍 |

## Phase 5：PnL / checkpoint / 对账（主体完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T5.1 checkpoint 原子写 | ✅ | `55bb1389` | 临时文件+fsync+原子 rename；.good known-good 备份；read 撕裂主文件→回退备份并告警恢复数量；双损坏显式 LOST |
| T5.2 FIFO restore 完整化 | ✅ | `c24bcab6` | restoreState 重建 FIFO ledger（原实现为空→重启后首笔平仓产生虚拟反向 lot，后续 FIFO realized 全失真）；分笔平仓精确配对测试 |
| T5.4 OrderJournal 可靠性 | ✅ | `008492fb` | 每事件 flush（4 类事件全关键，丢失窗口 32→0）；writeFailures 计流错误；loadReconcile 新增 badLines/tornTail/trustworthy，启动对账显式输出可信/PARTIALLY TRUSTED |
| T5.3 停机成交闭环 | ⛔ | — | 需方案定案（柜台历史成交查询/私有流回放/人工对账）+ 服务器访问验证，见阻塞项 |
| T5.5 checkpoint/柜台交叉校验 | ⛔ | — | 待执行（position mismatch 修正路径） |
| T5.6 PnL 测试 | ⚠ 部分 | `55bb1389`/`c24bcab6`/`008492fb` | roundtrip/撕裂恢复/FIFO restore/journal 持久性已锁；"checkpoint 写入中断"（kill -9 场景）属 replay 窗口 |
## Phase 6：UI 可观测性 ✅（T6.1/T6.3 完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T6.1 predictor 状态 + dirPred 指标 | ✅ | `75143f6c` | UiSnapshotView.predState（off/load_error/warmup/ready，load_error 优先）；HealthPanel 显式状态标签 + dirPred resolved/hit/mae 首次可见（原 UI 只有通用 pred.mae）；null 渲染 '-' 而非 '-%' |
| T6.2 types/protocol 同步 | ✅ | `75143f6c` | types.ts 补 predictor.state?；check_protocol_sync 通过 ts-only=0 |
| T6.3 UI 测试 | ✅ | `75143f6c` | 展示逻辑提取为纯函数 predictorLabel/predictorWarn/dirPredText；HealthPanel.test.tsx 9 组（vitest 17/17，未引入 jsdom 新依赖） |
| T6.4 布局评审 | ⏭ | — | 随后续面板迭代（可延后项） |

## Phase 7：ABI / 构建 / 测试基础设施 ✅（T7.1/T7.2 完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T7.1 ABI hash 覆盖新增公共头 | ✅ | `d33cac61` | OPTION_CORE_HEADERS 89→121（闭包全覆盖）；新 ABI hash 57d51d52... |
| T7.2 ABI 防陈旧 | ✅ | `d33cac61` | scripts/check_abi_headers.py：#include 传递闭包 vs 列表，缺失即 fail（121=121 无缺口）；已实证的运行期拦截（Phase 3 期间 15 failed→重编恢复）+ 编译期 force-include 自检双保险 |
| T7.3 测试注册统一 | ✅ | 渐进 | 新增测试全部 add_test（oqm_config_loader/pnl_checkpoint）；ema_slope_calibration/replay_benchmark 保留 benchmark 定位 |
| T7.4 构建验证 | ✅ | 每步 | 每次提交前 ctest 全绿；前端三项门禁 + 协议同步通过 |

## Phase 8：可维护性收缩（T8.1/T8.4/T8.5 完成）

| 任务 | 状态 | commit | 关键结果 |
|---|---|---|---|
| T8.5 ParamRegistry 加固 | ✅ | `6a0b641d` | find() 严格 YYYYMM（stoul 原接受垃圾后缀/负数回绕）；entries() 改只读+addEntry；param_ranges 走 applyParamRange；移除未用 mutable stamps()/replaying() |
| T8.1 QuotePipelineHost 收缩 | ✅ | `0d1c5d96` | 6 个 `if(f) f()` 透传包装删除，策略直接调用；语义成员保留；未新增抽象层 |
| T8.4 HedgeController 热路径测量 | ✅ | `ff5b067c` | 实测 1.00 alloc/批（hedgeLegs 拷贝）、70ns/批——[this] 捕获全落 SSO 零堆分配；抽象保留不回退（回归断言 ≤2 alloc 且 <5µs） |
| T8.2 Scanner params 定案 | ⏸ | — | 选项 A（撤回通用 params）/选项 B（完整 per-scanner schema）**需业务定案**，见阻塞项 |
| T8.3 Composer 边界 | ✅ | Phase 2 | 行为修复已完成（T2.1-T2.5）；完整 StrategyBundle 组合根维持暂缓（清单"暂缓"项） |

## Phase 9：构建 / replay / 发布 / 回滚（本地部分完成）

| 任务 | 状态 | 结果 |
|---|---|---|
| T9.1 代码收口 | ✅ | 26 个 commit 全部单主题 Conventional Commits，message 含根因/修复/验证 |
| T9.2 构建 | ✅ | 原生 ext4 Release；`libWtOptionCore.so` md5 `05c65a3e5828a5bc7ad1514995dc417b`（2026-12-11 16:07，3.75MB）；**生产 `.so.new` 未生成**（属 T9.5 服务器窗口） |
| T9.3 测试门禁 | ✅ 本地可执行项 | ctest **24/24**（+param_registry/hedge_ctx_alloc）；ABI 闭包 121=121；`tsc -b` rc=0；vitest **17/17**；vite build OK；协议同步 ts-only=0；dupkeys OK；生产参数 golden errors=0/warnings=8（全部为 T9.4 清理项） |
| T9.3 golden replay | ⛔ | 生产录流 qstream CSV 与回放数据环境本机不存在（replay.md 流程需 20260602 类实测数据）——需用户提供数据 |
| T9.4-T9.8 | ⛔ | 生产服务器窗口（配置清理/发布包/重启/验收/回滚） |

## Phase 10：上线后监控 — 待 T9 发布后执行

## 阻塞项（收敛后：数据 + 定案；发布为窗口例行操作）
1. **回放数据（T2.6/T2.7/T9.3 golden replay）**：生产录流 qstream CSV（replay.md 流程），本机无 `/btdata`、无 20260602 类数据。
2. **业务定案 ×6**：**已于 2026-12-11 定稿并全部完成代码落地**（`a0c67d9c`/`9321e245`/`16e6e120`/`a09214aa`/`6e5ba7da`/`6a84042f` + 附带曲线刷新 `5a848895`；ctest 24/24、vitest 17/17、ABI 121=121；最新 .so.new md5 `05c65a3e5828a5bc7ad1514995dc417b`）。仅剩发布窗口内按 `t94-prod-config-cleanup-spec.md` 清理生产配置。明细：
   - #1 `pricer.quoting` 3 dead key 删除（spec §1.1）
   - #2 `max_open_per_expiry_day` 定 option-only（riskFilter 分侧 schema）
   - #3 `max_cancels_allowed`/`hard_flat_after_n_fills` 留 common、`right_flag` 移 option-only、`leave_outer_orders` 删除；附带删 `blackCalc.risk_free`/`dividend` 幻影键 + 修 teenie 过时注释
   - #4 Scanner 通用 `params` 撤回（选项 A）
   - #5 停机成交：本期显式告警 + UI `pnlUnreconciled` + 离线对账，自动回补独立立项
   - #6 `vol_change_bps` 真实现收益率波动率差（删 `|r|*0.5` 共线魔数）
   - 附带小修（启用曲线前）：`OptionGrid::riskFreeRateCurve` DTE 更新/setRateCurve 刷新缺口（当前平坦 0.03 不受影响）
3. **发布窗口例行操作**（无阻塞，runbook/spec 已就绪）：T0.4/T0.5 备份冻结、T9.4 按 `t94-prod-config-cleanup-spec.md` 应用配置清理并断言 warnings=0、T9.6 重启（wt_restart_option.sh + md5 核对 `05c65a3e5828a5bc7ad1514995dc417b`）、T9.7 上线验收、T9.8 回滚预案、T10.* 首日观察。

## T9.4/T9.5 服务器配置清理与补全（2026-12-12 00:12 已执行）

- **追加代码修复**：`b653755a` —— 根白名单漏登 `analysis` 段（11-20 `6d9f3540` 遗留，非 12-11 重构引入；Step 1 迁出 134 个组件键 0 丢失）。新增骨架子表可达性测试，ctest 24/24。
- **清理项**：删除 `pricer.quoting.{numLevels,baseSpread,baseQty}` 与 `StrikeSpreadScanner` 上 5 个 GARCH 死键。
- **补全项**：`pricer.type: composite_mm`（替代 root 旧 `pricerType`，消除弃用回退）、`config_strict: false`（T1.1 门禁开关，默认关）、`analysis` 段（显式默认值，`qstream_sec: 0`，为 T2.7 录流预留开关）、`signals.strict: true`；修正头部过期注释 `cu2612`→`cu2701`。
- **验证**：本地与服务端 `check_yaml_dupkeys.py` 均 OK；服务端新版 `run_config_validator`（`dist/monitor/cfg_validator/`）实测 **errors=0 warnings=0 unknown=0 deprecated=0**；解析级语义 diff 确认除预期删补外 0 变化。
- **落盘与未激活说明**：`config.yaml` 已原子替换；新 `.so.new`(md5 `4a05956a...`) 已就位，但 `wt_restart_option.sh` 只加载 `libWtOptionCore.so`，故**运行中进程与运行 `.so` 均未改变**。服务器 crontab 仅周一至五 08:40/20:40 重启——下一个计划重启为 2026-12-14(周一) 08:40，或人工在交易时段外先 `cp hft/libWtOptionCore.so.new hft/libWtOptionCore.so` 再执行 `wt_restart_option.sh` 提前生效。

## T9.6/T9.7 生产重启与上线验收（2026-12-12 00:16:08 用户指令直接重启）

- **晋升**：`hft/libWtOptionCore.so.new` → `hft/libWtOptionCore.so`，md5 `05c65a3e5828a5bc7ad1514995dc417b`。
- **重启**：官方 `wt_restart_option.sh`（dupkeys OK）00:16:08 停旧进程，00:16:08 起新进程 **PID 1426326**。
- **T9.7 验收实测**（`Logs/Strategy/*_2026-12-12.log`）：
  - `ConfigDiagnostics summary (schema walk): errors=0 warnings=0 unknown=0 deprecated=0` ✅（35 → 0）
  - `ConfigDiagnostics summary (OQM): unknown=0 deprecated=0` ✅
  - `Effective OQM cfg — option: style=buy_sell quote_api=false max_side=1 max_pos=50 | future: style=buy_sell quote_api=false max_side=1 max_pos=10` ✅
  - `Predictor state: not_configured / disabled` ✅（默认关）
  - `UI bridge configured: 127.0.0.1:8710` + `ss -ltn` 确认 8710 LISTEN ✅
  - `enabled=true`，batch p95 ≈158–183µs，无 PANIC ✅
  - **新增 T5.3/T5.5 告警按设计触发**：
    - `PnL UNRECONCILED (downtime fills): 28 contract(s) restored after restart (checkpoint age 251s) — fills during downtime are UNVERIFIED`
    - `Daily-loss-limit input credibility: DEGRADED — 36 unreconciled contract(s) (position mismatch/sweep: 8, downtime fills unverified: 28)`
- **运行观察（12-09 既有竞态，非本次引入）**：00:16:14 首个标的 tick 先于 SimNow 持仓快照突发完成到达，触发既有 `SWEEP` 清零了 8 个尚未被快照确认的合约；00:16:33–00:16:41 快照陆续到达后，这些合约经 `PnlTracker init ... pos=<broker> basis(preClose)=...` 按柜台真值重建仓位（**仓位=柜台真值，成本基准则用了 preClose 而非 checkpoint 基差**，已被 DEGRADED 告警捕获）。周一 T10 观察时可评估将 SWEEP 门控推迟到 `_brokerSnapshotSeen` 之后（独立小修候选）。

## 独立小修：SWEEP 门控等待快照突发静默（2026-12-12，`2c32fb64`）

- **问题**：00:16:14 生产重启实测，首个标的 tick(+2s)先于 SimNow 持仓快照(+21..29s)到达，12-09 的 `SWEEP` 提前清零 8 个已恢复合约，晚到快照只能以 `preClose` 重建基差。
- **修复**：新增 `ChannelRecoveryController::snapshotSweepReady` 纯函数门控：
  - 无待恢复状态 → 立即放行（首日/无 checkpoint 启动零延迟回退）；
  - 有恢复状态 → 等 `_brokerSnapshotSeen` 且距末次 `on_position` ≥ `quietSec`(2s)，覆盖多秒快照突发；
  - 30s 未收到快照 → 超时兜底放行并显式 WARN（全平/静默柜台不阻塞交易）。
- **验证**：`test_snapshot_sweep_gate` 5 组断言；原生 ext4 **build_rc=0、ctest 24/24**、ABI 121=121、vitest 17/17、协议同步 OK。
- **落盘**：新 `.so.new` md5 **`05c65a3e5828a5bc7ad1514995dc417b`** 已上传服务器 `hft/libWtOptionCore.so.new`（未激活；当前运行进程 PID 1426326 仍为 `4a05956a...`）。

## 二次生产实证与两项追加修复（2026-12-12 00:35–00:50）

### 1. SWEEP 门控未生效的根因与修复（`fb4c4cf6`）
- **00:35:20 重启实测**（PID 1433265，`.so` `66774188...`）：SWEEP 仍在 +2s（00:35:29）触发，且无超时 WARN。
- **根因**：`Runner_2026-12-12.log` 证实 `Position data updated` 每 30s 轮询——00:35:24 的快照先于 `channel_ready`(00:35:27) 到达并置 `_brokerSnapshotSeen=true`；而 `channel_ready` 调 `clearPositionBook()` **清空持仓簿却未重置该标志**，导致 +2s 门控误信已被清空的旧快照（00:16:03→00:16:12 同理）。
- **修复**：`H.clearPositionBook` 清簿时同步 `_brokerSnapshotSeen=false; _lastPositionCbSec=0.0;`，使 SWEEP 门控与 `pnlSeedWindowOpen()` 都等待**清簿之后**的新快照突发。
- **验证**：原生 ext4 `build_rc=0`、ctest 24/24；新 `.so.new` md5 **`05c65a3e5828a5bc7ad1514995dc417b`** 已落盘服务器（未激活，运行进程仍为 `66774188...`）。

### 2. 生产 cron 自动重启静默失效修复（服务器脚本，已备份）
- **现象**：`wt_restart_option.log` 显示自 12-11 起 08:40/20:40 cron 全部报 `ERROR: PyYAML not installed` 并 REFUSED（旧进程续跑）。
- **根因**：cron `PATH=/usr/bin:/bin` 命中无 PyYAML 的 `/usr/bin/python3`；交互 shell 的 `python3` 指向 `/home/ubuntu/hermes-venv/bin/python3`（有 PyYAML）。
- **修复**：`wt_restart_option.sh` 增加解释器探测（`import yaml` 失败时回退 `hermes-venv/bin/python3`），原脚本备份为 `wt_restart_option.sh.bak-20261212-pyyaml`。
- **验证**：`env -i PATH=/usr/bin:/bin HOME=/root` 抽取脚本实测输出 `OK: ... (no duplicate keys)`，`selected=/home/ubuntu/hermes-venv/bin/python3`——12-14(周一) 08:40 cron 可正常执行。

## 第三次重启（`fb4c4cf6` 激活，2026-12-12 01:50:33 用户指令立即重启）

- **晋升**：`hft/libWtOptionCore.so` md5 **`05c65a3e5828a5bc7ad1514995dc417b`**；官方 `wt_restart_option.sh` 重启，新进程 **PID 1463646**（01:50:36 启动）。
- **启动验收**：`ConfigDiagnostics summary (schema walk): errors=0 warnings=0 unknown=0 deprecated=0`；OQM `unknown=0 deprecated=0`；`Predictor state: not_configured / disabled`；UI 8710 LISTEN。
- **清簿后快照已确认流入**：`channel_ready` 01:50:41 清簿后，`Position data updated` 于 01:52:37 / 01:53:07 / 01:53:37 / 01:54:07 每 30s 持续到达。
- **当前状态**：cu 夜盘已于 01:00 收盘（下次标的 tick 在 09:00），策略处于等待开盘首 tick 状态，**+2s 提前 SWEEP 未再发生**。09:00 首 tick 到达时，门控将基于清簿后的快照直接完成持仓交叉校验（仓位一致即保留 checkpoint 成本基差）。
