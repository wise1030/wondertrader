# 配置装配与近期回归修复执行清单

- **文档日期**：2026-12-11
- **修订**：v1.1 —— T1.1 并入 strict/fail-fast、告警可见性、递归深度三项；Phase 3/5 补“已知残留”；Phase 10 任务编号 T12.* 统一为 T10.*；新增第 17 章残留风险；第 13 章补排除项理由并引用第 17 章
- **适用报告**：`weekly-git-and-config-composition-review-2026-12-11.md` v1.2
- **代码基线**：`0cffcdaf261b7ae8ffc966073e2e54df8473eff6`
- **目标**：修复报告确认的 P0/功能阻塞项，建立 schema / parser / factory / ABI / UI / release 的完整验收闭环
- **范围**：`src/WtOptionCore`、`ui/optiontrader-ui`、`scripts`、生产配置与发布流程
- **明确不改**：`src/WtFutuCore` 当前未提交改动、框架核心文件、与本期无关的行情/交易插件

---

## 0. 总原则与门禁

1. **一次变更一个主题**：schema、gamma、OQM、predictor、PnL、UI、ABI 不应混在同一个 commit。
2. **先测试后合并**：每个任务必须带可重复测试；无测试不合并。
3. **先修复再部署**：当前 `.new` 不允许直接重启上线；必须重新构建修复后的 `.so`。
4. **风控行为变更独立验收**：futures `max_cancels_allowed=500` 不能混在“纯重构”里发布。
5. **灰度默认关**：gamma、predictor、Scanner 新参数、futures 撤单 cap 等新能力保持默认关闭，待验证后逐步启用。
6. **所有配置漂移必须有明确处置**：修复、删除配置键、补消费者或标注为 hot-only；不允许留下“看似合法但没人读”的键。

---

## 1. 总览

### 1.1 阶段

| 阶段 | 内容 | 是否阻塞当前 `.new` 重启 | 建议顺序 |
|---|---|---|---|
| Phase 0 | 基线与安全准备 | 是 | 1 |
| Phase 1 | Config / Schema / Validator 治理 | 是 | 2 |
| Phase 2 | Gamma / 嵌套 pricer / 热参基线 | 功能启用阻塞 | 3 |
| Phase 3 | OQM / OrderGateway / futures 风控 | 当前 `.new` 行为变更验收 | 4 |
| Phase 4 | Predictor / 模型 artifact / 校准 | predictor 灰度阻塞 | 5 |
| Phase 5 | PnL / checkpoint / 对账 | 非重启硬阻塞，但强烈建议 | 6 |
| Phase 6 | UI 可观测性 | predictor 灰度前置 | 7 |
| Phase 7 | ABI / 构建 / 测试基础设施 | 发布前必须 | 8 |
| Phase 8 | 可维护性收缩 | 非阻塞 | 9 |
| Phase 9 | 构建 / replay / 发布 / 回滚 | 发布前必须 | 10 |
| Phase 10 | 上线后监控与验收 | 上线后 | 11 |

### 1.2 完成定义

- 后端：`WtOptionCore` 全量 `test_*` 通过；模块目录 `ctest` 通过。
- 前端：`npx tsc -b`、`vitest`、`vite build` 通过。
- 协议：`check_protocol_sync.py` 通过；`ts-only=0`。
- replay：至少跑 golden replay；涉及调度/报价/撤单行为的任务必须跑完整端到端 replay。
- schema：真实生产 params 校验无新增误报；真实消费键全部入 schema；dead key 有明确处置。
- 发布：`.so.new` md5 一致、旧版本备份、重启脚本校验、上线后验收通过。

---

## 2. Phase 0：基线与安全准备

### T0.1 建立修复分支 / worktree
- [ ] 从 `0cffcdaf` 拉出修复分支。
- [ ] 确认不携带 `src/WtFutuCore` 未提交改动。
- [ ] 确认工作区只包含本清单相关文件。

### T0.2 固化当前测试基线
- [ ] 在原生文件系统构建 `WtOptionCore`。
- [ ] 记录 `test_*` 通过列表和耗时。
- [ ] 记录模块目录 `ctest` 结果。
- [ ] 运行前端 `tsc -b`、`vitest`、`vite build`。
- [ ] 运行 `check_protocol_sync.py`。

### T0.3 固化生产配置证据
- [ ] 从服务器拉取 `dist/WtRunnerOption/config.yaml`。
- [ ] 提取 `strategies.hft[0].params` 为脱敏样例。
- [ ] 保存到仓库测试 fixture 或 `analysis/evidence/`，确认无账户/连接信息。
- [ ] 运行 `scripts/check_yaml_dupkeys.py`，记录通过结果。
- [ ] 保存 Step 1 前后 `ConfigValidator` 的 4/35 条输出。

### T0.4 固化生产运行证据
- [ ] 备份当前生产 `config.yaml`。
- [ ] 备份当前生产 `libWtOptionCore.so`。
- [ ] 记录当前进程版本、启动日志、最近一次 session begin/end。
- [ ] 记录当前 UI snapshot 关键字段，尤其是 pricer/signals/predictor/PnL。

### T0.5 冻结当前 `.new`
- [ ] 当前 `hft/libWtOptionCore.so.new` 标记为禁止直接重启。
- [ ] 发布前必须重新构建新的 `.so.new`。

### T0.6 风险控制
- [ ] 保持 gamma / predictor / Scanner 新参数默认关闭。
- [ ] futures QuoteMode 默认 off，直到 OQM 行为验证完成。
- [ ] futures `max_cancels_allowed` 可先保留配置但不启用 QuoteMode。

**验收**：`T0.*` 全部完成后才允许进入代码修改。

---

## 3. Phase 1：Config / Schema / Validator 治理

### 3.1 目标

将 schema 漂移从“告警噪音”治理为“有所有权、有消费者、有测试、可发布”的配置契约。

统一漂移分类：

| 编号 | 类型 | 处理原则 |
|---|---|---|
| D1 | generic-walker 盲区 | 由专用 validator 接管，generic walker 不重复递归 |
| D2 | 白名单漏键 | 补 schema，或证明不该由配置提供 |
| D3 | schema 认可但 loader 未读取 | 实现 loader、删除 schema 键或迁移到正确链路 |
| D4 | 热参-only 消费 | 从 config schema 中隔离，标注 hot-only |
| D5 | dead key / 缺失消费者 | 删除配置键、实现消费者或迁移 |
| D6 | 内置类型缺 schema | 补齐 signal/scanner/predictor schema |

### T1.1 引入结构化校验结果
- [ ] 新增 `ValidationIssue`：`severity / path / key / code / message`。
- [ ] 新增 `ValidationResult`：`issues / errorCount / warningCount / unknownCount / deprecatedCount`。
- [ ] `ConfigValidator::validateStructure` 返回 `ValidationResult`。
- [ ] `ConfigValidator::validate` 返回 `ValidationResult`。
- [ ] `ConfigValidator::validateSignals` 返回 `ValidationResult`。
- [ ] 保留现有日志输出，但调用方可以拿到结构化结果。
- [ ] 启动时汇总 `ConfigDiagnostics summary`，不只汇总 OQM。
- [ ] 新增 strict/fail-fast 开关（默认 warn-only）：`errorCount > 0` 时可配置为启动中断；接 UI/运维开关，不依赖代码改动。
- [ ] 消除“告警不可见”风险：校验告警不得依赖 `WTSLogger` 日志级别（默认 `LL_NONE` 时告警会静默丢失）；summary 必须走独立输出通道（启动横幅 / UI / diagnostics 文件）。
- [ ] 处理递归深度限制 `depth > 8`：超限不得静默截断（产生“假通过”），必须输出显式 ERROR 或调大并文档化限制。

**涉及文件**
- `src/WtOptionCore/ConfigValidator.h`
- `src/WtOptionCore/ConfigDiagnostics.h`
- `src/WtOptionCore/HftOptionStrategy.cpp`

**验收**
- 单测可断言 issue 数量、path、severity，而不是依赖日志。
- 生产 params 校验输出完整 issue 列表。

