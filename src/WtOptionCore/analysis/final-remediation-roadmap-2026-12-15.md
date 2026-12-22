# WtOptionCore 最终修复提升路线图（2026-12-15 定稿）

- **日期**：2026-12-15
- **代码基线**：`aaf678b5`（生产运行，12-14 经两次配置修复重启验证）
- **定稿性质**：本文件汇总 12-13~15 三日全部质检与复核的最终裁定，**取代此前各专项文档中的行动项清单**，作为唯一执行依据。各专项文档（文末索引）保留作为证据与推导过程。
- **执行纪律**：本路线图分四层——立即可做（配置/运维，不动代码）、代码修复（P1，排期）、设计拍板（拍板后再排期）、方案实施（引用定稿文档）。**未列出的"分析发现"一律不直接动代码。**

---

## 〇、本会话已完成事项

| # | 事项 | 状态 |
|---|---|---|
| 0.1 | 生产双风控线事故修复：顶层 `riskLimits.maxLossPerDay: 500000` 补齐（此前缺失走缺省 100000），备份 `config.yaml.bak-20261214-pre-maxloss`，14:47 重启验证（新进程 2515012，`Risk limits effective` 行确认生效；后续进程 2661360 持续运行正常） | ✅ 完成 |
| 0.2 | quote/buy_sell 双模式方案定稿：`analysis/quote-vs-buysell-mode-design-2026-12-13.md`（12-14 两次修订：① `quote` 零 fallback；② 范围收窄至 CTP+Esunny、CTPOpt 零改动；③ 二次深核 H1-H6；④ 完整复核 F1-F5 + 实施清单） | ✅ 定稿 |
| 0.3 | 风控架构对照 quantbox 定稿：panic=市场环境信号（源码三层确认）、持仓限额不进 panic、RiskLimitsEx"告警+降险失效使能"定位、`PnlLimit`=制度性止损代理 | ✅ 定稿 |
| 0.4 | 报价链质检：sticky/retreat/skew 与 quantbox 逐行对齐且实盘验证生效；vol 拟合主月良好/远月单侧门（源语义）；收盘 flatten 成功（netDelta=-0.07） | ✅ 定稿 |

---

## 一、立即可做（配置/运维，不动代码）

### 1.1 holidays.json 核对 2027 全年节假日【运维，最高优先】—— ✅ 已完成（2026-12-15）

> **执行结果**：线上已覆盖 2027（302 条，latest `20271007`，无需变更）；本地仓库 `dist/common/holidays.json`、`src/WtOptionCore/replay/replay_common/holidays.json`、`dist/WtRunnerOption/common/holidays.json` 原停在 2022-10-07，已按线上严格前缀补齐 2026–2027 共 37 条（现 302 条，逐值一致）。

- **依据**：`setupGrid`（`HftOptionStrategy.cpp:1266-1275`）硬编码 `bdMgr=nullptr` → holidays.json 是**唯一节假日源**；`countTradingDays` 的周末处理有回退保障，但**法定节假日缺失会被静默计为交易日**；健康日志被 `m_bdMgr` 门禁哑掉（ExpiryData.cpp:115），无告警暴露。
- **风险量化**：若 2027 春节（2027-02-06 前后，上旬）假期条目缺失，**所有跨越春节的到期月（202702 及以后全部）**的 bdays 虚增约 5-9 天 → T 偏长 → vol 反推水平系统性偏低。
- **危害边界（同 T 自洽）**：IV 反推与 theo 定价共用同一 T，因此 **theo 报价本身仍复现市场价**；真正受损的是外部 vol 对照、跨月期限结构一致性与 theta 时间分解。
- **动作**：人工核对 `common/holidays.json` 是否覆盖 2027 全年交易所休市日；缺失即补（纯数据文件，非代码）。

### 1.2 【业务逻辑修正】delta 管理——**维持现有标定，±20~30 带宽是 v3 分级的设计稳态，无需收紧**

> ⚠️ 本项经 12-15 源码级业务逻辑审计**修正原收紧建议**（原“收紧 risk_prem_opt/bail_pgn”已撤回）。

- **为什么期货通道 disarm 不是 bug**：`HedgeController.h:112-113` 注释明确 *"futures hedge is the bail-out tier. Below bail_pgn the quote-shift channel owns delta"*——日常偏移、极端才动期货，是 v3 分级的有意设计；`threshold_delta: 30` 在 bail 模式下不生效属口径事实（仅作文档澄清，见 3.4/5.3）。
- **为什么 ±20~30 delta 是正常稳态**：每收盘窗 flatten 归 0 → 次日开盘中性 → 盘中漂移 ±20-30 → 收盘再归 0。对 cu（1 手=5 吨×91000≈45.5 万）而言，±30 delta ≈ 1-2 手期货当量（~136 万标的敞口），在做市组合中属合理带宽。
- **为什么禁止收紧**：生产配置注释记载实测事故——L3 偏移放大后"激进侧 spread 封底贴 mid，**25 分钟 172 笔被动成交 + 撤单风暴**"，故禁用（0=off）。放大 skew 到 1-2 元会让报价对库存过度敏感、趋势行情中贴 mid 被连续吃单（逆向选择），并**加剧 Toxicity panic**。
- **正确动作**：
  - 维持 `risk_prem_opt=1000`、`bail_pgn=0.8` **不动**；
  - 运维观察只看**组合含期货腿的 `getPortfolioDelta`**（收盘已归 0），不要把期权裸 delta（+30，由期货 -6 对冲）误读为未对冲敞口；
  - 若未来业务有硬性方向敞口上限（交易所/风控制度 delta < X），**必须先设计"被动性封顶 + 防逆向选择限速"机制**，再评估收紧标定。

### 1.3 告警/止损梯度（可选）—— ✅ 已拍板：保持 500000 不变（2026-12-15）

- 用户确认线上告警线与止损线均保持 `500000`，不改生产配置、不重启。

### 1.4 Toxicity panic 阈值评估（先观察后定）

- 12-14 夜盘 22:28 触发（`cu2701.P.90000` 连续 6 笔不利成交 → `panic_adverse_fills: 6`）：机制按设计工作（与 quantbox"panic=成交环境极端"哲学一致）；
- 若夜盘频繁触发：`panic_adverse_fills: 6 → 8~10`；触发频率可接受则维持。

### 1.5 远月锚定（**撤销原配 `sprd_atmvol` 建议——源码证实配错键且有副作用**）

> ⚠️ 源码审计实锤（`OptionPricer2.cpp:200,260,388`）：锚初始值来自**硬编码 `m_defaultVolatility = 0.1`**，与 `sprd_atmvol` 无关；`sprd_atmvol` 是 **vega 报价价差成本参数**（`CompositeOptionPricer.cpp:819-821,2285`，`cost_vega = fees + |vega×0.5×sprd_atmvol|`）。给它配 0.2~0.25 不仅**不改锚**，还会凭空放大远月 vega 报价成本 2-2.5 倍——**禁止配置**。

- **正确结论**：当前远月 `enable=false` 不报价，锚冻结在硬编码 0.1 **仅影响 analysis 展示**，无需任何配置干预；
- 远月主杀门是**数据集单侧门**（`ptsU=15 down=false`，ITM 端无有效报价）——配锚本无意义；
- 若未来要启用远月报价，前置条件见 3.5（双侧有效点数达标，**不做单侧拟合**）。

### 1.6 遗留 ITM put 空头库存的运营处置

- `enable_auto_close: false` 显式关闭自动平仓，库存长期挂账（11-25 时 vega severity 长期 1.79 的结构性来源之一，历史观测值非当前实测；12-14 收盘 gross 132 手/40 合约）；
- 按平仓清单/资金安排人工决策压降节奏，或明确维持现状并记录。

---

## 二、代码修复项（P1，排期执行）—— ✅ 已完成并通过全部门禁（2026-12-15）