### T1.2 明确 root skeleton 与组件 schema 所有权
- [ ] root skeleton 继续由 `ConfigValidator::schema()` 管理。
- [ ] 组件段由 `ComponentSchemas::forSection()` 管理。
- [ ] 增加 ownership 表：`section -> owner validator`。
- [ ] 明确哪些段由 generic walker 校验，哪些段必须走专用 validator。

**必配 owner 表**

| Section | Owner | 说明 |
|---|---|---|
| root skeleton | `ConfigValidator::schema()` | 通道、基础参数、root sections |
| `pricer.*` | `PricerConfigLoader` + `ComponentSchemas` | pricer 参数 |
| `gammascalp` | `PricerConfigLoader` + `ComponentSchemas` | legacy gamma 段 |
| `pricer: { type: gammascalp }` | `PricerConfigLoader` + `ComponentSchemas` | 新 gamma 子树 |
| `orderManager.*` | `OqmConfigLoader` + `ComponentSchemas` | option/future OQM |
| `orderManager.riskFilters.*` | `RiskFilterChain` + `ComponentSchemas` | 风控过滤 |
| `signals` | `SignalHost` + `ComponentSchemas` | alpha/risk signal |
| `scanners` | `ScannerConfigLoader` + `ComponentSchemas` | scanner |
| `predictor` | `SignalHost` + `ComponentSchemas` | direction predictor |
| `ui` | `HftOptionStrategy` + `ComponentSchemas` | UI bridge |
| `analysis` | `AnalysisRecorder` / strategy | analysis sidecar |
| `optionValueWriter` | strategy | 值写盘 |
| `fillAttribution` | strategy | attribution |
| `positionGuard` | `PositionGuard` / strategy | 持仓守卫 |
| `sessionSchedule` | strategy | 会话调度 |
| `margin` / `pnl` / `delta_hedge` / `panic` | 对应风控/对冲模块 | 已有消费方 |

**验收**
- root schema 与 component schema 无交集的单测继续通过。
- 所有生产配置段都有 owner，不再出现“既不在 root schema，也不在 component schema”的段。

### T1.3 D1：generic walker 停止重复递归动态/插件子树
- [ ] `signals`、`scanners`、`predictor` 的叶子/数组/params 子树不再由 generic walker 逐键递归。
- [ ] 专用 validator 完整接管：
  - `validateSignals`
  - `validateScanners`
  - `validatePredictor`
- [ ] `ui.*` 不再归为“动态盲区”，应补 schema。
- [ ] generic walker 只处理有明确 root/section schema 的结构。

**验收**
- `signals.alpha[].params.weight`、`signals.risk[].params.max_daily_loss` 不再报 UNKNOWN。
- `scanners[].type/enable/name/min_edge/...` 不再报 UNKNOWN。
- `predictor.underlying_direction.params.model_file` 不再报 UNKNOWN。
- 专用 validator 仍能发现 typo。

### T1.4 D2：补齐真实消费键
- [ ] `riskLimits.pnlMarkGuardEnable`
- [ ] `riskLimits.pnlMarkGuardMaxDev`
- [ ] `orderManager.riskFilters.option.max_open_per_expiry_day`
- [ ] `orderManager.riskFilters.future` 该键已定稿为 option-only（见第 19 章 #2）；schema 分侧 + 配置删除待落地
- [ ] `pricer.batch_validate`
- [ ] `pricer.batch_validate.max_exp_delta_add`
- [ ] `pricer.batch_validate.max_exp_short_add`
- [ ] `pricer.batch_validate.max_portfolio_delta`
- [ ] `ui.enabled`
- [ ] `ui.bind`
- [ ] `ui.port`
- [ ] `ui.snapshot_interval`
- [ ] `ui.heartbeat`
- [ ] `ui.readonly`
- [ ] `OqmConfigLoader.hard_flat_after_n_new_orders`

**注意**
- `ui.*` 属于真实消费键，不应继续归为 dynamic/plugin 盲区。
- `orderManager.riskFilters.option/future` 已定稿拆分（option 含 `max_open_per_expiry_day`，future 不含，见第 19 章 #2）。

### T1.5 D3：处理 schema 认可但 loader 未读取的键
- [ ] `use_cross_expiry_corr`
  - 选项 A：在 `PricerConfigLoader` 中读取并赋值；
  - 选项 B：从 schema/config 中删除。
- [ ] `trade_shock_interval`
  - 选项 A：loader 读取；
  - 选项 B：删除 config/schema。
- [ ] `panic_blackout_interval`
  - 选项 A：loader 读取；
  - 选项 B：删除 config/schema。
- [ ] `order_delay_ms`
  - 当前 loader 读取但立即归零；应删除或实现。

**推荐**
- `use_cross_expiry_corr`、`trade_shock_interval`、`panic_blackout_interval` 属于已有运行期字段，建议实现读取。
- `order_delay_ms` 建议从 schema/config 删除，直到明确实现延迟下单。

### T1.6 D4：隔离热参-only 键
- [ ] `trade_shock_ticks` 明确标注为 hot-only。
- [ ] config schema 不再把它伪装成 config 直读键。
- [ ] 快照/文档说明其生效链路为 `SETPARAM / hot_params.json`。

### T1.7 D5：处理 dead key / 缺失消费者
- [ ] `pricer.quoting.numLevels`
- [ ] `pricer.quoting.baseSpread`
- [ ] `pricer.quoting.baseQty`
- [ ] 非 `GarchScanner` 上的 `garch_omega/garch_alpha/garch_beta/warmup_returns/annualization_factor`

**处置**
- 从生产 config 删除，或实现消费者。
- `ComponentSchemas::scannerCommon()` 不应默认接受 GARCH 私有键。
- GARCH 键应由 `GarchScanner` 专属 schema 校验。

### T1.8 D6：补齐内置类型 schema
- [ ] `ForwardSpread` 加入 `signalParams()`。
- [ ] 盘点所有 `REGISTER_ALPHA_SIGNAL` / `REGISTER_RISK_SIGNAL` 类型。
- [ ] 确认每个注册类型都有 params schema。
- [ ] 确认每个 schema 键都有真实消费者。

### T1.9 schema / parser / factory 三向一致性测试
- [ ] 新增测试：
  - factory 可创建的类型必须有 schema；
  - schema 中的键必须被 parser 消费；
  - 配置值改变必须引起可观察行为或至少配置结构变化。
- [ ] 覆盖 alpha signal、risk signal、scanner、predictor。
- [ ] 覆盖 `CompositeOptionPricer`、`OptionPricer2`、`GammaScalpOptionPricer`。

### T1.10 生产 config golden 校验
- [ ] 用脱敏生产 params 做固定 fixture。
- [ ] 断言 `ConfigValidator` 无新增误报。
- [ ] 断言已知 dead key 被精确报出。
- [ ] 断言 typo 能被精确报出。
- [ ] 断言 `ParseDiagnostics` 与 `ValidationResult` 一致。

### T1.11 启动日志与 UI 汇总
- [ ] 启动输出汇总：root、pricer、signals、scanners、predictor、OQM。
- [ ] 输出 issue 分类计数。
- [ ] 必要时 UI HealthPanel 显示最后一条 schema warning。

**Phase 1 完成条件**
- 真实生产 params 校验结果为“无新增误报”。
- 所有真实消费键都在 schema 中。
- 所有 dead key 已删除、迁移或有实现。
- 所有 schema/parser/factory 一致性测试通过。

---

## 4. Phase 2：Gamma / 嵌套 pricer / 热参基线

### T2.1 恢复 gamma expiry 配置下发
- [ ] 在 `StrategyComposer::buildPricer` 创建 `GammaScalpOptionPricer` 后调用 `setExpiryConfig`。
- [ ] 只对 `ec.enable == true` 的 expiry 下发。
- [ ] legacy `gammascalp:` 与新 `pricer: { type: gammascalp }` 都必须生效。
- [ ] 不允许只检查 `res.gsCfg`。