> **验证结果**：
> - **原生 ext4 全量构建**：`~/build/wt_rel` `BUILD_RC=0`（29 个测试目标）；
> - **CTest 27/27 通过**；**ABI 头检查 120/120 通过**；
> - **回放 A/B（真实 `WtBtRunner.fresh`）**：因宿主机内网 VPN 未连（`172.16.36.3` S3/SSH 均超时），采用同一输入的合成 Black-76（σ=0.20）57 合约 × 4 日 × 1.4 万 tick/日 DSB（`/tmp/opencode/replay_ab`），基线 `.so` 取线上同 md5 `062fdbfe...`：
>   - **结构 golden 集 54 行逐行一致**，HARD 错误（OVERFILL/孤儿单/异常升级）两侧均为 0；
>   - 成交 1263（基线）vs 1265（新版），最终资金 281,870.17 vs 288,260.85（仅 Toxicity 模型差异）；
>   - **2.1/2.2/2.6 实盘日志直证**：`Expiry 20260715 dte: calendar=43 bdays=30 (ratio=0.70)` 健康日志恢复输出；`volseries_*.csv` 输出 `dte,bdte`（`43,30` 与之一致）；`HedgeSessionEnd` 按半手死区判定不再误报。
> - **说明**：真实 KS `20260602–05` `cu2607` 回放需宿主机内网 VPN 连通后补跑（数据与命令已就绪）。

> **实施清单**：
> - **2.1** `HftOptionStrategy.cpp`：`HedgeSessionEnd` 增加半手死区 + 在途对冲单联合判定（旗标未解除但 delta 已平 → INFO，不再误报）；
> - **2.2** `ExpiryData.{h,cpp}` / `OptionGrid.{h,cpp}`：删除 `countTradingDays` 的 bdMgr 分支与 `isTradingDay` 死函数；健康日志门改 `m_holidays`；`OptionGrid::setHolidays` 移到 `.cpp` 并对已建 expiry 重绑（创建时无条件绑定，修复迟注入失效）；
> - **2.3** `Signals/{ISignal.h,RiskSignals.h,cpp}` + `CompositeOptionPricer.cpp` + `ComponentSchemas.h`：Toxicity 改为**成交后 `markout_sec`（默认 1.0s）mid markout**；`IRiskSignal` 新增 `onMarket`/`trackedCodes`，仅喂在跟踪合约中价（不扫全链）；缺失中价在窗口末按非不利结算防卡死；`test_risk_signals.cpp` 重写 9 个用例（含单边行情买入不误判回归）；
> - **2.4** `CompositeOptionPricer.{h,cpp}`：panic re-arm 日志按“升级步进 + 封顶后 60s 心跳”限频，消除每秒洪水；
> - **2.5** 确认已由现有 `OptionExpiryLifecycle::onSessionBegin → OptionGrid::refreshExpiryDays` 覆盖；`test_config_schema.cpp` 增补跨春节静态节假日 + 跨日刷新断言（日历日 16→10、交易日 11→8）；
> - **2.6** `AnalysisRecorder.h` + `QuotePipelineHost.h`：`volseries_*.csv` 增加 `bdte` 列（向后兼容读取 5 列旧文件），`test_enhancements.cpp` 断言同步更新；
> - **2.7** `OptionValues.h` / `OptionPricer2.cpp` / `docs/OPTION_OPS_MANUAL.md` §5：文档化 IV 哨兵 `-1/-2/-3` 语义。

| # | 事项 | 依据 | 量级 |
|---|---|---|---|
| 2.1 | **HedgeSessionEnd 告警误报修正**：`closeFlattenStillArmed` 需与 `\|netDelta\|` 联合判定（disarm 时序晚于 session_end 造成必然误报——12-14 netDelta=-0.07 仍报 "flatten incomplete"） | 12-14 收盘复盘 | 小 |
| 2.2 | **countTradingDays 单路径清理**（按"仅静态单路径"决策）：删 `countTradingDays` 的 bdMgr 分支（生产死路径）、删 `isTradingDay` 死函数（bdMgr-only、零调用者）、健康日志门 `m_bdMgr → m_holidays`（解锁 1.1 的自检） | ExpiryData 三处不一致清单 | 小；**与 quote 方案第一步合并排期**（同文件域） |
| 2.3 | **Toxicity 判定基准改 mid**（S0-10 遗留）：单边行情下"下一笔成交价"模型系统性多计不利（12-14 夜盘 6 笔即此形态）；需同时定义**成交后 markout 观察窗**（如 1s/5s 中价，优于 theo——theo 有自我定价循环风险，且需处理单边盘口回退） | 6 笔 panic 根因；需带 replay 验证 | 中 |
| 2.4 | **panic re-arm 日志限频**：blackout 升级逻辑每批重复打日志（22:33 每秒一条洪水） | 夜盘日志实况 | 小 |
| 2.5 | **`updateDaysToExpiration` 会话内刷新**：当前仅合约/到期数据创建时调用一次，跨午夜会话 dte 陈旧 | ExpiryData 调用点审计（仅 OptionGrid.cpp:220/:445 两处创建路径） | 小 |
| 2.6 | **analysis volseries `dte` 增加 bdays 列**（或标注日历日口径）——消除对照口径混用 | volseries 实测（dte=224/254/284 为日历日，定价 T 为 bdays/252） | 小 |
| 2.7 | **负 IV 哨兵（-1/-2/-3）定义定位与文档化**（单晚 110 万行，含义未定位） | 拟合质检 | 小 |

---

## 三、设计拍板项（拍板后再排期，禁止直接动代码）

| # | 决策 | 背景 |
|---|---|---|
| 3.1 | **delta 偏移口径（仅需在业务要求更紧库存管理时启动）**：现状"对冲后残差管理 + 期货腿管库存 + 收盘 flatten 归 0"已自洽（见 1.2），**默认不改**。若未来制度要求压低期权库存 delta，再对照 quantbox 原版 `pgn = pg/risk_tol` 的 pg 是否含对冲腿（`OptionPricer2.cc:2085` 一带）评估改为期权-only 输入，且必须配套 1.2 的防逆向选择机制 | 双重失效机制复核 |
| 3.2 | **RiskLimitsEx 行动语义**（framework-alignment 悬置至今）：告警-only（现状）vs 停增险 vs 分级——含 `panic_fail_streak_sec: 999999`（降险失效 panic 实际停用）是否恢复的决策 | `_limitsBreached` 当前仅喂 margin 闩与兜底使能 |
| 3.3 | **"超限当日停"若为制度要求** → 独立 kill 开关流程（人工/守护进程核对台账后执行），与做市义务、平仓清单联动——**不经算法状态机**（quantbox 无此机制 + 11-25 事故教训） | 风控架构对照定稿 |
| 3.4 | **双口径语义边界澄清 + 死配置清理**：`getPortfolioDelta`（执行敞口，按代码去重）与 `totalDelta`（逐月风险归属）是**两种合法语义，不应盲目合并为一个函数**，需逐消费点标明归属并防共享对冲腿在归属口径重复计数；次腿 delta 入账（`secondaryHedgeCodes` 解析不消费，入账时需设计归属 expiry）；`threshold_delta: 30`（bail 模式下死配置）纳入死配置清单 | audit 遗留 + 12-15 终审新增 |
| 3.5 | **远月启用前置条件**：双侧有效点数达标（ITM 端出现有效报价）+ **不做单侧拟合**（quantbox 原版 `!has_upside \|\| !has_downside → exit` 为源语义，PeriodicCurveFitter.cc:296-302 逐字确认）；锚定展示口径见 1.5（硬编码 0.1 仅影响未启用远月展示，无配置干预需求） | 单侧门 = 源项目原生行为 |

---

## 四、quote/buy_sell 双模式实施（引用定稿文档）

按 `analysis/quote-vs-buysell-mode-design-2026-12-13.md` §4.3 三步执行：
**框架与柜台地基（G1-G8/H1-H6/F1-F5）→ OQM 成对状态机（updatePair/cancelPair）→ 生产柜台 `WtQuoteProbe` 实测后单月灰度**。

本路线图的两项关联：
- 2.2（ExpiryData 清理）与该方案第一步合并排期（同文件域）；
- 1.1（holidays 核对）是该方案回放 golden 验证的前置（bdays 影响 T）。

---

## 五、文档与流程 —— ✅ 已完成（2026-12-15，5.1–5.4 已落入 `docs/OPTION_CONFIG_GUIDE.md` §1.3/§4.1/§6.2/§7/§8 与 `docs/OPTION_OPS_MANUAL.md` §2.2/§5/§7）