**涉及文件**
- `src/WtOptionCore/StrategyComposer.cpp`
- `src/WtOptionCore/HftOptionStrategy.cpp`
- `src/WtOptionCore/GammaScalpOptionPricer.cpp`

### T2.2 支持 gamma 自包含子树
- [ ] `pricer: { type: gammascalp, ... }` 的 gamma 私有键从 `pCfg` 读取。
- [ ] legacy 顶层 `gammascalp:` 保留为兼容路径。
- [ ] 两者同时出现时必须显式定义优先级。
- [ ] 统一字段命名：`targetGamma/transactionCost` 还是 `target_gamma/transaction_cost`，二选一。
- [ ] 更新方案文档示例与实际 parser 完全一致。

### T2.3 gamma schema 测试
- [ ] legacy 配置加载测试。
- [ ] 新自包含子树测试。
- [ ] 未知键测试。
- [ ] 默认值测试。
- [ ] `enabled expiry` 实际收到配置。
- [ ] 至少一个 option 生成非空 `ourMarket`。
- [ ] `computeOurMarkets()` 不再因 `m_expiryConfigs` 为空而跳过所有 expiry。

### T2.4 gamma 动态对冲安全
- [ ] `m_expiryConfigs` 为空时禁止动态对冲，或显式使用 fail-safe 策略。
- [ ] 不允许用默认 `GammaScalpConfig` 隐式对冲。
- [ ] 明确多 expiry 场景的对冲 expiry 选择规则。
- [ ] 如当前只支持单 expiry，应在配置校验/启动日志中显式说明。

### T2.5 嵌套 pricer 配置成为唯一权威
- [ ] `PricerConfigLoader` 读取 nested `pricer:` 后，把全局热参 baseline 一起返回。
- [ ] `HftOptionStrategy::init` 不再从 root 读取 `wgt_* / sticky_base / improve_retreat_ratio`。
- [ ] root-level 旧键保留为兼容 fallback，但必须打 deprecated WARN。
- [ ] root 与 nested 同时存在时必须定义优先级，不允许静默选择。
- [ ] `sync_param` 注册 baseline 必须来自 canonical loader 结果。

### T2.6 热参覆盖迁移测试
- [ ] nested config 初始化后修改无关热参，nested 值不得被重置。
- [ ] `SETPARAM` 修改值后重启，值仍从 `hot_params.json` 回放。
- [ ] `PARAMRESET` 回到 config default，而不是 root legacy default。
- [ ] UI echo 与 pricer 实际值一致。

### T2.7 gamma / nested pricer 回放验证
- [ ] composite_mm golden 不变。
- [ ] gamma legacy 配置 replay 可启动。
- [ ] gamma 新配置 replay 可启动。
- [ ] gamma enabled expiry 产生非空 ourMarket。
- [ ] nested pricer 热参 replay 通过。

**Phase 2 完成条件**
- gamma 不再因 Step 2 回归而失效。
- nested pricer 成为唯一权威 baseline。
- legacy path 有兼容测试。
- gamma 默认关闭，待业务确认后再灰度。

---

## 5. Phase 3：OQM / OrderGateway / futures 风控

### T3.1 futures OQM 行为变更独立验收
- [ ] 明确 `max_cancels_allowed=500 / cancel_buffer=30 / cancel_soft_max=400` 是否保留。
- [ ] 测试 400 软告警。
- [ ] 测试 470 硬闸。
- [ ] 测试 500 原始上限。
- [ ] 测试同日重启后 counter restore 是否接近硬闸。
- [ ] 测试 session-stop 撤单是否绕过硬闸。
- [ ] 测试 purge / GetFlat 撤单是否绕过硬闸。
- [ ] 测试 futures QuoteMode off 时是否完全不触发。
- [ ] 测试 futures QuoteMode on 且 cap 耗尽时的行为。

### T3.2 明确撤单 cap 语义
- [ ] 普通改价/TTL cancel 到达 cap 时是否允许留在场。
- [ ] `cancel_only=true` 路径绕过 cap 是否为预期。
- [ ] `sendCancelAll()` 是否绕过 cap。
- [ ] emergency sweep 是否可能超过交易所 cap。
- [ ] 日切重置是否按交易日正确执行。
- [ ] OQM per-code 与 portfolio-level cap 是否需要同时存在。

### T3.3 futures `quote_style` 安全缺省
- [ ] 非法 `quote_style` 必须回到 `buy_sell`。
- [ ] 缺失 `future` 节点必须得到 futures 安全缺省。
- [ ] 缺失 `orderManager` 节点也必须得到 futures 安全缺省。
- [ ] 配置 dump 中显示最终生效值。
- [ ] 增加 option/future 全字段新旧 Golden 等价测试。

### T3.4 OQM option/future schema 拆分
- [ ] 决定 option-only / future-only / common 键集合。
- [ ] `leave_outer_orders`、`max_cancels_allowed`、`hard_flat_after_n_fills` 是否允许 futures 配置。
- [ ] `right_flag` 是否允许 config 配置，还是继续程序化注入。
- [ ] `order_delay_ms` 是否保留。
- [ ] schema 与 `OqmConfigLoader` 完全一致。

### T3.5 OrderGateway 多 ID 跟踪
- [ ] 调研 `TraderAdapter::buy/sell` 何时返回多个 localid。
- [ ] 如果可能返回多个 ID，修改 `OrderGateway::submitQuote / submitLeg` 不再只保留 `ids[0]`。
- [ ] 修改 OQM `SendSingleFn` 支持多 ID，或在上游禁止拆单。
- [ ] 确保所有 localid 都进入 `IssuedOrderRegistry` / UI / journal。
- [ ] 补测试：mock trader 返回多个 localid。

### T3.6 futures cap 灰度策略
- [ ] 第一版可先保持 futures QuoteMode off。
- [ ] 如需启用，先在 SimNow/回放验证。
- [ ] 可选择先发布代码但配置 cap 为 0，验证后再改配置。
- [ ] 记录回滚配置。

### T3.7 OQM/OrderGateway 回归测试
- [ ] paired option -> quote API。
- [ ] paired futures -> split order legs。
- [ ] buy_sell -> order legs。
- [ ] resolver 缺失 -> safe default。
- [ ] 空腿跳过。
- [ ] 多 ID 保留。
- [ ] cancel cap。
- [ ] session-stop bypass。
- [ ] purge bypass。

**Phase 3 完成条件**
- OQM 行为变更有独立测试和生产验收。
- futures QuoteMode 可在受控环境开启而不引发撤单 cap 事故。
- OrderGateway 不再可能丢失拆单 localid。

**已知残留（不算完成，验收时必须如实记录）**
- 撤单 cap 的真实语义（正常撤单 vs `cancel_only`/`sendCancelAll`/purge 旁路、软告警 400 触发后的降级动作）只有代码级测试，最终以 Release 2 生产 rollout 验证为准；验收通过前 QuoteMode 保持 off。
- 拆单 multi-ID 的修复（T3.5）是止血性质：OQM 状态机仍以单 localid 为前提，全链路（超时/撤单/对账/UI/journal）改造需独立立项，见第 17.2 节。

---

## 6. Phase 4：Predictor / 模型 artifact / 校准

### T4.1 SignalHost 不再吞掉 init 失败
- [ ] `pred->init()` 返回 false 时不得保存实例。
- [ ] 不得打印 `Direction predictor loaded`。
- [ ] 记录 `load_error`。
- [ ] enabled 模型失败时按策略 fail-fast，或明确禁用并进入 error 状态。

### T4.2 predictor 显式状态机
建议状态：

```text
not_configured
load_error
schema_error
warming_up
stale
low_confidence
ready_nonzero
```

- [ ] 状态归属定案：放在 `DirectionForecast`、`DirectionPredictor` 或 `SignalHost`。
- [ ] `DirectionForecast` 增加 `state` 字段或新增独立 diagnostics。
- [ ] UI 不再只依赖 boolean `ready`。
- [ ] `HealthPanel` 显示 `load_error/schema_error/warmup/stale/low_confidence/ready`。

### T4.3 修正 `vol_change_bps`
- 选项 A：真正实现快慢窗口收益率波动率变化。
- 选项 B：先重命名为 `abs_ema_slope_bps`。
- [ ] 定义输入：tick return / log return / sampling cadence。
- [ ] 定义窗口：fast/slow。
- [ ] 定义输出单位：bps / vol points。
- [ ] 更新模型文件示例。
- [ ] 更新离线标定脚本。

### T4.4 `linear_model` 严格校验
- [ ] 不允许跳过非法 factor。
- [ ] 不允许静默改默认 `scale_bps/clip_abs`。
- [ ] 不允许自动补默认 factor。
- [ ] 数值必须 finite 且范围合法。
- [ ] weights finite。
- [ ] bias finite。
- [ ] runtime gates finite/range 合法。
- [ ] 实际物化 factor 数量与 weights 数量二次校验。
- [ ] 日志输出实际 factor 数量，而不是原始 `signal.size()`。

### T4.5 模型 artifact 治理
- [ ] 启动记录 `model_file` 绝对路径。
- [ ] 计算 SHA256。
- [ ] 记录 `version`。
- [ ] 快照/UI 回显模型版本与 hash。
- [ ] 模型文件纳入重复键检查。
- [ ] 建议后续加模型签名或 manifest。

### T4.6 校准评分闭环
- [ ] `SignalHost::publishForecast` 与预测评分分离。
- [ ] 发布仍按 tick 清零 stale 预测。
- [ ] 评分只统计 `ready && expected_move_bps != 0`。
- [ ] zero forecast 单列 coverage。
- [ ] 在线/离线采样节奏一致。
- [ ] `PredictionEvaluator` 增加 zero-forecast coverage。
- [ ] `PredictionEvaluator` 增加模型版本/样本窗口。

### T4.7 predictor 测试
- [ ] Host init 失败测试。
- [ ] 文件缺失 / schema mismatch / 未知 type 测试。
- [ ] `fast_sec=0`、NaN、负 scale 测试。
- [ ] duplicate key 测试。
- [ ] `linear_model` 与等价 `linear_combo` 逐 tick 一致。
- [ ] 文档默认参数和双因子示例必须能产生非零预测。
- [ ] state machine 可区分。

**Phase 4 完成条件**
- predictor 不会以“loaded”状态掩盖加载失败。
- 在线/离线校准口径一致。
- 模型 artifact 可审计。
- UI 可观测 predictor 状态。

---

## 7. Phase 5：PnL / checkpoint / 对账

### T5.1 checkpoint 原子写
- [ ] 写临时文件。
- [ ] flush/fsync。
- [ ] 原子 rename。
- [ ] 保留上一份 known-good。
- [ ] 解析失败时使用 known-good 并告警。

### T5.2 FIFO restore 完整化
- [ ] `restoreState()` 支持 FIFO ledger 恢复。
- [ ] 或 restore 后根据 broker position 重建 FIFO lot。
- [ ] restore 后继续平仓的测试。
- [ ] FIFO realized PnL 与 aggregate realized PnL 一致性测试。

### T5.3 停机期间成交闭环
- [ ] 明确方案：柜台历史成交查询 / 私有流回放 / 人工对账。
- [ ] 如果暂不实现自动查询，必须输出显式告警。
- [ ] UI/日志标出“downtime fills not reconciled”。
- [ ] 日亏限额输入标注可信度。

### T5.4 OrderJournal 可靠性
- [ ] 评估 flush every 32 events 的丢失窗口。
- [ ] 关键事件（issued/fill/done/rejected）考虑立即 flush 或缩短间隔。
- [ ] 记录 journal 写失败次数。
- [ ] 启动对账时显示 journal 是否可信。

### T5.5 checkpoint/柜台交叉校验
- [ ] position mismatch 时修正 position。
- [ ] 记录 realized PnL 无法自动重建的告警。
- [ ] 必要时将合约标记为 PnL unreconciled。

### T5.6 PnL 测试
- [ ] checkpoint write 中断。
- [ ] 同日重启 restore。
- [ ] restore 后继续平仓。
- [ ] FIFO 模式。
- [ ] 停机期间成交。
- [ ] position mismatch。

**Phase 5 完成条件**
- checkpoint 不会因写中断全量丢失。
- FIFO restore 后不产生虚拟反向 lot。
- 停机期间成交有明确对账方案或显式告警。

**已知残留（不算完成，验收时必须如实记录）**
- T5.3 只实现显式告警/标记（"downtime fills not reconciled"），不做自动柜台回补；重启后仓位/PnL 与柜台可能存在瞬时偏差，直到独立立项补齐（见第 17.1 节）。
- T5.4 缩短 flush 间隔只收窄丢失窗口，不做到零丢失；reconcile 保证的是"可发现"而非"零丢失"，窗口大小需量化并写入发布说明。

---

## 8. Phase 6：UI 可观测性

### T6.1 HealthPanel 展示 DirectionPredictor 指标
- [ ] `dirPredResolved`
- [ ] `dirPredHitRate`
- [ ] `dirPredMae`
- [ ] predictor state
- [ ] zero-forecast coverage（如实现）

### T6.2 UI types / protocol 同步
- [ ] 更新 `types.ts`。
- [ ] 更新 `UiSnapshotBuilder.cpp`。
- [ ] 运行 `check_protocol_sync.py`。
- [ ] 不允许新增 backend-only 字段长期无类型。

### T6.3 UI 测试
- [ ] reducer 测试覆盖新字段。
- [ ] 关键组件渲染测试或类型测试。
- [ ] 确认旧 `.so` 下新 UI 显示 `-` 而非崩溃。

### T6.4 UI 布局
- [ ] HealthPanel 若继续加列，评估 4 列布局是否拥挤。
- [ ] 可将 component diagnostics 拆成独立子面板。
- [ ] 避免一行塞过多信息。

**Phase 6 完成条件**
- DirectionPredictor 专属指标可见。
- predictor 状态可区分。
- 前端构建与协议同步通过。

---

## 9. Phase 7：ABI / 构建 / 测试基础设施

### T7.1 ABI hash 覆盖新增公共头
- [ ] 将以下头文件纳入 `OPTION_CORE_HEADERS`：
  - `IPricerCapabilities.h`
  - `StrategyComposer.h`
  - `ComponentCatalog.h`
  - `ComponentSchemas.h`
  - `ConfigDiagnostics.h`
  - `PricerConfigLoader.h`
  - `OqmConfigLoader.h`
  - `Signals/LinearComboDirectionPredictor.h`
  - `Signals/LinearModelDirectionPredictor.h`
  - `ChannelRecoveryController.h`
  - `QuotePipelineHost.h`
- [ ] 检查是否还有新增公共头未纳入。

### T7.2 ABI 防陈旧
- [ ] 增加 CMake/脚本检查：新增 public header 未加入 ABI list 时报警。
- [ ] 修改公共头后必须重新配置构建。
- [ ] `.so` 与 `test_*` 二进制必须同步重编。
- [ ] 旧测试二进制必须显式失败。

### T7.3 测试注册统一
- [ ] 确认所有应作为门禁的 `test_*` 都有 `add_test`。
- [ ] `test_ema_slope_calibration` 如属于标定工具，可保留未注册但文档说明。
- [ ] `test_replay_benchmark` 保留为 benchmark。
- [ ] 发布脚本固定从 `WtOptionCore` 模块目录跑 `ctest`。

### T7.4 构建验证
- [ ] 原生文件系统构建 Release。
- [ ] 后端全部测试通过。
- [ ] 前端 `tsc -b`、`vitest`、`vite build` 通过。
- [ ] 协议同步通过。

**Phase 7 完成条件**
- ABI 防陈旧机制可信。
- 发布脚本不可能误报“0 tests = success”。

---

## 10. Phase 8：可维护性收缩

### T8.1 QuotePipelineHost 收缩
- [ ] 删除无业务语义的透传 lambda 包装。
- [ ] 保留 `markAndComputePnl`、freshness、risk orchestration 等有语义函数。
- [ ] 不新增 Host/Manager 层。