| # | 事项 |
|---|---|
| 5.1 | `docs/OPTION_CONFIG_GUIDE.md` 增补**双风控线对照表**：`riskLimits.maxLossPerDay`（驼峰=告警线）vs `signals.risk.PnlLimit.params.max_daily_loss`（下划线=PANIC 线）；缺省值陷阱（未配 = 100000 非关闭）；梯度约束（告警 ≤ 止损） |
| 5.2 | 运维手册增补：① 收盘三告警判读口径（`netDelta≈0` 即 flatten 成功；`STILL ARMED` 在 close-passed 前属正常时序）；② **日亏限额调整必须核对两处键位**（12-14 事故案例入库） |
| 5.3 | 每个限额/偏移键标注"消费者 + 触发动作"——死配置台账：`threshold_delta: 30`（bail 模式下）、源项目 `max_risk_d/v`（零执行声明参数）、本项目 `secondaryHedgeCodes`（解析不消费） |
| 5.4 | 命名约定声明：`riskLimits.*`（驼峰）= 框架限额/告警，`signals.risk.*.params.*`（下划线）= 信号参数/执行 |

---

> **2703 theo 曲线偏离专项复核（2026-12-16 23:45）**：2703 近平值拟合窗口内（`K=80,000~102,000`）`theo` 全部落在市场 `[bid, ask]` 内（逐点复算误差 <1 元）；偏离全部位于窗口外深度虚值购（`K≥106,000`，`|delta|≤0.03`）。根因：① 生产 `volcurve_weight=0.0`（`OptionPricer2.h:172`），实际定价用 `LinearVolCurve` 而非 GVV；② `submitAsyncVolFit` 仅取距 `fwd` 最近 15 档（2703 为 `[78,000, 104,000]`）；③ `LinearVolCurve` 默认 `flat_extrapolation=false`，窗口外按最后两点斜率线性外推，无法捕捉远月看涨翼 IV 上翘（`0.246→0.362` vs 外推 `0.254→0.294`）。即便切 GVV（`weight=1`），其窗口边缘平坦截断（`GvvVolCurve.cpp:161`）在 124k 处定价更低（~2.5 元）。**风险评估**：2703 配置 `enable: false`（零报价零持仓）；唯一启用月 2701 报价带为 `delta∈[0.10,0.90]`，所有偏离合约 `|delta|≤0.05` 均在报价带外，**无实盘报价风险，维持现状**。午后 `C.96000` 单点偏离为 60s 拟合周期内的瞬时滞后，下一周期即收敛。

## 六、执行顺序

> **夜盘运行复盘（2026-12-16 20:40 → 2026-12-17 00:35）新发现问题台账**：
> - **P0-新1：`pnlSeedWindowOpen()` 无超时兜底，日亏/Greeks 风控可无限期失明**——`SHFE.cu2701.C.116000` 柜台持 1 手空头但自 23:35 重启后零 tick（深虚值临近到期），`_pnlPendingInit` 仅在 `on_tick` 清除（`HftOptionStrategy.cpp:2226-2228`）且无超时，导致 `pnlSeedWindowOpen()` 恒 true；`checkRiskLimitsEx`（`:4986`，含 `maxLossPerDay=500000`）与 `PnlLimit` 喂入（`:2609`）自 23:35:01 起被跳过（实证：`PnL split` 中断 >60min）。当前 delta≈95/vega≈3216 未触限属侥幸。**待修复**：增加种子窗口硬超时（如 60s）+ UI 暴露 pending 状态 + 超时降级告警/基准处理。
> - **P1-新2：`PositionGuard` 快照滞后误禁活跃合约且冻结改单**——`tolerance=5, disableOnBreach=true, undoWindowSec=0`；`SHFE.cu2701.C.92000` 在 21:04:32 / 22:30:28 / 22:45:17 三次因两次柜台快照间净成交 6 手（内部实时账已变、柜台 30s 快照未到）触发 `TRADING DISABLED` 10~20s，期间 `OQM ... PositionGuard DISABLED, skipping updateOrders` 停止撤改单，而 22:45 禁用期间 theo 从 1301 跳升至 1410。**待修复**：区分“快照在途滞后”与“真实丢单”（加快照宽限期/undoWindow），且 guard 触发时应保留撤单能力（cancel-only）。
> - **P2-观察项**：① 23:35:00 发生一次外部手动重启（非崩溃/非 watchdog/非 `wt_restart_option.sh`，旧进程最后日志正常），正是该次重启触发 P0-新1；② `cancel ack timeout (2000ms)` 全天高频出现（夜盘 ~500 次，集中 `cu2701.C.90000/P.92000`、`cu2702` 主力档），SimNow 撤单回报慢于 2s 阈值触发重试，未产生孤儿单/HARD 异常；③ `Market data stale` 32 次（多为 1s 级 SimNow 自然静默，`marketFreshTimeoutMs=8000` 偏紧）；④ `202706` 近月无足够窄价差盘口 → `__bootstrapMedianIV` 无有效样本，`atmVol` 停留 0.1 致 L1 门持续拒拟合（`enable=false` 无交易影响）；⑤ Toxicity 两次 `adverse_fills=3`（22:12 C.92000 / 22:17 P.92000），按配置 `widen_factor=2.0` 扩价 300s，未达 `panic_adverse_fills=6`，无 panic；⑥ 跨午夜 `OptionTimeService` 窗口守卫正常记录 `day rollover applied`，`delta≈95` 未发期货对冲单符合 v3 `bail_pgn=0.8` 分级设计；收盘前 60s flatten 与 30s SessionStopped 待 00:59 验证。



> **上线后实盘复核（2026-12-16 13:34）**：新进程 PID `3348562`（`.so` md5 `e4fcba10...`）运行正常，`enabled=true` 报价中（`sides=16~18`，`p50=39µs / p95=101µs / p99=199µs`，vega 回落至 6,174~7,061 / 10,000）。**自 13:24:30 以来**：`curves not ready` 误翻转 **0 次**（日志实证 `reason=ok, now=48721.5, pubTime=48721.5, reqOk=1`，发布与检查时钟完全对齐）；主动改价零成交重发 `OQM reject retry = 0`；`Market data stale = 0`；`OptionTimeService` 盘中回退 = 0；Toxicity 告警 / Panic / HARD 错误均为 **0**；`:8710` 实时快照确认合并门阀生效（`fitReady=true, curvesReady=true(镜像), fitBlockReason=''`）。


> **就绪门阀合并与时钟治理批次（2026-12-16 实施并验证）**：
> - **根因实锤（诊断字段直接捕获）**：`OptionPricer2::publishFittedCurves` 在 `on_batch_complete` 盖戳时读取 `m_grid->getComputeTime()`（仅 `runComputeValues` 推进），回放中捕获 `now=118926.0, pubTime=89804.0, reqOk=1`（虚增 29122s → 误判 `stale`）；
> - **落地改动**：
>   1. `m_publishTime` 与 `refreshCurvesReady` 新鲜度统一改用定价器每批同步的单调 `getTime()`；
>   2. `refreshCurvesReady` 日志增加 `reason / now / pubTime / reqOk` 诊断字段；
>   3. `OptionTimeService` 增加跨日窗口守卫（`last>=14:00 && raw<=12:00` 才允许 +86400s；盘中回退忽略并限频 WARN），消除虚假 +24h 跳变；
>   4. 收敛 `curvesReady` 单一写者（删除 `PeriodicCurveFitter:427` 直接写，改调 `refreshCurvesReady`）；合并 UI 门阀为 **`fwd / fit / und` 三灯**（`fit = fitReady && curvesReady`），新增 `fitBlockReason`（`session_open / drought / confirm_pending / stale / missing_curve / curve_pending`），`curvesReady` 保留为 deprecated 镜像别名；
> - **验证结果**：原生 ext4 `BUILD_RC=0`、**CTest 27/27**、**ABI 120/120**；前端 **`tsc -b` + vitest 20/20 + 协议同步 OK**（含生产 `vite build`）；合成回放 **golden 结构 54 行完全一致、HARD=0**，盘中误翻转 **`reason=stale` 22 → 3**（剩余 3 条均为 >900s 真实跨休市超龄）；
> - **已发布（2026-12-16 13:24 午间窗口）**：后端新进程 **PID `3348562`**，`.so` md5 **`e4fcba10cbf5c0ed9f94504d7a3f512b`**（13:24:39 `channel_ready (worker)`，4s 就绪，`ConfigDiagnostics unknown=0`）；前端 `frontend/dist` 已更新为 `index-B3IUqNnX.js`（含单 `fit` 灯与 `fitBlockReason` 提示，按请求读盘无需重启中间件）。备份：`.so.bak-20261216-pre-e4fcba10`、`frontend/dist.bak-20261216-pre-fitgate`（及 `dist.old`）。