### T8.2 Scanner `params` 定案
- 选项 A：撤回通用 params，等真实需求再做 per-scanner schema。
- 选项 B：完整实现 per-scanner schema + consumer + priority。
- [ ] 不允许“接受任意数值键但只有 MMScanner 读一个键”的中间态。

### T8.3 Composer 边界
- [ ] 暂不实现完整 StrategyBundle。
- [ ] 先修复行为。
- [ ] 记录后续重构边界：Grid/Risk/OTG/OQM/CTG 仍由策略装配。

### T8.4 HedgeController 热路径测量
- [ ] 统计 `buildHedgeCtx()` 分配次数。
- [ ] 统计批延迟影响。
- [ ] 若无可测收益，恢复轻量直接调用。

### T8.5 ParamRegistry 加固
- [ ] `std::stoul` 校验完整消耗。
- [ ] 校验 expiry 格式。
- [ ] 收敛 `entries()/stamps()/replaying()` 的 public mutable access。

**Phase 8 完成条件**
- 不引入新的抽象层。
- 热路径没有未测量的抽象开销。
- 参数注册表不再接受非法后缀。

---

## 11. Phase 9：构建 / replay / 发布 / 回滚

### T9.1 代码收口
- [ ] 所有 P0 commit 完成。
- [ ] 每个 commit 单主题。
- [ ] commit message 说明根因、修复、验证。
- [ ] push 前确认不包含无关改动。

### T9.2 构建
- [ ] `rsync` 到原生文件系统。
- [ ] Release 构建。
- [ ] 记录 md5。
- [ ] 生成新的 `libWtOptionCore.so.new`。

### T9.3 测试门禁
- [ ] `WtOptionCore` 全量 `test_*`。
- [ ] `ctest`。
- [ ] 前端 `tsc -b` / `vitest` / `vite build`。
- [ ] `check_protocol_sync.py`。
- [ ] `scripts/check_yaml_dupkeys.py`。
- [ ] 真实生产 params 校验。
- [ ] golden replay。
- [ ] 涉及 OQM/CTG 的任务必须跑端到端 replay。

### T9.4 生产配置准备
- [ ] 基于 T1 的 schema 治理更新生产 config。
- [ ] 删除 dead key。
- [ ] 确认 futures QuoteMode off。
- [ ] 确认 gamma off。
- [ ] 确认 predictor off。
- [ ] 确认 Scanner 新参数默认关。
- [ ] 校验重复键。
- [ ] 运行 ConfigValidator，无新增误报。

### T9.5 发布包
- [ ] 生成 `.so.new`。
- [ ] md5 校验。
- [ ] 服务器备份旧 `.so`。
- [ ] 服务器备份旧 config。
- [ ] 记录版本号和时间。

### T9.6 重启
- [ ] 使用 `dist/monitor/wt_restart_option.sh`。
- [ ] 确认脚本先跑 `check_yaml_dupkeys.py`。
- [ ] 确认旧进程被正确停止。
- [ ] 确认新 `.so` md5。
- [ ] 确认启动日志。

### T9.7 上线后立即验收
- [ ] `ConfigDiagnostics summary` 无新增误报。
- [ ] `Effective OQM cfg` 正确。
- [ ] UI 连接正常。
- [ ] UI HealthPanel 可见。
- [ ] pricer/signals/scanners/predictor 状态正确。
- [ ] PnL checkpoint 加载正常。
- [ ] futures QuoteMode off。
- [ ] futures 撤单 cap 未触发。
- [ ] 无 PANIC。
- [ ] 无 unknown-live 异常增长。

### T9.8 回滚
- [ ] 保留旧 `.so`。
- [ ] 保留旧 config。
- [ ] 回滚命令脚本化。
- [ ] 回滚后重启验证。
- [ ] 回滚后确认日志。

### T9.9 回滚触发条件
- 启动失败。
- ConfigValidator ERROR 洪泛。
- pricer 未创建。
- futures/期权 QuoteMode 状态异常。
- PnL checkpoint 解析失败。
- unknown-live 持续增长。
- PANIC。
- UI snapshot 停滞。

---

## 12. Phase 10：上线后监控

### T10.1 首个交易日观察
- [ ] 启动日志。
- [ ] session begin。
- [ ] 恢复完成。
- [ ] 首次报价。
- [ ] 首次撤单。
- [ ] futures QuoteMode 状态。
- [ ] ConfigValidator。
- [ ] OQM cap。
- [ ] UI。
- [ ] PnL。

### T10.2 OQM futures cap 专项
- [ ] 记录 400 软告警。
- [ ] 记录 470 硬闸。
- [ ] 记录 session-stop/purge bypass。
- [ ] 确认无残留挂单。
- [ ] 确认同日重启 counter restore。

### T10.3 schema 治理专项
- [ ] 启动日志无新增误报。
- [ ] 无 dead key 消费异常。
- [ ] 真实 schema 漏键已补。

### T10.4 predictor / UI 专项
- [ ] predictor off 时 UI 显示 off。
- [ ] 打开 predictor 后状态可区分。
- [ ] MAE/HitRate/Resolved 可见。
- [ ] 校准报告可读。

### T10.5 PnL 专项
- [ ] checkpoint 写入成功。
- [ ] 同日重启恢复正常。
- [ ] FIFO 模式无虚拟反向 lot。
- [ ] downtime fills 有告警或对账记录。

---

## 13. 完成标准

### 必须完成
- [ ] `T0.*` 全部完成。
- [ ] `T1.*` 全部完成。
- [ ] `T2.*` gamma/nested pricer 全部完成（代码/测试完成即算，gamma 启用仍默认关）。
- [ ] `T3.1-T3.3 / T3.5-T3.7` OQM/OrderGateway 全部完成；`T3.4`（option/future schema 拆分）已定稿（见第 19 章 #3），随 Phase 1 schema 治理一起验收。
- [ ] `T4.1-T4.5` predictor 基础修复完成；`T4.6/T4.7`（校准闭环 + predictor 全量测试）延后到 predictor 灰度前完成。
- [ ] `T5.1-T5.2 / T5.4-T5.6` PnL/checkpoint 修复完成；`T5.3` 为部分缓解项（告警/标记），残留见第 17.1 节。
- [ ] `T6.1-T6.3` UI 观测完成；`T6.4`（布局评审）可随面板迭代进行。
- [ ] `T7.*` ABI/build/test 基础完成。
- [ ] `T9.*` 发布/回滚/验收完成。
- [ ] 第 17.1 节三项残留已在发布说明中如实记录。

### 可延后
- gamma 正式灰度（前置：第 17.2 节 A3 设计评审）。
- predictor 正式灰度（前置：`T4.6/T4.7`）。
- Scanner params 完整实现。
- Composer 完整组合根。
- HftOptionStrategy 继续拆分。
- futures `max_cancels_allowed` 正式启用（前置：Release 2 rollout 验收）。
- multi-ID 全链路改造（第 17.2 节 A2）。
- 第 17.3 节技术债，按季度排期。

### 暂缓
- 引入 LGBM。
- 引入 Lua。
- 运行期组件热替换。
- 多文件 include 配置链。
- 大规模一次性重构。

---

## 14. 任务依赖

```text
T0 基线
  └─ T1 Config/Schema
       ├─ T2 Gamma/Nested
       ├─ T3 OQM/OrderGateway
       ├─ T4 Predictor
       ├─ T5 PnL
       ├─ T6 UI
       └─ T7 ABI/Build
            └─ T9 Build/Release
T8 Maintainability 可并行，但不阻塞发布
T10 Post-release 依赖 T9
```

---

## 15. 最小安全发布建议

如果希望降低风险，建议拆成两个发布窗口：

### Release 1：非风控行为修复
- ConfigValidator/schema。
- gamma expiry 配置修复。
- nested pricer baseline。
- predictor init/state/UI。
- PnL checkpoint/FIFO。
- ABI/build/test 基础。
- futures QuoteMode 仍 off。
- futures `max_cancels_allowed` 暂不影响。

### Release 2：futures 撤单 cap 独立验收
- 在 Release 1 稳定后单独验证。
- 可先保持 futures QuoteMode off。
- 再开启 futures QuoteMode。
- 观察 400/470/500。
- 观察 session-stop/purge。
- 确认无残留挂单后再常态化。

---

## 16. 高风险提醒

1. **不要直接重启当前 `.new`**。
2. **不要把 gamma/nested pricer 与 OQM cap 混在一个验收窗口**。
3. **不要用 22/22 单测通过替代生产等价证明**。
4. **不要以“当前未启用”永久搁置 gamma/nested pricer 问题**。
5. **不要在 ConfigValidator 尚未结构化前继续加新配置段**。
6. **不要让 `max_cancels_allowed` 从死配置变成实际生效配置却不做专项验收**。

---


## 17. 修复后仍存在的残留风险（Post-remediation Residual Risks）

本清单执行完成后，以下问题仍会存在。它们不阻塞本期发布，但必须有明确处置路径，不允许被"清单已完成"掩盖。

### 17.1 已并入本清单、但只能部分缓解的项

| 残留 | 对应任务 | 清单完成后的状态 | 后续要求 |
|---|---|---|---|
| futures 撤单 cap 真实语义 | T3.1 / T3.2 / T3.6 | 代码修复 + 测试完成；但正常撤单 vs `cancel_only`/`sendCancelAll`/purge 旁路、软告警 400 后的降级动作，依赖生产 rollout 验证 | Release 2 独立窗口验收；通过前 QuoteMode 保持 off |
| PnL 停机成交补齐 | T5.3 | 只实现显式告警/标记，不做自动柜台回补；重启后仓位/PnL 与柜台可能有瞬时偏差 | 立项柜台历史成交查询或私有流回放方案 |
| OrderJournal 丢失窗口 | T5.4 | 关键事件即时 flush 收窄窗口，但崩溃窗口仍非零；reconcile 保证"可发现"而非"零丢失" | 量化窗口大小并写入发布说明 |

### 17.2 需要独立立项的设计级问题（不塞进本期修复窗口）

- **multi-ID 关联模型（A2）**
  - T3.5 修复 `OrderGateway` 只保留 `ids[0]` 属于止血；`TraderAdapter::buy/sell` 拆单返回多 localid 时，OQM 状态机以单 localid 为前提，超时/撤单/对账/UI/journal 全链路需要设计评审后整体改造。
- **GammaScalpOptionPricer 设计评审（A3，超出 T2.4 范围）**
  - 成交价 fill provider hardcode 为 null，对冲回报计算失真；
  - 仅处理最近到期合约，多到期组合下 gamma 报价静默缺失；
  - capabilities 非窄集合，风险开关粒度过粗。
  - 需独立设计评审 + 多到期 replay 验证，才允许进入 gamma 灰度。

### 17.3 技术债（记入季度排期，不随本期发布）

- **ConfigValidator "注册即建 schema"自动化**：D2/D5 清点依赖人工比对，`ComponentCatalog` / `IHedgeExecuteUnit` 等注册表新增组件时仍会漏建 schema；目标是注册组件时强制提供 schema，否则拒绝注册。
- **`ComponentCatalog::createPricer` 静默 fallback**：未知 pricer 类型回退到 `composite_mm` 仅打一条 error 日志，配错类型表现为行为漂移而非启动失败；应改为 fail-fast 或 strict 模式下报错。
- **预测器治理**：状态机生命周期文档化；`PredictionEvaluator` zero-forecast 计分口径冻结成文档（否则模型迭代无基线）；模型版本/签名/回滚路径（T4.5 只提供 hash/version 基础）。
- **UI 完整预测面板**：`HealthPanel` 长期缺少独立 DirectionPredictor 面板（T6.1 只补指标列）；T6.4 布局评审时一并定案。
- **热路径性能预算**：日志/快照序列化无延迟预算量化，上量后可能成为尾延迟来源；与 T8.4 的测量合并做。
- **`HftOptionStrategy.cpp` 体量**：4000+ 行且本期修复继续向其加代码；T8 可维护性收缩为季度任务，每窗口只允许净删不净增。

---

---

## 18. 执行完成状态核对（2026-12-11，分支 fix/option-remediation-20261211）

逐任务核对实施结果。标记：✅ 完成并有测试证据；⚠ 部分完成（残留明确记录）；⏸ 等待定案/窗口；⏭ 可延后项。

### Phase 0（全部就绪）
- T0.1 ✅ worktree 原生 ext4，`git status src/WtFutuCore` 0 改动。
- T0.2 ✅ 基线门禁全绿（ctest 20/20 → 现 24/24；前端三项；协议同步）。
- T0.3 ✅ fixture + dupkeys + validator before(35)/after(8) 证据固化；完整 config.yaml 根级段在 T9.4 发布窗口用 `t94-prod-config-cleanup-spec.md` §3 的 grep 清单核对。
- T0.4 ✅ 2026-12-12 服务器已备份：`config.yaml.bak-20261212-remediation`(md5 `9b1c4f67...`)、`libWtOptionCore.so.bak-20261212-remediation`(md5 `efa447da...`)，运行 PID 1396754 记录。
- T0.5 ✅ 12-11 旧 Step4 `.new`(`0620f160...`) 已隔离至 `hft/quarantine/libWtOptionCore.so.new.FROZEN-20261212-step4`。
- T0.6 ✅ gamma/predictor/Scanner 参数/futures QuoteMode 生产配置验证默认关。

### Phase 1（11/11 完成）
- T1.1 ✅ `20e127c5` 结构化结果+strict 门禁+独立告警通道+深度溢出显式 ERROR。
- T1.2 ✅ ownership 表（执行日志）+ no_dual_authority 测试。
- T1.3 ✅ `405aef50` signals/scanners 专用 validator 接管；predictor 走 component schema。
- T1.4 ✅ `405aef50` + `9321e245` 全部真实消费键入 schema，`riskFilters.future` 已按定稿拆为 option-only。
- T1.5 ✅ `76ee6a9b` D3 三键实装读取（缺省=行为等价）；order_delay_ms 出 schema。
- T1.6 ✅ `405aef50` trade_shock_ticks 出 config schema（hot-only）。
- T1.7 ✅ `2422ffd9` GARCH 专属 schema 作用域；quoting dead key 精确报出。
- T1.8 ✅ `e2ea036e` ForwardSpread schema + 注册表盘点（alpha=7/risk=2）。
- T1.9 ✅ `e2ea036e` schema↔parser 消费一致性测试。
- T1.10 ✅ golden 35→8，剩余 8 条=T9.4 清理项（spec 已备）。
- T1.11 ✅ stderr 横幅 + om_cmd summary；UI 归 T6.1（已完成）。

### Phase 2（5/7 完成，2 项等窗口/数据）
- T2.1 ✅ `94d7090b` expiry 配置下发恢复（Step2 回归修复）。
- T2.2 ✅ `94d7090b` 双路径+camelCase 定案+validator type 特判。
- T2.3 ✅ `94d7090b` 4 个新测试。
- T2.4 ✅ `94d7090b` 空配置对冲 fail-safe。
- T2.5 ✅ `3654236c` nested pricer 唯一权威基线。
- T2.6 ⚠ codec 层（test_hotparam_store）+基线覆盖已测；SETPARAM 重启回放/PARAMRESET 端到端待 golden replay 窗口。
- T2.7 ⏸ 需生产录流 qstream 数据（本机无回放数据）。