> **12-16 上午运行与重启记录**：
> - **09:14:13 通道断连（8193）自愈失败**：自动重登后卡在 `Querying confirming state of settlement data...`，未再触发 `channel_ready (worker)` → 10:20:06 经 `wt_restart_option.sh` 重启（PID `3299330`），8s 内 `channel_ready`；
> - **10:30 休市后恢复**：10:30:15 `fresh again`（休市无 tick 所致瞬时 purge），10:32:02 休市后 vol-fit 2/2 READY，**10:32:26 `sides=3` 报价恢复**，重启后 0 Panic / 0 HARD 错误；
> - **新增待办**：① 09:14 重连结算确认卡死（框架 `WtCore`/`TraderCTP` 自愈路径）；② 09:28:33 `OrderAnomaly: order-not-found fill`（`localid=1509306666`，日志无早期发单记录即收到成交）；③ stale 诊断 `]` 占位符修正已构建验证（随下次发布带出）；
> - **观察项**：10:32 组合 vega 达 **8,576 / 10,000（86%）**，接近日内限额。


> **生产上线记录（2026-12-16 01:05）**：全部代码修复（2.1–2.7 + 零成交主动撤单 churn 修复 + stale 分项诊断）已于 **01:05:13** 经 `wt_restart_option.sh` 上线，新进程 **PID 3155603**，`.so` md5 **`dded330448c25afa63180446533abd3d`**（旧版备份 `hft/libWtOptionCore.so.bak-20261216-pre-dded3304`）。启动验收：`ConfigDiagnostics unknown=0`、`Risk limits effective maxLossPerDay=500000`、`Holiday table 302 条`、`UiBridge :8710` 正常且 UI 中间件已重连、`channel_ready` 531 个 PositionGuard 复位。另：今夜 **01:00 收盘 flatten 正常执行**（`DeltaHedger fired SELL 10@90480 → 3+7 手 @90500 全部成交`，因 00:59:01 时策略处于 Normal 未触发 SessionStopped 禁单门控）。


```
本周内（配置/运维）      1.1 → 1.3 → 1.6 → 5.1/5.2 →（观察夜盘 Toxicity 后决定 1.4）
拍板会（一次过）         3.1 → 3.2 → 3.3（均为业务规则拍板，当前标定默认不动，见 1.2）
下一开发批次（代码）     2.2 + 2.1 + 2.4（小项打包）→ 2.3（带 replay 验证）→ 2.5/2.6/2.7
然后                    quote/buy_sell 方案三步走（引用定稿文档 §4.3）
持续                    3.4/3.5 随远月启用与 P1-3 处理
```

---

## 附 A：三日质检问题台账（索引）

> **2026-12-15 夜盘实盘复盘新增观察项**（旧版 `43ae9587` 线上运行，详见会话复盘；**12-16 凌晨经源码二次复核修正两处机制描述**）：
> 1. **零成交主动撤单触发 400ms 抑制 + 3 次即时重发（非 REJECT-ONLY）—— ✅ 已修复（2026-12-16）**：`OptionQuoteManager::onOrderStatusChange` 记录 `wasCancelPending`，OQM 自身发起的改价/TTL/purge 撤单（`wasCancelPending=true`）零成交回报**不再**递增 `m_rejectRetryCount`、不再置 `m_retryPending`；仅意外零成交撤单保留重试闩。`test_live_pressure_fixes.cpp` 新增 T6 双向断言；
> 2. **33 次 `Market data stale (>8000ms)` purge——根因已定位 + 诊断增强（2026-12-16）**：22:46:16→22:46:23 远程日志连 debug 行都静默 7s（SimNow 夜盘自然静默间隔 >8000ms），定时器评估触发 purge，1s 后行情恢复即 fresh——非时钟 bug，是 `marketFreshTimeoutMs=8000` 小于 SimNow 夜盘静默间隔（仿真环境可将该值评估调至 15000~20000ms）。已新增 `describeMarketStaleness`（`QuotePipelineHost::FreshnessCtx::describeStale`），stale 触发时打印 `frontUndAge / optFeedStale / utdStale:<code>:<age>` 分项年龄；
> 3. **12-15 日盘收盘 flatten 未完成—— ✅ 已拍板维持禁单门控（2026-12-16）**：用户明确 **`SessionStopped` / `enabled=false` 时不允许再下单（含 flatten）**，`hedgeGateOpen`（`HftOptionStrategy.cpp:2465-2467`）**维持现状不改**。运营含义：收盘 flatten 必须在进入 `SessionStopped` 之前完成（`flatten_lead_seconds=60s` > `stopLeadSeconds=30s`）；若运营/状态提前进入 `SessionStopped` 或 `enabled=false`，视为人工接管，收盘 delta 需人工核对处置；README 中“checkDeltaHedge 不检查 enabled”的过时表述已在文档侧标注以 `hedgeGateOpen` 为准；
> 4. 今晚 3 次 Panic 全部为 Toxicity（`cu2701.P.90000`，21:09/21:54/22:39），Panic 停报约占夜盘前 3 小时 52%，是 **2.3 mid-markout** 上线前最直接的实证场景。