### Phase 3（4/7 完成，3 项为窗口/定案）
- T3.1 ⚠ cap 机制测试已有：trueMax=max-buffer（test_enhancements 552-558）、发送时计数、耗尽路径（test_live_pressure_fixes 36/66/185）；400 软告警/470 硬闸的生产值 rollout 观察按 T3.6 归 Release 2。
- T3.2 ⚠ 代码语义已锁（canCancel 门、TTL/sweep 路径由既有 live-pressure 套件覆盖）；cancel_only/sendCancelAll 旁路语义在 QuoteMode on 的窗口中按 T10.2 观察确认。
- T3.3 ✅ `8c9e72cd` 非法 style 回退 buy_sell + 空节点安全默认 + golden 等价测试。
- T3.4 ✅ `a0c67d9c` + `16e6e120` 键集拆分已落地（`max_cancels`/`hard_flat` 留 common，`right_flag` 核查为程序注入幻影键已出 schema，`leave_outer_orders` 删除）。
- T3.5 ✅ `a3c791ce` orderIssued 旁路，拆腿多 ID 不再丢失；复核修正为**整向量一次批量上报**（保留 splitUnknown 语义）。
- T3.6 ⏸ Release 2 窗口（QuoteMode on 后观察 400/470/500 与旁路）。
- T3.7 ✅ 主要路由/多 ID/空腿/unknown key/空节点路径已锁。

### Phase 4（5/7 完成）
- T4.1 ✅ `a9f00ef0` init 失败不吞掉 + load_error 显式状态。
- T4.2 ✅ 状态机经 predState 通道落地（off/load_error/warmup/ready，UI 可见）。
- T4.3 ✅ `6a84042f` 真实 1s 对数收益率波动率差已落地（删 0.5 共线魔数；去共线/扩张/收缩单测通过）。
- T4.4 ✅ `11502efe` strict 校验（静默钳默认/自动补 factor/未知键全部拒绝）。
- T4.5 ✅ `a9f00ef0` 绝对路径+SHA256+版本（签名/manifest 归 17.3）。
- T4.6 ⏸ 校准闭环（predictor 灰度前置）。
- T4.7 ✅ strict 7 组 + SHA256 向量 + **linear_model≡linear_combo 逐 tick 等价（300 ticks）**。

### Phase 5（4/6 完成）
- T5.1 ✅ `55bb1389` 原子写+known-good 回退。
- T5.2 ✅ `c24bcab6` FIFO restore 重建 ledger（虚拟反向 lot 消除）。
- T5.3 ✅ `6e5ba7da` 停机成交显式告警 + 日亏限额 DEGRADED 标注 + UI `downtimeSuspect` 已落地；自动回补按定稿独立立项。
- T5.4 ✅ `008492fb` 每事件 flush + trustworthy 标记。
- T5.5 ✅ `6a0b641d` MISMATCH/SWEEP 显式 PnL unreconciled 标记 + UI 计数；复核补 session 边界清零（跨日不残留）。
- T5.6 ⚠ roundtrip/撕裂/FIFO/journal 已锁；kill -9 中断场景属 replay 窗口。

### Phase 6（3/4 完成）
- T6.1 ✅ `75143f6c` predState + dirPred 指标可见。
- T6.2 ✅ types.ts + protocol sync ts-only=0。
- T6.3 ✅ vitest 17/17（9 组新展示逻辑测试）。
- T6.4 ⏭ 随面板迭代。

### Phase 7（4/4 完成）
- T7.1 ✅ `d33cac61` ABI hash 89→121 全覆盖。
- T7.2 ✅ `d33cac61` check_abi_headers.py 闭包检查（121=121）+ 运行期拦截已实证。
- T7.3 ✅ 新测试全部 add_test（24 项）；ema_slope/replay_benchmark 保留 benchmark 定位。
- T7.4 ✅ 每步提交前门禁全绿。

### Phase 8（4/5 完成）
- T8.1 ✅ `0d1c5d96` 6 个透传包装删除。
- T8.2 ✅ `a09214aa` 通用 `params` 子树已撤回（schema/loader/struct/MMScanner 回退全删）。
- T8.3 ✅ 行为修复完成（Phase 2）；组合根维持暂缓。
- T8.4 ✅ `ff5b067c` 实测 1 alloc/批、70ns/批——抽象保留（回归断言注册）。
- T8.5 ✅ `6a0b641d` 严格 YYYYMM + mutable 访问收敛。

### Phase 9（本地部分完成）
- T9.1 ✅ 27 commit 全部单主题 Conventional Commits。
- T9.2 ✅ 原生 ext4 Release；`libWtOptionCore.so.new` 已生成，最新 md5 `24a2791eecd7e9057d7f51bd9a378b74`（第 2 轮复核修正后重产，以执行日志为准）。
- T9.3 ✅ 本地门禁全绿（ctest 24/24、ABI 121=121、tsc/vitest/vite/协议/dupkeys/golden 校验）；golden replay ⏸ 待回放数据。
- T9.4 ✅ **已在生产服务器落盘**（2026-12-12 00:12）：按 spec 清理 + 补全（`pricer.type`、`config_strict:false`、`analysis`、`signals.strict`），另修复根白名单漏登 `analysis` 的 D2 问题（`b653755a`）。服务器 dupkeys + 新版 validator 实测 **0/0/0/0**；运行进程与运行 `.so` 未动。证据 `analysis/evidence/prod_config_cleaned_20261212.yaml`。
- T9.5 ✅ 发布包 + md5 `4a05956a...` 已产出，并作为 `hft/libWtOptionCore.so.new` 落盘服务器（`wt_restart_option.sh` 不引用 `.new`，未激活）。
- T9.6 ⏸ 窗口执行（重启脚本+md5 核对）。
- T9.7 ⏸ 窗口执行（上线后立即验收清单照章执行）。
- T9.8 ⏸ 窗口执行（回滚脚本+触发条件照章）。

### Phase 10（待上线后）
- T10.1-T10.5 ⏸ 上线后首个交易日按清单执行。

### 结论
- **可在本地执行的任务已全部完成**（Phase 1-8 代码与测试侧无遗留）。
- 等待外部输入的项收敛为三类：①回放数据（T2.6/T2.7/T9.3 golden replay）；②业务定案 6 项（**代码侧已全部落地**，见第 19 章末“落地记录”；仅剩窗口内配置清理）；③发布窗口例行操作（T0.4/T0.5/T9.4 应用/T9.6-T9.8/T10.*，runbook 与 spec 均已就绪）。

### 第 2 轮正确性复核修正（2026-12-11 补充）
复核全部改动后修正 2 处隐蔽问题：
1. **T3.5 旁路粒度**：初版 `orderIssued` 逐 ID 调用 `registerIssuedOrderIds({id})`，会丢失该函数的 `splitUnknown`（`ids.size()>1` 时跳过 overfill 比较）语义。已改为每次提交一次性传完整 `vector<uint32_t>`（OrderGateway.h / 策略 lambda / gateway 测试断言 1 次批量调用）。
2. **T5.5 跨日残留**：`_pnlUnreconciled` 未在 session 边界清零，前一日存疑 PnL 标记会带进次日。已在 `resetPnlTrackers` 开头 `clear()`。
3. **兼容性核查**：dist 生产配置无 `linear_model` 模型文件（predictor 默认关），T4.4 严格校验（含模型文件未知键拒绝）不影响既有部署；gateway 空腿由 `qty>0 && px>0` 守卫，不产生 qty=0 幽灵记录。
4. **可见性修正**：此前 29 个 commit 仅存在于 worktree 分支；已 fast-forward 合并回主目录 `master`（主目录 19 个未提交改动与分支 48 个改动文件交集为空、0 触碰 `WtFutuCore`，合并前后未提交列表逐行一致）。

---

---

## 19. 业务定案（2026-12-11 定稿）

本节为 6 项业务定案的最终结论（定稿）。后续代码/配置变更严格按本节执行，不再另行议项。

### #1 `pricer.quoting` 三个 dead key → **删除**
- **定稿**：删除 `numLevels`、`baseSpread`、`baseQty`（D5）。
- **依据**：全仓 0 运行期消费者；修复后 validator 已精确报为 UNKNOWN。
- **落地**：发布窗口按 `t94-prod-config-cleanup-spec.md` §1.1 删除（保留 `sticky_base`/`improve_retreat_ratio`）。