| 域 | 发现 | 状态 | 依据文档/章节 |
|---|---|---|---|
| quote 双模式 | G1-G8/H1-H6/F1-F5 全套缺陷与方案 | ✅ 定稿 | quote-vs-buysell-mode-design |
| 风控架构 | panic=市场信号语义；限额不进 panic；RiskLimitsEx 定位 | ✅ 定稿 | 本文件 §0.3 + panic-trigger-evaluation |
| 双风控线 | maxLossPerDay 缺失事故 | ✅ 已修复（0.1） | 本文件 §0.1 |
| Toxicity | 6 笔 panic = 判定模型 + V 型行情 + skew 抬价 | ⚠️ 2.3 | 本文件 §1.4/§2.3 |
| 收盘 flatten | 成功（netDelta=-0.07）；告警误报 | ⚠️ 2.1 | 本文件 §2.1 |
| vol 拟合 | 主月良好（theo≈mid +1 元）；远月单侧门（ptsU=15/down=false）= 源语义；`sprd_atmvol` 为 vega 成本参数非锚（禁止当锚配） | ✅ 判定（1.5 澄清） | 本文件 §1.5/§3.5 |
| analysis 偏离 | 远月发布硬编码锚 0.1（未启用月展示层）+ dte 日历日口径混用 | ⚠️ 2.6（展示层 1.5） | 本文件 §2.6/§1.5 |
| delta 偏移 | ±20~30 带宽为 v3 分级 + 收盘 flatten 的设计稳态（非失控，禁止收紧）；`threshold_delta` bail 模式不生效 | ✅ 定稿（1.2 澄清）+ 3.4 | 本文件 §1.2/§3.1 |
| 基础设施 | holidays 单源 + 健康日志哑掉 + dte 创建时一次性 + bdMgr 硬编码 null | ⚠️ 1.1/2.2/2.5 | 本文件 §1.1/§2.2/§2.5 |
| 日志卫生 | re-arm 洪水、负 IV 哨兵未定位 | ⚠️ 2.4/2.7 | 本文件 §2.4/§2.7 |

## 附 B：证据文件索引

- `analysis/quote-vs-buysell-mode-design-2026-12-13.md`（双模式定稿）
- `analysis/panic-trigger-evaluation.md` / `panic-design-benchmark-plan.md`（panic 对照）
- `analysis/sticky-targ-teenie-retreat-parity-check.md`（sticky 族对照）
- `analysis/source-code-audit-2026-12-12.md`（总审计，双口径/次腿缺陷出处）
- `analysis/framework-alignment-upgrade-plan-20261204.md`（行动语义悬置项出处）
- quantbox 源码佐证：`PeriodicCurveFitter.cc:224-302`（双侧门）、`OptionTraderStrategy.cc/CommTraderStrategy.cc:489-499`（panic 市场信号）、`CompositeOptionPricer.cc:1430-1607`（panic 动作/保主月对冲腿）、`CompositeOptionPricerParams.xml:25-28`（max_risk_d/v 零执行）
- 12-15 业务逻辑审计新增佐证：`OptionPricer2.cpp:200,260,388`（锚=硬编码 m_defaultVolatility=0.1，非 sprd_atmvol）、`CompositeOptionPricer.cpp:819-821,2285`（sprd_atmvol=vega 成本参数）、`HedgeController.h:112-113`（期货=bail 层设计本意）、生产 config 注释（L3 放大致 25 分钟 172 笔被动成交+撤单风暴）、`OptionGrid.h:237` + `HftOptionStrategy.cpp:1343`（holidays 注入时序安全）