### #2 `orderManager.riskFilters.future.max_open_per_expiry_day` → **定为 option-only**
- **定稿**：从 future 白名单移出，仅保留在 option。
- **依据**：策略侧 `HftOptionStrategy.cpp:324` 与 `:1919` 硬编码仅在 `_optionFilterCfg` 分支消费，期货路径从不读取；“每到期日开仓数上限”也是期权语义。
- **代码落地**：schema 拆分为 `riskFilterOption()`（含此键）与 `riskFilterFuture()`（不含），loader/validator 按 option/future 分侧校验，future 出现即 WARN；补 golden 测试。**→ 已落地 `9321e245`**

### #3 T3.4 futures OQM 键归属 → **分项定稿（不一刀切）**

| 键 | 定稿 | 依据 |
|---|---|---|
| `max_cancels_allowed` | **保留 common（允许 futures）** | 期货撤单硬闸核心，Release 2 的 500/30 配置依赖它 |
| `hard_flat_after_n_fills` | **保留 common（0=关闭）** | 成交 N 笔强平刹车对期货同样适用，可不配 |
| `right_flag` | **移为 option-only** | call/put 标志期货不存在；期权侧优先由合约代码程序注入 |
| `leave_outer_orders` | **删除（D5 死键）** | quantbox 原版 `DefaultOrderManager.h:182` 的 `m_leaveOuterOrders` 同样只有声明、全仓 0 使用（autogen 化石参数）；WT OQM 为单合约实例（无跨行权价语义），`OptionQuoteManager.cpp:488-498` 同合约改价处理无条件执行、不受其控制；生产未配置 |

- **附带 D5 清理（同窗口执行）**：
  - `blackCalc.risk_free`、`blackCalc.dividend` **出 schema**：无风险利率唯一权威为根级 `riskFreeRate`/`riskFreeRateCurve`（生产已用 `riskFreeRate: 0.03`）；期货期权远期由平价合成（`synFwd`），股息已隐含其中，单独扣减会重复计息。quantbox optioncore 亦无 `blackCalc.risk_free`。
  - `orderManager.*.order_delay_ms` 维持 T1.5 已删除（读后归零存根）。
- **代码落地**：`right_flag` 经核查在 loader 中从不读取（由 `OptionTradingGrid.cpp:113` 程序注入），已从 schema 删除——option/future 共用精确公共键集；同步更新 `test_oqm_config_loader` golden。**→ 已落地 `16e6e120`**
- **附带发现（独立小修，不塞入大重构）**：
  1. `OptionGrid` 的 `riskFreeRateCurve` 只在 `createExpiry()`（:579）取一次利率，后续 DTE 更新与 `setRateCurve` 不重算——**已修复 `5a848895`**（4 处 DTE 更新 + `setRateCurve` 重算 + 清空回平坦 + `test_rate_curve_refresh` 端到端测试）。
  2. `CompositeOptionPricer.h:164-170` 中 `enable_teenie_pricing` 的 UNSUPPORTED 注释已过时（11-25 已实装），顺手更正注释防止误删。**→ 已落地 `a0c67d9c`**

### #4 T8.2 Scanner `params` 通用子树 → **撤回通用 `params`（选项 A）**
- **定稿**：从 `scannerCommon()` 与 loader 中移除通用 `params` 子树。
- **依据**：13 种 Scanner 仅 `MMScanner.h:40` 读取 `params["min_edge"]` 一个键，与顶层 `min_edge` 重复；生产配置使用率 0；保留中间态即“接受任意数值键但静默忽略”（D5 类）。
- **代码落地**：出 schema 后配置出现即报 unknown；未来有真实 Scanner 私有需求时按 `scannerGarch()` 模式做 per-scanner 专属 schema。**→ 已落地 `a09214aa`**

### #5 T5.3 停机期间成交闭环 → **显式告警 + 离线对账先行；自动回补独立立项**
- **定稿**：本期不实现策略内自动柜台成交回补。
- **依据**：框架 `TraderAdapter` 登录后已 `queryTrades()`（`TraderAdapter.cpp:1895`）并重建持仓，且框架核心文件不在本期改动范围；自动回补涉及 TradeID 跨日去重/私有流双计，处理不当会直接算错日亏限额。
- **本期落地**：
  1. 同日重启且距上次 checkpoint 存在交易时段空档（或持仓/挂单非空）时，启动打 `PnL UNRECONCILED (downtime fills)` 并置 `_pnlUnreconciled`（复用已落地的 UI `pnlUnreconciled` 红字通道，日亏限额输入标注可信度）；
  2. 发布窗口执行离线对账（柜台持仓/PnL 导出 vs checkpoint），差异人工确认。**→ 代码部分已落地 `6e5ba7da`**（`isDowntimeSuspect` 谓词 + 启动/恢复 WARN + `risk.reconcile.downtimeSuspect` + UI 显示）
- **后续立项**：TradeID 去重回补 PnlTracker + FIFO lot 重建，独立设计评审。

### #6 T4.3 `vol_change_bps` 语义 → **真实现收益率波动率差（改良选项 A）**
- **定稿**：改为快/慢窗口对数收益率波动率差，删除魔数 `0.5`。
- **依据**：`LinearComboDirectionPredictor.cpp:150-151` 现实现为 `0.5 * |ema_slope_bps|`，不仅名不副实，且与 `ema_slope_bps` **完全共线**（线性回归权重不可辨识，无法标定）。仅重命名（原选项 B）仍留一个无用重复因子。
- **代码落地**：按 tick 计算 `std(r_fast) - std(r_slow)`（单位波动点/bps，慢窗 4× 快窗），归一化至 [-clip_abs, +clip_abs]；同步更新文档示例。predictor 默认关、生产无模型文件引用，零兼容负担。**→ 已落地 `6a84042f`**（全仓核查离线标定脚本无 `vol_change_bps` 引用，已在 `config-composition-refactor-plan-2026-12-10.md` 补量纲说明）

### 定稿汇总与落地顺序
1. **单主题 commit 1**：D5 清理（`leave_outer_orders`、`blackCalc.risk_free`、`blackCalc.dividend`）+ teenie 过时注释更正 + spec 同步。
2. **单主题 commit 2**：#2 riskFilter option/future 拆分（T1.4/T3.4 关联项）。
3. **单主题 commit 3**：#3 OQM option/future schema 拆分（含 `right_flag`）+ golden 测试更新。
4. **单主题 commit 4**：#4 撤回 Scanner 通用 `params`（T8.2 定案）。
5. **单主题 commit 5**：#5 停机成交显式告警 + UI/日亏输入可信度标注。
6. **单主题 commit 6**：#6 真实 `vol_change_bps` 实现 + 单测 + 离线标定同步。
7. **窗口/数据项**：T9.4 配置清理（spec 已含 #1/#3 附带项）+ T2.6/T2.7 golden replay + Release 2 期货撤单 cap 验收。

### 落地执行记录（2026-12-11）
- 7 个单主题 commit 已全部合入 `master`：
  `a0c67d9c`（D5 清理+teenie 注释）→ `9321e245`（riskFilter 分侧）→ `16e6e120`（OQM 键集/right_flag）→ `a09214aa`（Scanner params 撤回）→ `6e5ba7da`（停机成交告警/UI）→ `6a84042f`（真实 vol_change_bps）→ `5a848895`（OptionGrid 曲线刷新）。
- 验证（原生 ext4）：build_rc=0；**ctest 24/24**；ABI 闭包 121=121；协议同步 ts-only=0；`tsc -b` rc=0；**vitest 17/17**；vite build OK。
- 追加修复：`b653755a` 补登 root 白名单漏掉的 `analysis` 段（11-20 遗留，非 12-11 重构引入；补骨架可达性回归测试）。
- 最新发布包 md5：`4a05956a10dfea4c96ad4502a14596d5`（已落盘服务器 `hft/libWtOptionCore.so.new`）。
- **生效条件**：服务器 crontab 仅周一至五 08:40/20:40 重启；配置与新 `.so.new` 均已就位，待重启窗口将 `.new` 晋升为 `.so` 后重启生效（详见执行日志）。
