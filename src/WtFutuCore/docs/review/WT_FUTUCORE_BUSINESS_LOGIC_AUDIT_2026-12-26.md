# WtFutuCore 业务逻辑深度审计与优化报告（含二次复核修订）

- **日期**：2026-12-26
- **代码基线**：仓库 `HEAD = c057ddc6011bd70424fd8789e65361212c72c675`（含 12-23/24 五维审计整改 Wave1/2 + 批次 B、F1–F5、一-4/一-5）
- **线上基线**：`129.211.5.54` 的 `WtUftRunner` 自 2026-12-25 23:06 起运行 5 件套（源码提交 `280cac95` + 一-4/一-5），业务逻辑与当前 HEAD 同源（其后仅有 UI、注释与文档提交）。
- **线上数据依据**（全程只读采集）：
  - `dist/WtRunnerFutu/config.yaml`（活跃策略 `futu_mm_ec_live`、`futu_mm_ma_live` 非敏感参数）、`coordinator_ec.yaml`、`coordinator_ma.yaml`、`spread_arbitrage_ec.yaml`、`spread_arbitrage_ma.yaml`、`logcfg.yaml`；
  - `Logs/Runner_2026-12-25.log`（全天约 7 万行）、`Logs/bilateral_stats_20261225.log`、UI 桥实时 `/api/state` 快照；
  - 持久化热参快照 `generated/param_store/hotparam_state_*.json`（复核时 `fixed: {}`、`per_contract: {}` 已回静态基线）。
- **操作边界声明**：本次审计与二次复核**全程只读**，未修改任何代码与线上配置，未重启任何进程，未向 `AGENTS.md` 写入代码修改计划。本文件仅落盘到本地仓库，未执行 git commit/push。
- **路径约定**：下文未写目录的文件均相对 `src/WtFutuCore/`；`signals/...`、`arb/...` 相对该目录；框架文件给出仓库相对路径。

---

## 红线与既有裁定（本报告所有建议的共同前提）

1. `HaltGate = legacy` 保持不动；`useBilateralQuote = false` 保持不动（且建议 loader 直接锁死 `true` 路径）。
2. 保留 `is_my_order` 跨策略归属隔离、本地 `position.membin` 独立账本与「持仓匹配 / `POSITION-DRIFT` 实时对账暂缓」裁定；不做账户平仓量静默封顶。
3. 策略层**绝不解析柜台错误码或错误文本**、不伪造 `on_entrust(true)`、不盲目拆 `_cb_mtx`。（本报告引用 `ErrCode` 数字仅来自对**离线历史日志**的统计归类，用于解释拒单现象，所有给策略代码的修复方案均只用 localid 有效性、`on_entrust` bool 与 `WTSCancelRejectType` 枚举。）
4. **`pre_settle` 绝不顶替 `pre_close`**；昨收锚缺失时不用失真镜像日亏做强平（锚缺失降级 REVERSIBLE 或不数值熔断是既定正确裁定）。
5. **不擅改线上 `maxConsecutiveSameSide = 5`**。本报告只量化其影响、指出其机制问题并给出不改数值的机制优化；任何线上阈值数值变更须用户单独拍板。
6. **delta 归策略**（skew、qty 衰减、义务、retreat 归一化分母只用 `contract_max_delta` / `portfolio_max_delta` 软限）、**position 归风控**（`maxPosition` 只用于硬闸门）；软限不直接触发风控硬停机。
7. 回测 `isBacktest: true` 下「`on_trade` 不发新 MM 单、下一 tick 重挂」与 `useAsyncArbThread: false` 是防 mocker 迭代器重入的硬红线，本报告建议的补挂修复不打破它。

---

# 第一部分：对上一轮口头报告的二次复核台账

本轮在形成初版结论后，又做了独立的第二遍逐条复核：对全部 P0/P1 结论和关键 P2 重新打开源码核对行号与分支条件，重算线上日志统计，专门排查子审查误读、数值口径混淆与边界条件漏写。结果如下。

## A. 复核后确认属实并予以**数值/表述修正**的 7 项

### M1. 12-25 拒单「笔数」修正（重要更正：不是 3 万笔，是 10,140 笔）
- **上一轮口头表述问题**：曾提到「拒单 3 万+ 次 / `20018` 3 万+ 次」。
- **复核发现原因**：正则 `Order FAILED|OrderInsert rejected|on_order.*false|ENTRUST.*fail` 匹配到的是 **30,340 行日志**，而每笔被拒委托会同时产生策略 `Order FAILED` 行、网关 `[trader_esunny] Order placing failed:` 行与错误事件行（约 3 行/笔含匹配关键词），把日志行数误当成了委托笔数。
- **精确对账证据**：按策略 `UftFutuMmStrategy[...] Order FAILED (count=...)` 唯一行计数 = **10,140 行**；按网关 `[trader_esunny] Order placing failed:` 唯一行解析 `instrument/action/qty` 加总也恰好 = **10,140 笔**，两套独立口径 1:1 对上。按错误码字段离线归类（仅日志统计）：
  - `20018`（资金不足）：**10,039 笔**（EC 7,495 笔 + MA 2,544 笔）；
  - `20031`（持仓不足平）：**61 笔**（全部 MA）；
  - `85002`（易盛报单插入错误）：**40 笔**（EC 15 + MA 25）。
  - 单笔手数分布（基于网关唯一行）：`ec2701 qty=10` 被拒 **6,163 笔**（属实，约占总拒单 60.8%），`MA705 qty=10` 1,362 笔，`MA701 qty=10` 987 笔；`qty=1`（scout）也有数百笔被拒。
- **修正后结论**：12-25 全天真实被拒委托为 **10,140 笔**，其中资金不足类 `20018` 为 **10,039 笔**——结论的严重性方向不变（拒单规模依然很大且集中在开仓），但数字以 **10,140 / 10,039** 为准。

### M2. 12-25 白天 ERROR 退避停报时长精确口径修正
- **上一轮口头表述问题**：把 `closed_episodes` 的墙钟总时长（EC 17,486s / MA 15,003s）直接拿来粗算，混入了「日盘尾盘停报、夜间重启后才恢复」的跨夜配对段（其中单对最长 7,224s / 7,250s）。
- **复核精确算法**：日盘连续做市时段取 09:00–10:15、10:30–11:30、13:30–14:58，合计 **13,380 秒**；对每一对 `(ERROR-PAUSED 时刻, auto-resumed 时刻)` 求与日盘做市区间的精确交集秒数。实测：
  - `futu_mm_ec_live`：闭合退避 **152 次**（全部起点在日盘内，未闭合残留 0 对），日盘做市时段内实际重叠停报 **9,376 秒（70.07%）**；
  - `futu_mm_ma_live`：闭合退避 **129 次**（全部起点在日盘内，未闭合 0 对），日盘做市时段内实际重叠停报 **7,802 秒（58.31%）**。
  - 中位单次停报墙钟时长约 61s（`min=11s` 为跨边界截断样本；大量单次 `reported_ms=60500ms`）。
- **重要归因不变**：这段时间运行的是 **15:45 部署前的 12-22 旧 `.so`**；15:45 换 F1–F5 新库并叠加 23:06 一-4/一-5 后，夜间在零拒单环境下 ERROR 停报为 0。白天高拒单根源（保证金与尺码）若在新库环境下重现，新库的 `ERROR` 阈值与退避机制（60s 封顶）仍会触发长停报，只是日间触发概率需要结合新库的试探期与衰减逻辑评估。

### M3. `BilateralQuoteStats` 的 `cov` 也不是绝对准确（修正「看 `cov` 就对」）
- **上一轮表述**：称 `ratio` 失真、「看 `cov`（段内覆盖率）才是对的」。
- **复核源码与线上实证**：
  - `ratio` 失真机理**确认**：`BilateralQuoteStats.h:367,409` 计算 `ratio = _total_bilateral_units / _session_total_secs`（分母是全天所有 section 计划总秒数，且盘中未到的未来 section 也算在分母里）；而 `flushSection`（`:434-435`）把 `_total_bilateral_units` **直接清零**（注释写「段内自包含口径：清零」，却忘了 `ratio` 还在用它做全量分子）→ 一次 flush 后 `ratio` 跌成「小段残余 / 全天秒数」，线上确实出现 `ratio=0.000483` 而实际段内在挂单。
  - `cov` 的问题**新查实**：`cov = (bil - _section_bil_baseline) / el`（`:375-376, 415-418`），其中 `el = now_units - _section_start_units`。在重启 `seedFrom` 续算与 `flushSection`/时间间隙重置边界，分子基线 `_section_bil_baseline` 与分母起点 `_section_start_units` 更新不同步，**线上 12-25 日志实测出现 `cov=1.087500`（108.75%，>100%）**（如 MA701 `ts=2105:00 ... bil=261 ... el=240 cov=1.087500`）。
- **修正后结论**：`ratio` 确定不可用；`cov` 比 `ratio` 更接近段内真实覆盖率，但在重启/flush 边界可能超过 100%，**两者在修好统计账本前都不宜直接拿去做硬性考核或告警阈值**，定性判断可同时参考 `inv[0]`（`both_empty` 双空）、`inv[1]`（`no_bid` 缺买）、`inv[2]`（`no_ask` 缺卖）的相对分布。长期修法是把「全天累计区间」与「段内区间」拆成独立累加器，分母用「当日已过去 session 秒数」而非全天计划秒数。

### M4. 义务层不做 `block_add` / `qty_decay` 的定性修正（有意设计取舍，非漏写 bug）
- **上一轮表述**：倾向把它作为「策略软库存控制失效」的代码缺陷（P1）。
- **复核证据**：`FutuRiskMonitor.cpp:1618-1619` 有明确注释：
  `// === block_add: 策略库存管理 (仅 flexible 加仓侧, 非风控措施) ===`
  `// obligation 加仓侧由被动价承担 (obligation_max_spread_ticks), 不在此阻断.`
  `FutuQuoter.cpp:106` 注释也写明「义务层实际挂单手数 = baseQty 整数手」。因此义务层不按 `qty_decay` 衰减、不接 `block_add` 是**作者明确写下的设计取舍**（以满足义务层深度），不能定性为漏接笔误。
- **同时修正 `bid_floor` 常态效果的夸大描述**：`bid_floor = mid - obligation_max_spread_ticks*tick`（线上 10 跳）只在原报价被 skew 压到离 mid **超过 10 跳**以外时才会把 bid 往上拉。线上 `skewTickMax=4`、`baseSpread`（MA 3 跳 / EC 9 跳）常态下，skew 极少把 L0 推到离 mid 10 跳以外，所以 **`bid_floor` 在常态下很少 binding**，不会普遍把 skew 拉回贴 mid。
- **修正后真实风险（保留，但归为 P2 设计/参数耦合副作用）**：当 `long_delta_util`（投影口径）≥1 触发 `force_ask_obligation` 时，`computeFlexiblePricesUnlocked`（`FutuQuoter.cpp:179-181`）把**所有非义务层双边手数清零**，唯一剩下的是手数恒为 `baseQty`（线上 10 手）的义务层——即使你的持仓已接近或达到软限，这一层加仓侧仍以 10 手继续被动挂单；叠加线上 `contract_max_delta=24 == maxPosition=24` 且 `takerReduceThreshold=1.0`，库存软管理与硬顶/taker 之间缓冲极窄。

### M5. `force_obligation` 下义务层 `level_offset` 推远减仓价的幅度校准
- **复核事实**：`FutuQuoter.cpp:103-105` 对 L1（`level=1`）固定加 `level_step*tick`（线上 `level_step=1.0`，即 **1 跳**：MA 1 元、EC 0.5 元）。当 `force_ask_obligation` 撤光 flexible 层后，唯一留下的义务层卖价确实比 SpreadOptimizer 算出的 `l0_ask` 外推了 1 跳，且 `ask_cap` 是 `mid+10t` 宽上限不会把它拉回。
- **严重度校准**：该外推是确定性行为，但幅度固定为 **1 跳**（不是大幅推远），且其初衷是义务层放在比 L0 次一档的位置。综合影响定为 **P2（确定的几何耦合副作用）**，而非子审查初评的 P1。若 `force` 时希望 L1 完全承担主力减仓价，应让 force 模式下的义务减仓侧不加后备 `level_offset`（或把义务层放在目标最优档）。

### M6. Retreat 静态价格 cap 边界精确化
- **复核确认**：retreat 是 `l0_bid = min(l0_bid, P_buy - R*tick)` 的**上限封顶**，绝不会把 bid 抬得比自然 `l0_bid` 更靠近盘口——方向上没有「越退越激进」的 bug。
- **公式本身语义复核（二次补充确认）**：`l0_bid = min(l0_bid, P_last_buy - R*tick)` 是成交价上限封顶。因为成交时 `P_last_buy` 通常在买盘附近（`≈ mid_0 - 常态半宽`），当 mid 逆向下跌 `Δ` 跳时自然 `l0_bid ≈ P_last_buy - Δ*tick`——`min` 取两者中更低者，**等价于「整个冷却期内 bid 始终比最新成交价至少低 R 跳」**（盘口不变时退 R 跳，mid 下跌时退得更多，绝不会反弹回原价接刀）。这与「即使行情没变也必须比最新成交价退 R 跳防同价位连续成交」的设计意图一致。
- **真正的问题（修正后定位到 5 处实现缺陷）**：① 实盘 `requoteAfterFill` 补挂在 `recordFill` 写锚之前（行情未变瞬间最易原价补挂）；② 场内残余旧单仍可能被 `sticky` 豁免不撤（当 `retreatTicks <= stickyThreshold` 时）或在撤单飞行期继续成交；③ 线上 `retreatTicks=10` 幅度远超 MA 全宽 3 跳，等于「前段该侧近乎停牌、遇急变又被下方偏离度判零」，而非「退几个 tick 继续做市」；④ 退幅固定无平滑衰减、到期瞬间归零弹回原价形成锯齿，且 `R==obligationMaxSpreadTicks=10` 在 force 带宽处被拉回；⑤ 不区分加减仓/订单来源/手数，减仓成交与非 MM 成交价也覆盖锚点。

### M7. 离线毒性分析脚本补充一处更严重的 markout 索引错误 + 线上日志级别实证
- **复核确认**（`scripts/analyze_toxicity_markout.py`）：
  - `:31` `TOXIC_SCORE = re.compile(r"\[TOXIC\] (\S+) score=([\d.]+) vpin=([\d.]+) is_toxic=(\w+)")` 把第 3 组当真 `vpin` 收进 `vpins`，`:192-193` 输出 `vpin` 分位数——而 C++ `StrategyCoordinator.cpp:1322-1326` 第 3 个参数传的是 `tox.predictive_toxicity`（门面里即 `combined_score`），**错标属实**。
  - **线上级别实证**：线上 `logcfg.yaml` `root.level = info`；`Runner_2026-12-25.log` 按级别统计为 `error: 42,387`、`warning: 11,220`、`info: 13,706`，**`debug` 行数为 0**。因此当前线上连这条错标的 `[TOXIC]` 日志都不产生；`AGENTS.md` 里「`vpin p50=0.516`」来自 9 月曾开启 debug 的回测数据集，不是近期线上分布。
  - `markouts`（`:105-116`）注释自述「用之后最近的成交价」：`bisect_left(times, ts+h)` 找的是**后续自有成交成交价**（`:111-115`）而非市场 mid——horizon 不固定且混入后续自身成交冲击（子审查所述属实）。
  - **新查实的第 3 处脚本 bug（比上述更致命）**：`:183-184` 调 `markouts([(t,s,p) for _,t,s,p in lead_fills], ...)` 和 `base_fills` 时，**把过滤后的子集列表传给了 `markouts`**，而 `markouts` 内部的 `times` 就是这个子集自己的时间数组——于是「引线成交」的 `ts+h` 只在**其它引线成交**里找下一笔，「基准成交」只在**其它基准成交**里找下一笔！大量样本 `bisect` 直接找不到而丢弃（`continue`），剩下的匹配到的也是毫无时间邻近性的其它窗口成交，导致引线 vs 基准的 markout 对比在数学上基本无效。必须改为传**全量成交时间数组**定位 `ts+h`，只对起点属于对应分组的成交样本计算。

## B. 复核后**撤回 / 推翻**的 1 项子审查误报

### R1. 【撤回】「`RollingIC` 在样本 50–99 时 IR 被钉死在常数 ±1/3」——误报
- **子审查原结论**：声称样本 50–99 时 10 段里 9 段长 5–9 返回 0、1 段非零，总体标准差公式使 IR 恒等于 `±1/3`。
- **复核源码铁证**：`src/WtFutuCore/signals/ICWeightTracker.h:229-235`：
  ```cpp
  constexpr uint32_t num_segments = 10;
  uint32_t seg_size = signal_history.size() / num_segments;
  if (seg_size < 10) {
      current_ic = ic;
      current_ir = 0.0;   // <--- 显式早退，IR 置 0（中性）
      return;
  }
  ```
  样本 50–99 时 `seg_size = 5..9 < 10`，**根本走不到分段 IR 计算**，直接令 `current_ir = 0.0`；在 `computeWeights` 中 `ic_factor = max(0.3, min(2.0, 1 + tanh(0))) = 1.0`（完全中性）。样本满 100 后 `seg_size=10` 才进入分段 IR 计算。
- **结论**：这是**明确的 100 样本预热门设计**，不是常数 IR bug。从问题清单中**正式删除该条**。（另注：`:241` 最后一段 `end = signal_history.size()` 吸收余数，满 100 后每段长度 ≥10，`:271` `<10` 保护不再误伤正常段。）

## C. 复核后**保留但补充精确触发边界 / 调整严重度**的条目

| 编号 | 条目 | 复核后精确边界与定级调整 |
|---|---|---|
| C-1 | **D-01 同步孤儿回放先于策略登记** | **维持 P0【确认缺陷】**。框架自带单测 `src/TestUnits/test_cancel_reject_contract_uft.cpp:1318-1363` 明确支持并测试 `orderInsert` 内同步回调后返回 `-2` 的回放路径。线上 12-25 `zombie=0` 说明在 Esunny 当时异步节奏下未大面积引爆（后续 `on_order` 到时会清槽掩盖），**确定性残留死槽/假 zombie 的典型触发组合**是：终态事件（如 `on_entrust(false)` 及其伴生终态）在同一孤儿批次里回放完毕且之后**不再有任何 `on_order`**，或网关/SDK 走同步回报回调。嵌套补挂同槽双活单需回放 `on_trade` 时深度门恰好放行且节流/门控通过。 |
| C-2 | **A6 `protect_ticks` 小数产生非整跳报价** | **维持 P1 潜伏配置雷，但注明线上当前不触发**：线上 `priceProtection: false`、`protectTicks: -1.0`，只有 `priceProtection=true` 时软 cap（`FutuQuoter.cpp:230-235`）才执行。若开启并把热参 `protect_ticks`（范围 `0.5~10000`）设为小数即产生非整跳价被交易所拒。 |
| C-3 | **`protectTicks` 负值、热参 `max_price_deviation` 等** | 线上静态 `protectTicks=-1.0` 在 `priceProtection=false` 下无影响；若开启 `priceProtection=true` 而保留 `-1.0`，效果是把 bid 再往下压 1 跳、ask 往上抬 1 跳（被动拉宽，不危险）。 |
| C-4 | **`qtyDecayFactor` 负值放大手数** | 复核确认 `FutuConfigLoader.cpp:357` 读取 `qtyDecayFactor`（代码默认 2.0）后**无正负校验**；线上为 `0.7`（安全）。配成负数时 `exp(-factor*util)>1` 会指数放大 flexible 手数——定为 P2 配置校验缺口（静态配置才可达，非热参键）。 |
| C-5 | **`deltaSkewPower=0` 致零库存非零驱动** | 复核确认 `fastPow` 最终走 `std::pow`（`SpreadOptimizer.cpp:28`），C++ 标准 `std::pow(0,0)=1.0`，故 `signedPow(0,0)=1` 成立——但**仅当静态配置 `deltaSkewPower: 0`** 时触发（线上 `1.0`，且 `fromVariant` 无下界拦截）。定 P2/P3 配置边界。 |
| C-6 | **`skew_cross_max_ticks < 0` 倒置 clamp** | 数学复核成立：`clamp_limit < 0` 时 `std::max(-clamp_limit, std::min(clamp_limit, x)) = -clamp_limit > 0` 恒为正 skew。仅静态负值配置可达（线上 `skewCrossMaxTicks=3.0`），P2 配置校验缺口。 |
| C-7 | **`OFI` `window > 128` 累计漂移** | 复核确认：`OFISignalSource` 构造函数（`OFISignalSource.h:38-41`）直接拷 `_cfg` 不经 `setConfig`，`SignalAggregator.h:372-374` 直接 `make_unique<OFISignalSource>(ofi_cfg)`；`RingBuffer<double,128>` 满后 `_size` 恒 128，若 `window>128` 则 `while(size > window)`（:126）永不执行。线上 `ofi.window=50` 安全。定 P2 配置边界。 |
| C-8 | **`_day_closeout_done` 依赖 `09:00–09:14` 窄窗跨日清理** | 代码事实属实（`CloseoutOrchestrator.cpp:55-59, 86-87` 配 `SessionPhaseManager.h:119-124` 仅 `hour==9 && min<15`；夜间复位保留 `_day_closeout_done`）。但要造成「次日 14:58 白盘 closeout 被整天抑制」，需要**该策略实例的所有合约在整个 09:00–09:14 都没有一次 tick 进入 `processTriggerImpl`**，且要求夜间 `nightMinutesBefore=0` 等特定组合。对 MA701/ec2701 这种 09:00:00 必有开盘 tick 的主力几乎不会发生。**严重度从 P2 降为 P3（低概率理论边界）**。 |
| C-9 | **热参 `base_qty` 不受 `allowRiskHotUpdate=false` 约束** | 复核确认 `FutuHotParamLive.cpp:34` `HP_BASE_QTY` 范围为 `[1.0, param_spec::BASE_QTY.max_val]`（`FutuConfig.h:44` `max_val=100.0`），末两位标志为 `risk_tier=0, allow_risk` 非必需（`HP_MAX_DELTA` 为 `0, 1`）。因此 `allowRiskHotUpdate=false` 只拦 `HP_MAX_DELTA`/`HP_CONTRACT_MAX_DELTA`，**`base_qty` 仍可热调到 100 手**、`level_qty_multiplier` 可调到 10.0。属实，P2 门禁缺口。 |
| C-10 | **`Closeout` `maxRetries` 计数语义** | 复核确认 `FutuRiskMonitor.cpp:1124` 进入 `FAILED` 先 `retry_count++`，`:1248` 判 `retry_count >= max_retries` 耗尽。即 `maxRetries=10` 为「最多 10 次进入失败态（1 首试 + 9 重试）」，`maxRetries=1` 为 0 次重试。属实，按 P3 语义/文档对齐处理。 |
| C-11 | **IC `consistency_boost` 偏袒少数派的精确区间** | 公式（`ICWeightTracker.h:546-548`）确认：`consistency = |Σ sign*base_w| / Σ base_w`（投票基础权重归一后的净方向优势）。当多数派权重占比 `p` 满足 `50% < p < 75%` 时，`consistency = 2p-1 < 0.5` → 多数派乘子 `0.8+0.4c` 小于少数派 `1.2-0.4c`！即**多数派占比在 50%–75% 之间时，越温和的多数反而越受罚**；仅当多数占比 >75% 时多数派才真正得到 boost。此外 `|signal_val|<=0.01` 的中性信号走 else 分支也拿反对派 boost（`consistency>0` 时）。确认 P2 公式缺陷。 |
| C-12 | **热参权重调 `0` 被 `weight_floor` 抬活** | 复核全链路确认：`SignalAggregator::computeAlpha` 第 614 行调 `getDynamicWeight`（`:800-804`）读 `_dynamic_weights`，该数组由 `_weight_framework->processTick(...)`（`SignalAggregator.h:594-600`）写入；`processTick` 无 warmup 早退恒返回 `true`（`ICWeightTracker.h:646`），故从第一拍起 `_weights_valid=true`。`computeWeights`（`:555`）`w = std::max(_cfg.weight_floor, w)`（`weight_floor` 默认 `0.05`，`:431`）确实会把 `w_base=0` 抬成 `0.05`。确认 P2 缺陷（设 0 不能彻底关闭信号权重）。 |

## D. 重点核心结论复核确认清单（全部通过二次源码核对）

以下上一轮核心结论**全部确认成立、未推翻**（细节与证据见第二部分对应章节）：

- 平今平昨三层断链（两段码 `commInfo` 实盘恒 NULL、游标异步拒单不翻转且 reset 清零、不拆今昨桶）；
- EC 线上 arb 队列消费不看 `enabled`/HALT/时段/时效（`ArbExecutionBridge.cpp` 0 处 `isTradingHalted`/`is_trading_session`）；
- 线上 `preclose=0` 导致 `DAILY_LOSS` 数值日亏强平被抑制、全组合一票否决粒度；
- 毒性 `vpinShadowOnly` 默认 true 关死全部 `is_toxic` 硬停、观测链断、`[TOXIC]` 列错标；
- `SideFillBreaker` 手数口径线上 5=5 手、双边停报撤减仓侧、翻仓豁免、反侧清零、非 MM 混入、UI 不显示；
- `projected_long/short` 丢掉负 delta 符号截断（违背 `PreTradeDecision.h:39` 公式）；
- `SpreadOptimizer` 到达自身 `maxSpreadMult` 的 90% 触发 runaway `pause_quoting`；非 force 加宽被 `maxPriceDeviation` 判 `qty=0` 静默撤光；
- 实盘 `requoteAfterFill` 早于 tracker 更新与 `recordFill`；`on_order` 先清 `_order_id_to_level` 致 scout 保护丢失；全成 `on_order` 不触发补挂；补挂只平移 `mid_delta` 且全簿刷新可误撤健康侧；
- Retreat 不区分加减仓/来源、不消费 delta、`retreatTicks=10` 线上值与义务带宽/偏离度冲突；
- Closeout 逐合约 `EXECUTING` 零成交不追价（`_consecutive_zero_fills` 仅在 5s inflight 超时时增，`:421`；legacy `updateRoundFill` 在 `:1142` 不被逐合约路径调用）、无失败推进、跨节只管 `FAILED`/`COMPLETED`（`:117-156`）；
- 锁板/单边盘口 `preCheck` 早退不撤存量且不更新盯市（`StrategyCoordinator.cpp:1165-1180`）；
- MM 撤单重试 `ok=false` 先烧次数、发送处丢返回值（`UnifiedOrderTracker.cpp:431-437` vs `StrategyCoordinator.cpp:1955`）；zombie 后合约级 `cancel_all` 跨源误撤本策略非 MM 单；`WCRT_REJECTED_LIVE` 清 pending 5Hz 无上限重撤（`:2485-2504`）；
- Router 实盘 `_now_ms` 被 tick 业务时间覆盖导致静默期计时冻结（`OrderRouter.cpp:61-65, 492` + `UftFutuMmStrategy.cpp:1407`）；`RateCounter` `now_ms - window_start` 无下溢保护（`OrderRouter.h:58`）；
- 多子单按整层父手数重复登记、`totalQty` 在 `onOrderEvent` 未用；`_order_error_count` 被任意 MM 首 ack 或任意成交清零击穿试探期 `threshold-1`；`orderErrorThreshold` 线上残留 1000（loader 默认 10）；
- 信号层 sticky-valid、TradeFlow 用挂单减少冒充成交量+方向错配+惰性 prune、`Vol` gap 不清 `vol_tier` 且 `should_pause` 不看 `valid`、`loadConfig` 返回值被忽略（`FutuModuleAssembler.cpp:112`）+ 旧 schema/缺文件引用雷；
- 非 anchor 不随 anchor 跳价即时保护、LeadLag `window` 失效（`RingBuffer<double,64>` 不按 window 截断，`LeadLagSignalSource.h:188-194,229`）与脉冲稀释；
- 路径 A `useBilateralQuote=true` 结构性不兼容（共享 localid、错用 `stra_cancel`、`WOT_OPEN` 硬编码）；
- 实盘跨午夜/跨交易日不触发 `resetSession`（`WtUftCore/WtUftTicker.cpp` 仅启动一次 `on_session_begin`）与回测/实盘 5 大结构性差异。

---

# 第二部分：修订后的完整业务逻辑审计报告

## 一、执行摘要

`WtFutuCore` 的**架构主干是健康且经过多轮实战加固的**：
- delta（策略软控）与 position（风控硬闸）的边界在主干代码与公式分母上落实；
- B+ 订单槽状态机（撤单确认才清槽、PendingCancel 计入全源 pending、不 force-untrack 活单）在 12-25 实盘把 794 次撤单慢 ack 救回到 **0 zombie**；
- 价格计算全链路向外取整（bid floor、ask ceil），不交叉、硬防穿方向单调；
- 强平/减仓/默认 closeout 走 `stra_exit_*` 纯平仓（`WOT_CLOSE`），不落入 `AT_Open` 反向开仓；
- 实盘 `stra_cancel_all` 已收窄为只撤本 ctx 的单（不会误撤同账户 CTA）；
- 日亏锚缺失时不拿 `pre_settle` 顶替、不用失真镜像日亏强平；热参单写者 + 版本 CAS + 风险分级门禁 + 回读回滚成熟可靠。

**当前最需要解决的 5 个核心矛盾**：

1. **「以为开着、实际关着 / 以为有限制、实际不适用」的静默保护缺口**：
   - 线上 `maxDailyLoss=-50000` 因 Esunny `preclose=0`（禁 `pre_settle` 顶替裁定）处于**数值强平抑制**状态；
   - 线上 `toxicityDetector.enabled=true` 因 `vpinShadowOnly` 默认 true 处于**硬停全关**状态，且观测链断裂；
   - `maxOrders=32` 只 reserve 不限笔数；`levelQtyMultiplier=0.7` 在当前两层结构下是 placebo；`elevatedThreshold`/`should_widen` 对拉宽无效。
2. **平仓与强平在 `CoverToday` 品种（INE EC、未来 SHFE 扩所）上的 P0 平今/平昨断链**：`commInfo` 两段码实盘恒 NULL 叠加游标与拆桶缺陷，昨仓为 0 的纯今仓或混合仓可能平不掉甚至无限重试而不报 `FAILED_FINAL`。
3. **回报时序与多子单账本的竞态**：同步孤儿回放在策略登记前重入（P0 D-01）；实盘成交后补挂早于 tracker 扣账与 retreat 写入；`on_order`/`on_trade` 无序导致 scout 保护丢失、全成不补挂、pending/position 双计；多子单每个子单记整层父手数。
4. **定价保护与库存软控的方向/边界反转**：`projected_long` 丢负号导致「越减仓越压减仓挂单」；宽度到自身 `maxSpreadMult` 90% 就撤单停报；保护加宽被 `maxPriceDeviation` 判 `qty=0` 静默撤光；retreat 静态锚定 `last_fill_price` 在趋势中失效且线上 `retreatTicks=10` 退幅过大；`SideFillBreaker` 线上 5 手误伤面大且触发即撤双边（连减仓侧一起停）却不在 UI 显示。
5. **共享账户/资金约束下的拒单—退避—占空比螺旋，以及多模块跨源污染**：
   - 12-25 白天旧 `.so` 因 `20018` 资金不足拒单（全天去重共 10,039 笔，其中 EC `qty=10` 单规格 6,163 笔）触发日盘内 **EC 70.07% / MA 58.31%** 的做市时段重叠 `ERROR` 停报；
   - EC 线上开着跨期套利（`useSpreadArbitrage=true, useAsyncArbThread=true, spread_arbitrage.enabled=true`），但 arb 队列在 HALT 与非交易时段仍可能漏发单，且 arb 成交直接喂进 MM 的 `SideFillBreaker`、retreat 和补挂。

## 二、线上 12-25 运行实况精确切分（新库 vs 旧库）

| 指标 | 12-25 白天（09:00–14:58，12-22 旧 `.so`） | 12-25 夜晚（21:00–23:00，15:45 后 F1–F5 新库，23:06 叠加一-4/一-5） |
|---|---|---|
| 被拒委托笔数（去重） | 拒单几乎全部集中在白天：09 点时段拒单 7,229 次（网关行口径）、10 点 2,560 次、11 点 86、13 点 95、14 点 170；全天合计 **10,140 笔**（`20018` **10,039**、`20031` 61、`85002` 40） | **`20018` 拒单为 0**（14:58 平仓释放仿真保证金后环境干净） |
| `ERROR` 指数退避停报 | EC **152 次**（日盘重叠停报 **9,376s / 13,380s = 70.07%**）；MA **129 次**（日盘重叠 **7,802s = 58.31%**）；单次多卡在约 60s 上限 | **0 次**（夜间无拒单驱动） |
| `SideFillBreaker` | 旧语义按「笔数」（09:04 `5 consecutive same-side buy fills`） | 新语义按「手数」，21:00–21:55 触发 **5 次**（MA701 3 次、MA705 2 次），每次撤全部 MM 单双边停 5s |
| 收盘平仓 closeout | 14:58 旧 anchor-delta 对冲式平仓：MA 卖 3 手 1 轮（1.25s）完成；EC 买 9 手分 9 轮每轮 1 手共 13s 完成 | 22:58 新 `per_contract_flatten` 逐合约纯平仓：MA701 -2、MA705 +2 共 4 手，**508ms** 全部完成 |
| 毒性停报 / zombie / ORDER_RATE | 全天 `TOXIC-EPISODE` = **0**（shadow 关闭硬停）、`ZOMBIE` = **0**、`ORDER_RATE` = **0**；撤单重试 `retry#1`=776、`retry#2`=18、`retry#3`=0 | 同左 |
| 双边覆盖率（`bilateral_stats` 口径，注意 `cov` 偶有边界超调、`ratio` 失真） | EC 09:30–09:40 段 `cov≈0.0067–0.011`（大量时间处于停报） | MA 非停报时段 5 分钟段 `cov` 中位数约 **0.86–0.88**（覆盖率本身良好） |
| 延迟 | 全天 `t2q_p99` 中位数约 **368.5µs**（KPI 窗口统计），报价主链 CPU 延迟健康；`fc_p99` 多数样本为 `n/a`（`ORDER_TO_ACK` 有效样本门槛或埋点漏斗未出数） | 同左 |

**结论**：当前线上最大的性能瓶颈不是策略 CPU 速度（t2q 是亚毫秒级），而是 **① 白天保证金不足引发的拒单—退避停摆；② 多个保护/退价/熔断机制在参数或边界下偏离设计初衷；③ UI 对部分真实停报原因不可见。**

---

## 三、模块 1：定价计算与报价生成逻辑

### 3.1 生效链路与精确公式（`useBilateralQuote=false`、`HaltGate=legacy`）

1. **基础价差（全宽 tick 数）** `SpreadOptimizer::computeBaseSpread`（`SpreadOptimizer.cpp:284-319`）：
   ```
   depth_adj = (avg_depth <= 0) ? noDepthSpreadMult(1.5)
                                : 1 / (1 + (avg_depth/depthNorm)*depthSensitivity*depthSensitivityScale)
   spread = base_spread * depth_adj + (vol.valid ? phi * (vol_percentile/volPctScale) * volScale : 0)
   spread = clamp(spread, base_spread*minSpreadMult, base_spread*maxSpreadMult)
   ```
   线上参数：`baseSpread` EC=9、MA=3，`minSpreadMult=1.0, maxSpreadMult=3.0, phi=0.2, volScale=5.0`。
2. **低置信度 spread_mult 二次放大**（`SpreadOptimizer.cpp:54-106`）：
   - 条件 `alpha.valid && conf < lowConfidenceThreshold(0.3)`：`raw_mult = 1 + (0.3-conf)/0.3 * lowConfidenceSpreadFactor(2.0)`（最高 3.0）；
   - EMA（`raw_mult > 1` 时 α=0.3，**不做向 1 均值回归**；`<=1` 时 α=0.5 且向 1 回归 5%/拍）+ 单拍 `+10%/-15%` 限幅（首拍不限）；
   - 乘到已 clamp 过的 `result.base_spread` 上（`result.base_spread *= _smoothed_spread_mult`）。
3. **Alpha 公允价**（`SpreadOptimizer.cpp:111-121`）：
   `fair_value = mid + clamp(alphaSensitivity(2.0) * alpha * confidence_weight * tick_size, ±half_spread_price)`，`mid = (bid0+ask0)/2`（简单 mid，无 microprice、无跨合约基差锚定）。
4. **Delta skew 整档平移**（`SpreadOptimizer.cpp:145-180, 321-353`）：
   - `r_p = portfolio_delta_skew / portfolio_max_delta`（`portfolio_delta_skew` 取 `total_delta_skew != 0 ? total_delta_skew : total_delta`，`total_delta_skew = Σ position_c*hr_slow_c`）；`r_c = cs->delta() / contract_max_delta`；
   - `driver = w_p(0.5)*sign(r_p)|r_p|^γ + w_c(1.0)*sign(r_c)|r_c|^γ`（`γ=deltaSkewPower=1.0`）；
   - `k = -quantizeSkewTicks(skewTickMax(4.0) * driver)`（整数跳滞环，`skewHysteresis=0.05`）；
   - `cross_authorized = (|r_p|≥1 || |r_c|≥1)`；`k_cap = cross_authorized ? min(k_max, max(1, spread_ticks-1)) : max(1, floor(half_spread))`；`delta_skew = clamp(k, -k_cap, k_cap)`，`total_skew` 再 clamp 到 `cross_authorized ? (half_spread + skewCrossMaxTicks(3)) : max(half_spread, k_cap)`；
   - `skew_price = total_skew * tick_size * spread_mult`（`spread_mult` 在此处又乘了一次，属于二阶缩放）；
   - 合成并向外取整：`bid = floor((fair_value - half + skew_price)/tick)*tick`，`ask = ceil((fair_value + half + skew_price)/tick)*tick`；
   - 交叉/非 finite 兜底 `pause_quoting=true`。
5. **波动/异常 pause 判定**（`SpreadOptimizer.cpp:254-255`）：
   `result.pause_quoting = result.pause_quoting || ctx.shouldPause() || (result.spread_mult >= max_spread_mult * pause_spread_mult_ratio)`。
6. **QuotePolicyChain 固定顺序**（`QuotePolicyChain.h:429-436`）：
   `RiskWidenPolicy`（按 `|total_delta|/portfolio_max_delta` ≥0.8/0.9 软加宽 ×1.2/×1.5）→ `ArbCloseSyncPolicy`（线上 `arb_close.enabled=false`，恒不动作）→ `LimitPricePolicy`（L0 触板双禁；L1 距板 ≤20t 宽度 ×2；L2 距涨停 ≤10t 禁 bid、距跌停 ≤10t 禁 ask；L3 距板 ≤0.5t 双禁）→ `ColdStartPolicy`（`cold_start` 时只向外拉至 `base_spread*maxSpreadMult` 最小全宽）→ `FillRetreatPolicy`（退价）。随后 Coordinator 叠加 `pending_drain` 侧阻断。
7. **FutuQuoter 档位展开**（`numLevels=2, obligationLevel=1`）：
   - **L0（scout 自由层）**：`level_offset = 0`；数量先 `computeQty(0) = base_qty*mult^0` 再 `min(..., scoutQty=1.0)`，再乘 `exp(-qtyDecayFactor(0.7)*util)`（仅当对应侧 `delta_util > 0`），再被 `block_add`/`!allow` 清零 → 常态 **L0 = 1 手**；
   - **L1（义务层）**：`bid = floor((l0_bid - level_step(1)*tick)/tick)*tick`、`ask = ceil((l0_ask + level_step*tick)/tick)*tick`（向外推 1 跳）；手数固定 `baseQty = 10`（不乘 `levelQtyMultiplier`、不衰减）；
   - 统一 `applyPriceProtection`（`:219-266`）：硬防穿市场 → 软保护（`priceProtection=true` 且 `!is_obligation_*` 时）→ `validatePrice`（非 `is_obligation_*` 侧超 `maxPriceDeviation` 直接 `qty=0`；`is_obligation_*` 侧 clamp 到涨跌停价、跳过 deviation）；
   - B+ 执行：触发更新先 `cancelLevelOrdersUnlocked`（保留 slot id 至终态），仅当 `level.order_ids.empty()` 才 `stra_buy/sell`（`flag=0` GFD）。

### 3.2 定价优点
1. **向外取整与单调防穿可靠**：`floor(bid)/ceil(ask)` 在数学上保证不交叉、不收窄原始价差；`applyPriceProtection` 对 bid 只 `min`、对 ask 只 `max`，方向单调不会互相抵消。
2. **delta/position 分母红线合规**：`SpreadOptimizer` 与 `computeInventoryStrategyInputs` 全部使用 delta 与 `contract_max_delta`/`portfolio_max_delta`，没有拿 `maxPosition` 做策略分母。
3. **整档 skew + 滞环解决亚 tick 死区**：驱动公式量纲一致（`computeDeltaSkewDriver` 内部正确除以 `portfolio_max_delta`，`SpreadOptimizer.cpp:327`），多头库存时整梯下移方向正确。
4. **`pause_quoting` 与 `ColdStart` 已被真实消费**：`SpreadOptimizer` 的 `pause_quoting` 会撤单并写入 `_pause_quoting_codes` 阻断事件补挂（`StrategyCoordinator.cpp:1627-1636`），不再是死字段；`ColdStart` 保留 alpha/skew 中心与前序拉宽只向外扩。
5. **热参内核严谨**：单执行器、dry-run、`allow_risk` 按值变化拦截、`ref_version` CAS、回读校验不符回滚、原子快照 `.bak` 恢复门禁、整数手 `base_qty` 校验，工程质量高。

### 3.3 定价缺点与建议（均为复核后版本）

#### （P1）`projected_long` 丢掉负 delta，压制减仓方向挂单（确认缺陷）
- **位置**：`FutuRiskMonitor.cpp:1575-1581`，与 `PreTradeDecision.h:39` 的注释公式 `(delta + 同向 pending×hedge_ratio) / contract_max_delta` 不符。
- **公式现状**：`projected_long = (delta>0 ? delta : 0) + pending_buy*hr`，把负 delta 截为 0。
- **例子**：净空 `delta=-20`、`maxDelta=30`，场上有自己挂的买平单 `pending_buy=10` → 算出 `long_delta_util = 10/30 = 0.33`，flexible 买平侧被乘 `exp(-0.7*0.33)` 衰减；若 `pending_buy=35`，`long_delta_util=1.17` → `force_ask_obligation=true` 反而压 ask 卖货加空。多仓持多时 `pending_sell`（卖平减仓单）同理被误算成 `short_delta_util`。
- **为什么测试没抓**：现有 `test_inventory_delta_separation` 用例全部传 `tracker=nullptr`（pending=0），唯一带 tracker 的用例是同号顺向场景。
- **优化**（先 shadow 对比再启用）：
  - 单边压力修正：`long_delta_util = max(0, delta + pending_buy*hr)/maxDelta`，`short_delta_util = max(0, -(delta - pending_sell*hr))/maxDelta`；或净投影 `proj = delta + (pending_buy - pending_sell)*hr`；
  - 统一策略输入时间口径说明（skew/block_add/force 各自 realized/projected 写明），`delta` 非 finite 时不要回退成纯手数 `position`，改为保守阻断加仓并告警。

#### （P1）`maxSpreadMult` 上限与 runaway 停报冲突：报价一到 2.7 倍就自己撤单离场（确认缺陷）
- **位置**：`SpreadOptimizer.cpp:251-255, 307-318, 106`。
- **机理**：`computeBaseSpread` 已经把基础宽度封顶到 `base*maxSpreadMult`（3.0 倍）；随后 `result.spread_mult = result.base_spread / base`，一旦 `>= 3.0*0.9 = 2.7` 就置 `pause_quoting=true` → 撤全部 MM 单并停挂（UI `qphase` 仍显示 NORMAL）。高波动顶到 `maxSpreadMult` 时（即便低置信倍数=1）立即停报；低置信 EMA 上升不回均值（`:75-84`）也会长期停在 2.7 以上每拍空撤。而 `ColdStartPolicy` 旁路把 l0 拉到 3 倍宽却绕过这个检查——同一宽度两条路径处理相反。
- **建议**：`maxSpreadMult` 恢复为最大允许报价宽度（低置信放大后也在 `[minMult, maxMult]` 内统一封顶正常报价）；runaway 停报只判断**未 clamp 的原始需求宽度**超过 `base*maxMult*hardRunawayFactor` 或非 finite；并把 `_pause_quoting_codes` 状态暴露到 UI 与 `canQuoteForCode` 的可解释原因中。

#### （P1）保护性加宽被 `maxPriceDeviation` 静默变成撤光报价（确认缺陷）
- **位置**：`FutuQuoter.cpp:248-250, 262-264, 336-340` 对非 force 侧 `qty=0`；线上 `maxPriceDeviation=20` 跳。
- **场景**：EC `baseSpread=9` 在低置信/波动下全宽 ~20 跳，叠 `RiskWiden` ×1.5 与 `LimitPrice L1` ×2 后距 `mid` 超 20 跳 → 非 force 两侧 `qty` 全部清 0，把「拉宽留场」的单全撤掉且无专门停报日志。
- **建议**：非 force 侧超 `maxPriceDeviation` 时向内钳到 `mid ± maxPriceDeviation*tick` 安全边界（bid ceil 向内、ask floor 向内并复检 `bid<ask`）继续报宽价；若坚持宁撤不挂则必须打明确原因日志并写入 UI 可见的 pause 集合。热参 `checkHotLiveHardGates` 加「最大目标宽度 vs `maxPriceDeviation`」交叉校验。

#### （P2）义务层口径、force `level_offset` 与软限耦合（部分有意设计 + 参数耦合，按复核 M4/M5 校准）
1. **义务带宽全宽/半宽 2 倍冲突 + 非 force 不受约束**（`FutuQuoter.cpp:113-116` vs `BilateralQuoteStats.h:211`）：
   - 报价里 `ask_cap = mid + 10t` 是距 mid 半宽 10t（允许全宽 20t）；统计 `checkBilateral` 把同一 `obligation_max_spread_ticks=10` 当全宽上限（`ask-bid ≤ 10t`）。
   - 非 force 时 `ask_cap/bid_floor` 根本不用，义务层价格可任意超带宽，与 `FutuQuoter.h:95-96`「挂在哪=统计到哪」注释矛盾；`is_obligation_*` 只在 force 侧置 true，普通义务层享受不到 limit clamp 分支（注释声称的「义务豁免涨跌停」也不存在，`allow=false` 照样清 0）。
2. **force 后 `level_offset` 外推 1 跳抵消贴中减仓**（P2，复核 M5）：`force_ask_obligation` 撤掉全部 flexible 层后，唯一剩下的义务层 `ask = l0_ask + 1*level_step*tick`，把贴中目标向外推 1 跳。
3. **加仓侧保留满 `baseQty` 的设计与软限/硬顶同值耦合**（P2，复核 M4）：义务层不挂衰减/不接 `block_add` 是有意设计，但当 `force_*` 清掉 flexible 后只剩 10 手义务层继续挂加仓侧，而线上 `contract_max_delta(24) == maxPosition(24)` 且 `takerReduceThreshold=1.0`（`RiskCoordinator.cpp:87-98` `util >= threshold` 即触发，往 `0.8*maxPosition≈19.2` 砍）——**delta 软限与持仓硬顶同值意味着没有纯 maker 被动去库存的缓冲带，一到软限就打对手价 taker 砍仓，被动赚价差易被主动滑点吃掉**。
4. **建议**：
   - 统一 `obligationMaxSpreadTicks` 全宽语义（半宽 `W/2`），义务层价格按「是否处于义务档位」应用带宽约束；
   - force 期间义务减仓侧直接采用 SpreadOptimizer 减仓目标价，不外加后备 `level_offset`；
   - 参数关系上让 `contract_max_delta`（软限）与 `maxPosition`（硬顶）拉开合理缓冲，并让 `takerReduceThreshold` 与二者分层衔接（**线上数值调整须你拍板**）；参数校验对 `maxDelta > maxPosition` 或 `maxDelta == maxPosition` 给出显式风险说明（现有 `UftFutuMmStrategy.cpp:713-724` 仅 warning 不拦截）。

#### （P2）参数边界与非整跳报价潜伏雷（线上当前参数安全）
- `protect_ticks` 小数（热参范围 `[0.5, 10000]`）：`priceProtection=true` 时在 floor/ceil 后引入小数跳偏移且不重新取整，`validatePrice` 不查整跳 → 交易所拒单。线上 `priceProtection=false` 未触发。建议热参加整数约束并在 `validatePrice` 加 `price/tick` 整数校验、最终加 `0 < bid < ask` 自检。
- 静态参数 loader 校验缺口：`qtyDecayFactor` 无 `>=0` 校验（负数放大手数）、`skew_cross_max_ticks` 负数可致 `-clamp_limit` 强制正 skew、`delta_skew_power=0` 使 `signedPow(0,0)=1`、`sticky_threshold<=0` 仅 WARN 导致每拍撤挂 churn、`maxDelta/maxPosition` 倒挂仅 WARN。
- `on_init` `FutuConfigValidator` 失败（`vr.valid=false`）只打 ERROR `strategy may misbehave!` 继续启动（`UftFutuMmStrategy.cpp:734-743`）；热参 `checkHotLiveHardGates`（`FutuHotParamLive.cpp:503-512`）`fullWidth` 只查全局 `base_spread` 漏掉 per-contract `pc.bs` 最小全宽，热参尺码 `base_qty` 上限 100 且 `risk_tier=0`（`FutuHotParamLive.cpp:34-35`）绕开 `allowRiskHotUpdate=false`。

#### （P2）粘性判定、深度门与档位响应（设计权衡与契约瑕疵）
- `checkStickyUpdate` 严格 `>` 配合整跳使 `stickyThreshold=2, improveRetreatRatio=2` 实际触发区间为 bid `Δ≥+5t` 或 `Δ≤-3t`（7 个价位不动）；义务层注释（`FutuQuoter.h:505`）写「不走 sticky 每 tick 刷新」，代码（`FutuQuoter.cpp:406`）实际走 sticky；B1/B2 取 `order_ids[0]` 头部可能命中 pendingCancel 残留（路径 A 已改尾向最新 live 单，B1/B2 未同步）。
- 义务深度门 `sideDepthEnough` 按全侧各档 `lv.qty` 之和 `>= obligation_min_qty` 判断，部分成交后单档残量不补；多档在统一 `best_ask - tick` cap 下可能塌缩到同一价格（`min` 单调性保证不交叉，但阶梯重叠）。

#### （P2/P1 设计缺口）公允价 alpha 与信号源问题（shadow 下也真实影响报价）
1. **TradeFlow 成交流推断失真（P1，当前真实影响公允价）**：
   - `TickTransactionInferer.cpp:347-366` 把 `last_vol`（`total_volume`）晾在一边，用一档盘口量减少量 `bid_depletion/ask_depletion` 当成交量——**纯撤单被当成成交，真实成交若被新挂单回补（盘口量未减）则量算成 0**；双边同减取 `sum` 并压到单一方向。
   - `detectMethod`（`:218-225`）用末盘口价优先匹配切片内最后一笔成交价，方向易倒置（如价格上涨后旧成交价低于新 bid 被判成主动卖流）；`:230-239` `last_price > ask` 两分支不可达死代码；`VOLUME_SURGE` 枚举无 `return` 路径。
   - 置信度（`:312-318`）用双边 `max` 不区分本方向边，对边撤单可给伪方向 0.9 置信度；无消耗兜底 0.3 又能穿透 `>= min_confidence(0.3)`。
   - 该伪流经 `TradeFlowTracker` → `TradeFlowSignalSource`（基础权重 0.25）进 `alpha` 推动 `fair_value`，也进 `trade_toxicity`。
2. **`SignalAggregator` sticky-valid（P1，当前生效）**：`SignalAggregator.h:532-546` 只在源 `result.valid` 时覆盖 `_ctx.ofi/trade_flow/book_imbalance`，而槽位 lambda（`:383-408, 426-429`）读 `_ctx.*.valid` → 源变 invalid 时 `_ctx` 保留旧 `valid=true` 永久有效。OFI 跨 >5s 休市 gap 源头清窗后（`OFISignalSource.h:70-83`）有 2 拍 invalid 空窗，被这里完全抵消；TradeFlow 清淡期 `recent_trades<=3` 失效也被挡住，把休市前/早盘前旧流一直当有效公允价输入。`StrategyCoordinator.cpp:1300` 喂毒性时也不查 `trade_flow.valid`。
3. **TradeFlow 惰性 prune（P2，与上叠加）**：`MarketDataContext.cpp:161-199` 只在有新合格推断进入时才弹 5s 窗口旧记录——清淡期没有新推断时旧记录永不过期；分母 `avg_trade_size` 来自独立 100 条跨时段 `_trade_sizes` 而非当前窗口。`trade_flow.window` 是死键（只存进 `TradeFlowSignalSource::_cfg` 从不读，tracker 窗口硬编码 `5s/100`）。
4. **alpha 归一化与权重框架问题（P2）**：
   - 同源四信号（OFI 0.35 + TradeFlow 0.25 + BookImbalance 0.20 + Momentum 0.15 = 0.95）高度相关且无相关性组上限，Layer 3 一致性 boost 再加权拥挤方向；BookImbalance 取 `simple_imbalance` 原值不过 `threshold` 死区；`book_imbalance.threshold` 只驱动无消费者的 `bid_dominant` 标志。
   - 只对有效子集归一权重（单信号可独占 alpha 100%），且 `consistency` 在有效信号数 ≤1 时默认满分 `1.0`（`SignalAggregator.h:646-665`）——叠加 sticky-valid 后，Momentum/LL 真掉线、陈旧 OFI/Trade 赖着不走时，`confidence = consistency*strength` 反而上升，报价偏移更大且退出低置信保护。
   - `consistency_boost`（`ICWeightTracker.h:546-548`）在多数派占比 `50%~75%`（`consistency<0.5`）时奖励少数派（乘子更高），中性信号也拿反对派 boost（复核 C-11 确认）。
   - 热参把 `ofi_weight` 等调 `0` 会被 `weight_floor=0.05` 抬回 0.05（复核 C-12 确认生效链路）；毒性通道读未乘权重的 `ofi_component` 也不受热参权重影响。
   - p95 归一化截断尾部到 ±1（抹平极端与普通强信号差异），而 LL 不做 p95 且被自身线性均值缩到很小 → LL 名义权重小、实际数值贡献更小一个量级。
5. **时间域与跨小节状态污染（P2）**：
   - 信号内部用 `linearMsOfDay` 比较时间（不含日期）：`TickTransactionInferer.cpp:99` 把午夜当跨日清 5s 窗；OFI/Momentum/Vol/LL 只判 `ts > prev_ts` 无回退守卫，跨午夜产生伪差分（对交易到 01:00/02:30 的品种每天发生；当前 MA 23:00 收盘、EC 无夜盘暂未触发，扩 SHFE 夜盘品种必踩）。
   - `processSectionBreak` 不清 IC 配对缓冲（`_mid_history_for_ic` / `pending_signals`），午休后收益跨休市与午前信号配对；`VolatilitySignalSource.cpp:35-44` gap 分支置 `valid=false` 不清 `_returns` 与 `vol_tier`，`SignalAggregator.h:521` 判 `should_pause` 不看 `valid` → 跨节首拍可能带旧 `EXTREME` tier 假触发 MARKET 停报。
6. **跨合约传导缺口与非 anchor 滞后（P1 设计缺口）**：
   - `fair_value` 只用本合约 mid，无基差定价；唯一传导是 `handleLeadLagPush` 推 anchor mid 给非 anchor 的 `LeadLagSignalSource` 算分量，**不重算非 anchor alpha、不触发非 anchor 重报价或撤单**。anchor 跳价而非 anchor 数秒无 tick 时，非 anchor 旧单原地被打。
   - `LeadLagSignalSource` 参数失真：`window` 不按配置截断（缓冲固定 `RingBuffer<double,64>`，配 50 实际用满后 64 个，`:188-194, 229`）；线性权重使单脉冲首拍只保留 `2/(n+1)`（n=64 时约 3.1%）再拖尾 63 拍；`addLeadContract` 相关系数硬写 1.0 且计算用 `abs`；`scaleFactor=3000` 无 yaml 入口；`maxAgeMs` 默认 3s 与 gap 守卫 5s 错配（anchor 静默 3–5s 内旧窗恢复不重置）；yaml `maxAgeMs:0` 注释写「关闭」而代码实际取 3000ms；`is_cross_term` 写成 `_ll_source != nullptr`（`SignalAggregator.h:593`）使所有开 LL 的合约都吃 cross-term regime 系数。
7. **波动率参数与 `hedge_ratio`  placebo（P2）**：
   - `elevatedThreshold`/`should_widen` 零消费，真正拉宽靠 `vol_percentile` 而 `vol_percentile = min(100, vol/vol_extreme*85)` 是线性比值不是百分位，且喂给 `MarketRegime` 按 `<20/60/80` 分位数解释；`vol_extreme` 既当停报线又当加价分母，调它会同时反向改变拉宽幅度；收益按拍差分未按 `Δt` 时间归一。
   - `CorrelationManager` 所有关系装配为默认 `CROSS_TERM`（`FutuModuleAssembler.cpp:270`）→ `getHedgeRatio` 恒返回 `1.0`，`hedge_ratio` 收敛恒为 1（同品种跨期合理，但跨品种 delta 相加口径失效）；`windowSize/minCorrelation` 死键白耗每拍 O(256) 统计 CPU。若未来开跨品种：`1/beta_lex` 倒数不等于反向 OLS 斜率；`smoothUpdateHedgeRatio` 不置 `_agg_dirty`（`FutuPortfolio.cpp:527`）且非 EMA 是 ±20% 截断直赋；`total_delta_skew != 0.0` 哨兵把合法 0 值当未注入回退。
8. **配置 fail-open 与旧 schema 雷（P1 条件触发）**：
   - `FutuModuleAssembler.cpp:112` 忽略 `_coordinator->loadConfig(coord_cfg_path)` 返回值；文件缺失时回编译默认 `SignalAggregatorConfig`（信号 `use_*` 全 false → `alpha.valid` 恒 false）→ 按 `lowConfidenceSpreadFactor` 大小分别落入**永久 `pause_quoting` 全停（`qphase` 仍 NORMAL）**或**永久 ColdStart 3 倍宽裸奔**。
   - `config_demo_prod.yaml:238-239` 引用 `src/config/` 下不存在的 `./coordinator_ec.yaml` 与 `./spread_arbitrage_ec.yaml`；`dist/WtRunnerFutu/coordinator.yaml` 等旧模板仍是扁平 `useOfi:` 键，新 `SignalAggregatorConfig::fromVariant` 只认 `signals:` + `model.weights`（线上 `coordinator_ec/ma.yaml` 是新 schema 所以正常）。建议 `loadConfig` 失败 fail-closed、检测旧扁平键直接拒启。

#### 定价优化建议汇总（按优先级）
1. **立即（策略内小改）**：修 `projected` delta 符号；`SignalAggregator` 槽位与拷贝同步源 `valid`；TradeFlow 每拍按时间 prune；`Vol` gap 清 `vol_tier`/`_returns` 且 `should_pause` 加 `valid`；`loadConfig` 返回值 fail-closed。
2. **第一梯队公式重构（先 shadow 后切换）**：
   - `maxSpreadMult` 上限与 runaway 熔断解耦（未 clamp 需求超硬顶才停），统一低置信/ColdStart 加宽单一属主消除 `3×base → 1.1×base` 悬崖；
   - `maxPriceDeviation` 非 force 超差向内钳边界而非清 `qty=0`；义务全宽口径统一、force 减仓侧不外加 `level_offset`；热参加宽度×偏离度、per-合约最小宽度、尺码/软限比交叉硬门；`level_qty_multiplier` 热参上界收紧至 1.0（或明确多层结构语义）。
   - TradeFlow 推断成交量以 `totalvolume` 差分为硬上界（无成交量增量不算成交），盘口变化仅辅助方向、置信度取同侧消耗；推断与显式 `on_transaction` 通道加模式互斥防回测双计（当前实盘未订阅逐笔无双计，回测若推逐笔且代码未禁则双计）。
3. **信号模型与跨合约传导（A/B 灰度）**：统一信号时间戳为 `replayMsFromTick` 连续时间 + 全源回退守卫与休市 IC reset；修 `consistency_boost`（保证多数派乘子 ≥ 少数派且中性信号恒 1）、`w_base<=0` 不抬 floor、单源 `consistency≤0.5`、相关信号组权重上限；实现 anchor 跳价超阈值即时撤/改非 anchor 逆向侧（先撤不盲挂）+ LeadLag 按 `window` 截断与短半衰期衰减；明确 `CorrelationManager` 只服务同品种跨期或修正跨品种 beta/缓存。

---

## 四、模块 2：风控逻辑（含 Closeout、HALT/恢复、账户边界）

### 4.1 风控分层与优点
- **事前**：策略壳 `_cb_mtx` 串行 + closeout/section break/`preCheck`（时段、竞价、盘口有限性、tick_size）+ `RiskVerdict`（zombie、side_pause、`pending_drain`、`|position|>maxPosition` halt_quoting）+ 报价链 `LimitPricePolicy` + `Quoter` 硬防穿。
- **事中**：组合 delta 软限只告警不硬停；`maxPosition` 硬闸 position 口径；日亏（仅 `!hasInvalidCloseBasis` 时数值判定）与 gross exposure 闸；delta rate 与 `ORDER_RATE`（3s 持续才进 `ERROR(origin=ORDER_RATE)`）已与拒单 `ERROR` 解耦；`SideFillBreaker` 合约级手数熔断；B+ 撤单 pending 保守计入全源敞口。
- **事后**：HALT 分 IRREVERSIBLE / REVERSIBLE；`canRecover` 四闸（冷却、预算、敞口/持仓/亏损恢复阈值、arb 止损外部门）+ `RiskResume::apply` 先 RM 后 TS 防半恢复；closeout 有 tick + 200ms 墙钟 timer（`try_lock(_cb_mtx)`）双入口。

**突出优点**（复核确认）：
1. **强平与减仓纯退出化**：`RiskLiquidator`、taker、`Closeout` 默认逐合约路径全部经 `OrderRouter::submitExitLong/Short` → `stra_exit_*`（纯平仓 offset，不进 `AT_Open`），`clampReduceQty`+`floor` 截到本地持仓，无有效 localid 返回 0 不谎报。
2. **H1c 日亏锚保护链完整**：持仓恢复窗口强制 `hasInvalidCloseBasis=true`；锚无效时镜像 `daily_pnl` 只展示不数值熔断，IRREVERSIBLE 降级 REVERSIBLE，ARB EMERGENCY 同样查锚降级；一-5 `seedDayAnchor` 在 `markToMarket` 前播种已上线；**全程无 `pre_settle` 顶替**。
3. **拒单处理严守红线**：只用 `bSuccess`、有界拒单 localid FIFO（4096）与 `WTSCancelRejectType` 枚举，不解析文本；死单资源清理前移（先清槽与 inflight 再判是否计 MM 错误），`RISK_HALTED` 与 closeout 单不污染 MM `_order_error_count`（非同步回放路径下）。
4. **热参快照启动门禁与审计**：`allow_risk=false` 下含 `risk_tier` 覆盖的快照在刷组件前整批拒绝；`.bak` 候选与硬交叉门齐全；`RiskResume::apply` 原子顺序纠偏；`HaltReasons` 已实例化为 per-strategy（不再进程级 static 串扰）。

### 4.2 风控核心缺点与建议

#### （P0）Closeout / 强平 / taker 的「平今平昨」三层断链（复核确认，策略层可根治）
- **第 1 层（线上实证）**：`CloseoutExecutor.cpp:883` 与 `RiskLiquidator.h:35`（`riskIsCoverTodayCommodity`，被 `RiskCoordinator.cpp:115` taker 共用）以两段码 `c.code` 调 `ctx->stra_get_comminfo`。
  - `UftStraContext.cpp:1280` → `WtUftEngine.cpp:111` → `CodeHelper.hpp:623-627`：两段码第二段无 `.`，`_product` 被赋为 `"MA701"`/`"ec2701"`（应为品种码 `"MA"`/`"ec"`）→ `_base_data_mgr->getCommodity` 返回 **NULL**。
  - 装配层 `FutuModuleAssembler.cpp:1067` 已正确使用 `fullCodeToStdCode(ci.code)` 三段码，这三处漏了。线上 12-25 22:58 日志打出 `commInfo unavailable (mock/null) -> isToday=false (WOT_CLOSE)` 即为铁证。
  - 结果：`cover_today_comm` 恒 false → `is_today` 恒 false（`TraderAdapter.cpp:1900,1930` 设 `WOT_CLOSE` → `TraderEsunny.cpp:1199-1200` 转 `DSTAR_API_OFFSET_CLOSE`），`CloseoutExecutor` 里两处 `if (task.cover_today_comm)` 游标翻转（`:417, :972`）**永不执行**。
- **第 2 层（游标状态机）**：`cover_today_prefer` 初始 false（`CloseoutExecutor.h:125`）；`start()` 内 `_tasks.clear()` 重建任务洗回 false（`CloseoutExecutor.cpp:81`）；异步拒单/终态释放函数 `notifyOrderTerminal(..., isCancelOrReject=true)`（`CloseoutExecutor.cpp:530-540`）只释放单子设 200ms 静止窗，**不翻转游标也不累加失败计数**。
  - 非 halt 时若每轮拒单触发 `markCloseoutFailed` → `CloseoutOrchestrator.cpp:136-142` 重试先 `executor->reset()` → 游标又洗回 false 反复耗 `maxRetries` 直到 `FAILED_FINAL`；
  - halt 时 `CloseoutOrchestrator.cpp:717` `self_canceled = ... || isTradingHalted()` 使拒单不触发 `markCloseoutFailed` → inflight 释放后每 ~200ms 继续以同一 `is_today=false` 发单无限循环，永不进 FAILED。
- **第 3 层（不拆今昨桶）**：三处平仓均对整批 `qty` 传单一 `is_today`。昨 3 今 7 共 10 手需平 10 时，无论平昨（10>3）还是平今（10>7）都整笔被拒，永远不收敛。
- **边界说明**：`isToday` 注释为 SHFE/INE 专用（`IUftStraCtx.h:148,158`），CZCE（MA）无平今/平昨之分所以 MA 夜盘 508ms 正常平光；风险集中在 **INE（EC）与未来 SHFE 扩所**——特别是前一日 14:58 平光昨仓后次日新开的今仓，若 `WOT_CLOSE` 在柜台按平昨规则处理不足则平不掉。12-21/12-22 日志中的数十笔 `20031` 持仓不足平亦提示该风险非纯理论。
- **优化建议（纯 `WtFutuCore` 内，不解析错误码，不碰持仓匹配）**：
  1. 装配 `loadContractInfos` 时用三段码查出 `commInfo->getCoverMode()` 缓存到 `ContractInfo`（热路径不再每次查询），或三处统一 `fullCodeToStdCode(code)` 后查询；
  2. 策略本地维护每合约今仓/昨仓估算桶（BOD 为昨仓，按 `onTradeFill` 的 `isOpen`/`is_buy` 方向增减今/昨桶——纯本地提示用，不改持仓真相）；
  3. 抽共用纯函数 `CloseBucketPlanner(qty, today_est, yd_est, cover_today)` 输出两批 `{isToday=true qty, isToday=false qty}` 纯平仓指令，供 `CloseoutExecutor`、`RiskLiquidator`、`checkTakerReduce` 共用；
  4. 修正 `self_canceled` 判定：去掉笼统的 `|| isTradingHalted()`，只认本方真实主动撤标记（`router_pending_cancel` / `self_cancelled_by_executor` 集合），让平仓拒单进入正常的失败退避与预算管理而不是静默循环。

#### （P0）Arb 异步队列在 HALT / 非交易时段 / 过期后仍发单（线上 EC 正在开启）
- **证据链**（复核逐行核实）：
  - `arb/AsyncArbitrageExecutor.cpp:131-158` `processPendingOrders` 弹出全部 `_order_queue` 直接回调，不查 `enabled`；`setEnabled(false)`（`AsyncArbitrageExecutor.h:216`）只写布尔不清理 `_order_queue`。
  - `arb/ArbExecutionBridge.cpp:115` 起回调全文 **0 处**引用 `isTradingHalted` / 交易时段函数 / 信号年龄。
  - 外层 `UftFutuMmStrategy.cpp:1437-1440` 调 `_arb_bridge.onTick` 只查 `!_startup_aborted && use_spread_arbitrage && phase != CLOSEOUT && !isSectionBreakActive`——HALT 只改 `qphase=RISK_HALTED` 而 `phase` 仍是 `QUOTING`；`preCheck` 非交易时段早退也不拦截这第 6 步。
- **线上暴露**：线上 `coordinator_ec.yaml` `useSpreadArbitrage: true, useAsyncArbThread: true`，`spread_arbitrage_ec.yaml` `spread_arbitrage.enabled: true`（pair `INE.ec2701`/`INE.ec2612`，`maxPosition=3`）。MA 对应开关均 `false` 不受影响。
- **后果**：HALT（含 IRREVERSIBLE 强平）期间已入队/新产生的 arb 单仍可发出；closeout/break 积压的陈旧信号可跨小时在恢复后集中按旧价打出；非交易时段发出 GFD arb 单进入预委托。同时线上 EC arb 与 MM **共用持仓/delta/PnL**，arb 成交还会触发 MM 的 `SideFillBreaker`、retreat 与 `requoteAfterFill`（见模块 5 的非 MM 混入），`SpreadRiskManager` 的 `portfolioStopLoss` 恢复外部门与组合日亏相互耦合（12-25 有 205 条 `[ARB_RISK]` 相关性告警）。
- **建议**：disable/HALT 时清空 `_order_queue` 并释放 `in_flight`；`processPendingOrders` 内查 `_config.enabled`；回调入口加 `isTradingHalted()/isCloseoutActiveForMmPause()`、`isOrderSubmissionAllowed` 时段门与信号最大年龄（如 500–1000ms 可配 `arbSignalMaxAgeMs`）三道硬门，丢弃时调 `onArbSignalDropped` 释放 in_flight；外层 `_arb_bridge.onTick` 增加 `qphase`/`canQuote` 与交易时段判断，delta rate halt 同步停 arb executor。业务上建议你明确 EC 当前是否继续让套利与做市同跑。

#### （P1）线上日亏保护实况、跨日刷新与重启日亏基准失真
1. **线上 `preclose=0` 运行事实**：两策略实时快照均为 `preclose=0, close_basis_ok=false, daily_pnl_basis="mirror"`，`maxDailyLoss=-50000` 的数值强平按你的禁 `pre_settle` 裁定处于**抑制状态**（当前真正兜底仓位的是 `maxPosition=24`、taker、5 手熔断）。这符合你的安全裁定，但必须在运维认知与 UI 文案上明确「数值日亏强平当前未生效」。
2. **全组合一票否决粒度**（`FutuPortfolio.cpp:454-461`）：任一合约（含 0 仓或非活跃腿）`preclose<=0` 即抑制整个组合数值日亏强平——未来真行情源下冷门腿也会拖垮主合约日亏保护。
3. **跨交易日不刷新（P1 框架限制+策略兜底缺失）**：`WtUftTicker` 只在启动时调一次 `on_session_begin`（`src/WtUftCore/WtUftTicker.cpp:154-157`），跨午夜不调；`preclose` 只在 `<=0` 时缓存（`FutuPortfolio.cpp:155-156`），`resetDailyPnl/resetDaily` 生产只在 `onSessionBegin` 调。若 cron 重启失败/节假日连续运行跨日，`cs.preclose` 仍是首启动日昨收、`pos_bod/day_cashflow` 跨日累积却判 `anchor_valid=true`。策略层应在 `on_tick` 做 `tdate` 变化检测兜底日切。
4. **盘中重启 `pos_bod` 与 `day_cashflow` 恒等式不闭合却标 `anchor_valid=true`**（台账 `AGENTS.md:7504` 已列为待裁定项，当前额外放大风险）：
   - `reanchorPosBodAfterSync`（`FutuPortfolio.cpp:277-284`）把重启时持仓写为 `pos_bod`、`day_cashflow` 不恢复（新进程为 0），公式 `(position*last - pos_bod*preclose)*mult + day_cashflow`（`:199`）此时混入了错误的昨收乘数基准，但照样置 `close_basis_anchor_valid = true`。
   - 若未来 `preclose` 有效，一旦开盘跳价或早盘往返归零再重启，失真 `daily_pnl` 会直接驱动 `DAILY_LOSS` IRREVERSIBLE 强平或掩盖真亏。
   - **建议（严守红线）**：① 若暂不批准 BOD/现金流小账本持久化，盘中重启的非完整恒等式**不得标 `close_basis_anchor_valid=true`**（继续走锚不完整不强平+告警）；② 若批准在 `stateDir` 持久化纯策略指标 `{tdate, pos_bod_per_code, day_cashflow_per_code}`（不碰 `position.membin`、不查柜台、不静默封顶），同 `tdate` 重启恢复完整恒等式，停机窗口持仓对不上则保守标 `anchor_valid=false`；③ `preclose` 若需持久化缓存，必须明确它只是「本交易日前收盘价」的断线续用且以首拍 `tick->preclose()` 交叉校验，**绝不引入 `pre_settle`**；④ `onSessionBegin` 加同 `tdate` 幂等守卫（防重复回调清 `day_cashflow`）。

#### （P1）锁板/单边盘口早退不撤存量 + `_price_stale` 双停摆（复核确认）
- `StrategyCoordinator.cpp:1165-1180`：`bid_px<=0 || ask_px<=0` 时 `preCheck` return false，跳过 `_portfolio->onTick` 盯市、`checkRisk`、`LimitPricePolicy` 与 Quoter，存量 GFD 留在板价队列；`top_mid=0` 使 STALE 也跳过（`:769-771, 1813-1816`）。
- `on_tick` 入口无条件刷 `_last_tick_wall_ms`，而 `_price_stale` 只在双边有效 `mid>0` 时清（`UftFutuMmStrategy.cpp:1121-1132`）；`handleCoordinatorTick` 在 `_price_stale` 时早退（`:1267`），timer 又因 `_last_tick_wall_ms` 很新判 `tick_silent=false` 不跑 closeout timer → **持续单边 tick 下 closeout、撤单维护与持续强平驱动全停摆**。
- **建议**：把触板/单边防御性 `quoter->cancelAll` 前移到 `preCheck` return 前（B+ 幂等去重）；数据清洗后继续更新 `preclose`、有效 last_price 与关键硬风控；timer 介入依据改为「上次 closeout/维护实际推进时间」。

#### （P1）`maxPosition` 收敛与参数几何（复核确认）
- `maxPosition` 硬闸触发后 `halt_quoting` 在 Quoter 里撤双边，但**只在下一拍本合约 `processQuoting` 发生**：`requoteAfterFill` 查到 `decision.risk.halt_quoting` 只 `return false` 不撤存量（`StrategyCoordinator.cpp:2129-2131`），`onOrder` post-submit 补撤只看 `_allow_bid/_allow_ask` 不看 `halt_quoting`（`FutuQuoter.cpp:897-900`）——成交触硬顶后若本合约无新 tick，加仓侧存量单继续留场。
- taker 触发条件 `|position|/max_position >= taker_reduce_threshold`（线上 1.0 即 `|pos|=24` 触发），向 `target = max_position * taker_reduce_target_util`（0.8）砍仓，发 FAK（`flag=1`）；但只要本地拿到 localid 就写满 `taker_reduce_cooldown_ms`（线上 30s）冷却（`RiskCoordinator.cpp:122-142`），不看实际成交/后续拒单，也不扣已有 RISK_REDUCE 在途剩余量；时钟用 tick 时间（`now_ms >= ts0` 有下界保护但静默期冻结）。
- **建议**：成交回报内发现 `halt_quoting` 立即 `cancelAll`；taker 按在途与真实成交驱动冷却（0 成交/拒单 200–500ms 短冷却重试并提升激进度，在途期间按 `leftQty` 扣差额），实盘冷却计时用 `steadyNowMs`；软限 `contract_max_delta` 与硬顶 `maxPosition` 配置拉开缓冲带（参数数值须你拍板）。

#### （P1）Closeout 逐合约模式卡死 `EXECUTING` 且无 `FAILED_FINAL`（复核确认）
- **位置与机理**：
  - `CloseoutExecutor.cpp:628-631` 逐合约模式直接 `handlePerContractExecuting` 后 return，legacy `urgency/selectTier/updateRoundFill` 不执行；`_consecutive_zero_fills` 只在 5s inflight 超时（`:421`）自增、在 `abs_sum` 减小时清零（`:824`）——FAK 零成交撤余在 200ms 内释放走 `notifyOrderTerminal`（`:530-540`），不增 `_consecutive_zero_fills` → **`chase_ticks`（`:904`）恒 0，价格永远钉在裸对手价**，每 ~200ms 一轮同价 FAK；
  - `task.retry_count` 在 `:415`（超时）和 `:970`（本地无效返回）自增，但**无任何上限判断**，逐合约路径不会因无进展调 `failExecutor` → 永久停留 `EXECUTING`；
  - 所有 `CLOSEOUT_FAILED_FINAL` 出口都要求 RM 状态为 `FAILED`（`FutuRiskMonitor.h:578` `isCloseoutFailedFinal`、`CloseoutOrchestrator.cpp:781`），`EXECUTING` 永不满足；跨节 `processTriggerImpl` 对 `TRIGGERED/DRAINING/ASSESSING/EXECUTING/RETRYING` 一律 `return true`（`:148-153`）继续停 MM 报价，跨节善后只覆盖 `FAILED`（`:117-146`）和 `COMPLETED`（`:155`）；
  - 唯一能把非终态转失败的 `finalizeAtSessionEnd` 依赖 `on_session_end`，生产框架不触发（已知限制）；
  - 滑点保护顺序：`computeProtectedExitPrice` 中 `ref` 在盘口偏离 `last_price>5%` 时回退陈旧 `last_price`，随后 `ref ± max_slip_ticks*tick` 上限可能压不过当前 `ask1`（买）/下限高于 `bid1`（卖），导致 FAK 必然零成交空转。
- **建议**：按零成交轮次递增 `chase_ticks` 并在时限压力下分阶段放宽；增加 `closeout_no_progress_timeout_ms`（如 20–30s 目标未下降）转 `FAILED` 走有界预算重试；**把「收盘后残仓未平告警」与 `state==FAILED` 解耦**——凡非 IDLE/COMPLETED 且过收盘交易时段仍 `total_abs_diff>=1` 即置 `closeout_unresolved_final` 并每 session 一次外送 `CLOSEOUT_FAILED_FINAL` + UI 红标（`isCloseoutFailedFinal()` 同时识别）；跨节对 `EXECUTING` 也做有界预算重置与残仓不清不盲目恢复 MM。

#### （P1/P2）HALT 恢复、人工恢复入口与强平粘滞
- **`clearIrreversible()` 无生产入口**：全仓生产 0 调用（UI/CLI/热参均无），日志却提示调用它；且该函数本身不清 RM 方向锁、不同步 TS `qphase`、不 reset `riskWiden`、不清 `_pending_force_flat`（持仓未归零继续每 500ms 强平）。当前线上解除 IRREVERSIBLE 只能重启进程。
- **恢复路径绕过预算**：`onChannelReady`（`FutuRuntimeOps.cpp:600-607`）`violations.empty()` 时直接 `RiskResume::apply` 绕过 `canRecover` 冷却/`maxRecoveryCount`/PnL 恢复门；持仓 breach 只处理第一个（`break`）；`canRecover` 持仓门 `position_breach_pause_threshold=1.2` 允许 1.2×maxPosition 通过随后解全部方向锁。EXPOSURE BREACH 用净 `delta` 正负定方向标签但执行却是 `RISK_HALTED` 双边全停（名义单向实际全停）。
- **`exitToQuoting` 覆盖 `ERROR`**：`TradingState.h:142-152` 直接 `qphase.store(NORMAL)`（不清 `_error_origin`），closeout 跨节恢复只查 `!isTradingHalted()`（`CloseoutOrchestrator.cpp:248,273,318`），可抹掉进行中的 `ERROR` 退避并残留 `_quoting_paused_since` 脏值。
- **IRREVERSIBLE 升级重发与在途扣减**：HALT 边沿先撤 `RISK_REDUCE` 再立即强平，`_forceFlatPass` 用 `getActiveOrders`（`OrderRouter.cpp:661` 排除 pending_cancel）扣 `reserved` 且 Router `qty` 不随成交减少 → 撤单飞行期重复按全量发平仓（纯平仓不反向开仓但易超额被拒）；`_pending_force_flat` 一旦置位仅全组合持仓归零才清；`RiskLiquidator` 发单不计 RM 速率且 `RISK_REDUCE` Router 限速为 0。
- **Delta rate 小瑕疵**：`FutuRiskMonitor.cpp:1082` `now - _delta_rate_breach_time` 无 `now>=` 保护（时间回退无符号下溢提前清冷却）；`_delta_snapshots` 无内部锁仅靠 `_cb_mtx`（`resetDaily` 却在 `_halt_domain_lock` 下清，锁契约不一）。
- **建议**：补受控人工恢复命令（UiBridge writer 域或受控 CLI，带确认与审计，`_cb_mtx` 内先取消 `_pending_force_flat` 再走完整 `RiskResume` 序列且保留仍在退避的 `ERROR`）；统一 `onChannelReady` 走 `canRecover`（只豁免 channel-lost 自身触发源）；`exitToQuoting` 只切 `phase` 不强行改非风险 `qphase`；`_forceFlatPass` 在途扣减含 grace 内 pending_cancel 剩余量；`canRecover` 持仓门对齐 `maxPosition`。

#### （P2）多策略/多进程共享资金账户盲区（结合拆交易所方向）
- 策略级持仓/delta/日亏/敞口按本地账本算（符合裁定），但保证金、可用资金与物理可平今昨量是账户共享——本地风控绿灯不代表账户资金充足（12-25 `20018` 就是实证）。
- 按交易所拆多进程后：① 每进程独立 `TraderAdapter` 平仓冻结，跨进程重复占用可平量风险上升；② 各进程若照抄 `maxDailyLoss/maxExposure` 会放大账户总预算 N 倍；③ `makeLocalOrderID`（`TraderAdapter.cpp:45-55`）种子为「年内秒 × 50」、usertag 前缀 `"wtp." + channel id` 跨进程固定——多进程若配相同 `trader id` 并同时启动会产生完全相同的 localid/usertag；跨重启若前序平均发单 >50 个 localid/秒且留有交易所旧挂单，号段重叠可让新进程注册同号导致 `_orders[L]` 覆盖、`ORPHAN FILL` 检测失效、旧单回调误清新槽。
- **建议**：拆进程必须**每进程唯一 `trader id`** + 启动间隔 ≥1s + 按账户预算显式分配各进程风险子份额 + 重启前清场 SOP；账户级总保证金率与总持仓只做外部汇总只读监控告警，不推翻本地账本隔离。

#### 风控其它 P3 边界（已校准）
- `_day_closeout_done` 跨日清理绑 `isDaySessionStartWindow`（`09:00–09:14`，`CloseoutOrchestrator.cpp:55`），夜间复位保留该标志；理论上需特定 `nightMinutesBefore=0` 且全策略合约在 09:00–09:14 无一次 `processTriggerImpl` 才会漏清导致次日白盘 suppress（`hour==9&&min<15` 窗口外再不清）。主力合约 09:00 必有 tick，实际概率极低（**P3**，建议顺手改为按 `tdate` 变化即清，消除窄窗依赖）。

---

## 五、模块 3：报单、撤单与订单状态机逻辑

### 5.1 订单管理优点（复核确认）
1. **B+ 槽位状态机主干扎实**：`tryMarkPendingCancel` 原子夺撤单权；撤单后 id 保留在 `level.order_ids` 直到 `onOrder(isCanceled || leftQty==0)`，槽非空不挂新单；`PendingCancel` 与 `IS_ZOMBIE` 计入全源 pending；`0`/`UINT_MAX` 与重复 id 防登记；`reconcileSlotsWithTracker` 处理全成 `untrack` 后 slot 残留收敛。
2. **`OrderRouter` 撤单守护是正确范本**：`escalateStaleCancels` 严格区分 `ok`——`false` 不增 `cancel_retries`、不刷时间、500ms 短退避，超 `max_retries` 后 ≥10s 持续守护不放弃（`OrderRouter.cpp:486-564`）。
3. **实盘跨策略撤单安全**：`UftStraContext::stra_cancel_all`（`UftStraContext.cpp:1194-1218`）只遍历本 ctx `_order_codes` 逐 id `cancel`，**不会误撤同账户 CTA 或其他策略的单**；策略侧 `resolveOrderCodeForCancelAll` 传下单原码不传空串。
4. **拒单识别不碰文本、清理幂等**：拒单 FIFO 双集合识别伴生伪撤避免重复补挂与误撤 arb 对腿；`onEntrust(false)` 先清所有资源再判是否计 MM 错误；`_is_backtest` 由宿主 RTTI 校准、回测热参目录 `_bt` 隔离、回放时钟注入、回测无墙钟 timer。
5. **在线实证**：12-25 撤单重试 `retry#1` 776 次、`retry#2` 18 次、`retry#3` 0 次、`ZOMBIE` 0 次，B+ 对慢 ack 恢复有效。

### 5.2 核心缺点与建议

#### （P0）D-01：`stra_*` 返回前同步孤儿回放早于策略四个账本登记（复核确认）
- **机制链**：
  - `UftStraContext::stra_buy`（`UftStraContext.cpp:1225-1228`）：先 `_trader->buy` 发完所有子单，再逐个 `registerOrder`；`registerOrder`（`:1150-1184`）在锁内换出 `_pending_orphans[localid]`，**锁外在当前线程同步循环调用自身 `on_trade/on_order/on_entrust`**。
  - `UftStraContext` 入孤儿门只查 ctx `_order_ids`（不含策略 `_cb_mtx`）——因此多子单循环发送期间，Td 线程到达的子单回报可先入孤儿队列，随后由发单线程在 `registerOrder` 里回放；`registerOrder` 重入策略回调时，同线程 `std::recursive_mutex _cb_mtx` 直接递归获得，**不被外层锁住**。
  - 框架正式支持此路径：`TraderAdapter.cpp:762-801` 用 `tl_inserting_lid/tl_insert_saw_event` 使同步回报后 `ret<0` 仍返回真实 localid 供回放；`src/TestUnits/test_cancel_reject_contract_uft.cpp:1318-1363` 明确测试「`orderInsert` 内同步 `onRspEntrust` 拒单/`onPushTrade` 成交后返回 `-2`，策略经 `registerOrder` 回放收到」。
  - 策略侧登记全部在 `stra_*` 返回之后：Quoter `registerPlacedOrderUnlocked`（`FutuQuoter.cpp:437-440`）、Router `recordActiveOrder`（`OrderRouter.cpp:101-115`）、Arb tag/track（`ArbExecutionBridge.cpp:264-278`）、Closeout `_tracked_orders`（`CloseoutExecutor.cpp:935-955`）。
- **三种确定性后果**（复核逐行核实）：
  1. **拒单回放后死单复活占槽/假 zombie**：回放 `on_entrust(false)` 时 `is_closeout_order` 因 Router/Executor 无记录而算成 false（`FutuRuntimeOps.cpp:895-897`）→ closeout 拒单被计入 MM `_order_error_count`；清理因各表无 id 全空转；`finalizeOrder` 空转。随后外层把已拒死的 `L` 写入 `level.order_ids` 和 tracker——它在 tracker 中存在，`reconcileSlotsWithTracker`（只清 tracker-miss）**永远不清**；后续若无新的 `on_order`（尤其 `on_entrust(false)` 独立路径 `withOrder=false` 时），只能等 10s STALE 重撤 → `cancel` false → 按 D-03 烧重试 → **假 ZOMBIE 停合约闩锁**。Router 路径死单则残留 `_active_orders` 卡 closeout DRAIN。
  2. **部分成交回放 + 后登记**：已成交手数进了 `_portfolio.position`（引擎 `local_net` 镜像），但 `recordOrderFill` 因 tracker 无此单返回 false，外层随后按整层量登记 `order.qty` → 已成交部分同时计入持仓与 `pending_all`（双计）。
  3. **同线程嵌套补挂双挂同一空槽**：外层刚要填 `bid_level.order_ids` 调 `stra_buy`，回放 `on_trade` 进 `processTradeFill`（`quoter->isMyOrder(L)` 为 false 使 `scout_filled` 保持 false）→ 在 `:226` 调 `requoteAfterFill` → 查该空档 `order_ids` 仍为空、深度不足且门控通过 → 嵌套 `refreshQuotes` 发出 `L2` 并登记入槽；返回外层后外层又把 `L1` 登记进同一槽 → **`order_ids` 同时含 `L2, L1` 两笔活单**。
- **回测为何测不出**：`UftMocker` 拒单与成交回报都经 `postTask` 延后到 `placeOrder` 返回并 track 之后（`UftMocker.cpp:573-581, 70-114`）——设计上避开了回放窗口。
- **修复方案（纯 `src/WtFutuCore/`，不拆 `_cb_mtx`，不碰 `is_my_order`）**：
  - 策略壳所有回调入口 RAII 维护 `_cb_dispatch_depth`：进入时若 `depth>0`（同线程重入），把完整事件参数 + **入队时刻即时快照**（`ctx->stra_get_local_position(code)`、close/pos profit、事件时间）压入 `_deferred_cb_queue` 后直接返回；
  - 最外层回调 RAII 出口（`depth` 归 0，此时 `stra_*` 已返回、Quoter/Router/tracker/tag/closeout 台账均已登记完，且不在 Quoter/Router 内层锁内）统一排空 `_deferred_cb_queue`（设单轮步数预算如 1024 防自激无限循环）；
  - 排空时使用事件携带的持仓快照做 `setShadowFromEngine`/漂移核对（**绝不在批量排空时重读最终 `local_net`**，否则逐笔回放都会和最终净仓比对而误置 `shadow_stale`）；
  - 再加有界终态 localid 墓碑集合兜底：`registerPlacedOrderUnlocked`/`recordActiveOrder` 登记时若发现该 id 刚在终态集合里，立即走终态清理不留 ghost active。
  - 同步更新过时注释 `OrderApiGuard.h:16`（「`stra_*` 同步回执不进策略回调」已不成立）。

#### （P1）D-02 多子单整手数重复登记 + `totalQty` 闲置（复核确认）
- `stra_buy/sell` 按账户级开平规则与最大单笔限价量拆成 N 个子单（如请求 10 拆平昨 3 + 平今 2 + 开多 5），`OrderIDs` 只给 localid；Quoter（`FutuQuoter.cpp:437-440`）、Router（`OrderRouter.cpp:112,168`）、ArbBridge（`ArbExecutionBridge.cpp:271-277`）给每个子 id 都登记整笔父 `qty`。`on_order` 回调带来的 `totalQty` 在 `FutuRuntimeOps::onOrderEvent`（`:1044` 声明后全文未引用）被丢弃。
- 后果：首 ack 前 `_pending_buy_all` 和 `level.qty` 虚增 N 倍（10 手拆 2 子单先记 20），引发假 `pending_drain`、假深度满足跳过补挂、虚高 delta util；`original_qty` 永不校准使子单永远无法由 `on_trade` 的 `recordOrderFill`（`filled_qty >= original_qty`）判全成；回测 mocker 不发首帧 `UnTrd on_order`，非成交子单全程保持虚高 `qty` 导致回测档深与 live 系统性不同；Router `ActiveOrderInfo.qty` 终生不更新使 `_forceFlatPass` 在途预留失真。
- **修复**：
  - 登记时按子单数整数分摊父 `qty`（保证 `Σ初始 qty == 父 qty`），标记 `qty_confirmed=false`（未收首帧 `on_order` 前只作槽位门禁与撤单对象，不计入「已确认有效报价深度」）；
  - `onOrderEvent` 把 `totalQty` 传给 tracker 新方法校准 `original_qty = totalQty` 并用 `leftQty` 差值更新 `qty` 与 `_pending_*_all`；
  - Router 对所有 source 在 `leftQty>0` 的非撤回报中同步更新 `info.qty = leftQty`。

#### （P1）MM 撤单重试烧 `ok=false`、时钟域混用、zombie 跨源误撤、撤拒死循环
1. **MM 重试 `ok=false` 烧预算**（复核确认）：`UnifiedOrderTracker.cpp:431-437` 在产动作前 `cancel_retry_count++` 并刷 `cancel_time`，`StrategyCoordinator.cpp:1955` 发送时丢 `stra_cancel` 返回值——本地拒撤 3 次全没发出也会升 ZOMBIE（对比 `OrderRouter.cpp:539-546` 已正确 `!ok` 不烧次数）。
   - **修复**：`checkAutoCancel` 只出候选不先自增，发送后回写 `noteCancelAttemptResult(id, ok, steady_now)`：`ok=true` 才增成功重试计数，`false` 设 300–500ms 短退避且不刷长指数计时；loader 对 `cancelRetryIntervalMs=0` 明确拒绝或保证 zombie/alive 集合维护不被跳过（`:403`）。
2. **时钟域混用与 Router 静默冻结**（复核确认）：
   - `UftFutuMmStrategy.cpp:1407` 实盘也无条件 `setNowMs(_exchange_time_ms)`，`OrderRouter::clockNowMsLocked`（`OrderRouter.cpp:61-65`）与 `escalateStaleCancels`（`:492` `effectiveNow = _now_ms>0 ? _now_ms : now_ms`）无视外部传入推进时钟恒用冻结的 `_now_ms` → **tick 静默/休市期 Router 的撤单超时重试、10s 守护、2s 宽限、源级 `RateCounter` 全部冻结**；`cancelAllBySource` 对 `info.pending_cancel` 已 true 的单又直接跳过（`OrderRouter.cpp:381`）→ 休市前被吞撤的 Router 单整个休市无人补撤。`OrderRouter.h:58` `now_ms - window_start` 无 `now>=window_start` 保护，跨合约时间倒挂下溢会提前清窗口放水。
   - MM 侧 `cancel_time` 用业务 tick 时间，timer 静默期又写墙钟外推 `biz_now`（`StrategyCoordinator.cpp:983-995`）：恢复 tick 业务时间小于外推值时 `elapsed` 钳 0 卡重试；反向行情积压使业务时间在毫秒级跳完 15s 时（撤成回报堵在 `_cb_mtx` 外）瞬间假超时升 zombie。`UnifiedOrderInfo` 的 `place_steady_ns/cancel_steady_ns` 未用于超时判定。
   - **修复**：显式 `_use_replay_clock` 标志（回测 true、实盘 false）：实盘所有超时/宽限/退避/滑窗统一用 `steadyNowMs()`，回测纯回放业务时间；`RateCounter` 补回退保护。
3. **Zombie 后停按 id 重试、只靠合约级 `cancel_all` 跨源误撤**（复核确认）：
   - `IS_ZOMBIE` 后从 `_pending_cancel_slots` 移到 `_zombie_slots`（`UnifiedOrderTracker.cpp:443-460`），不再做该 id 超时重发；重探走 `ctx->stra_cancel_all(orig_code)`（`StrategyCoordinator.cpp:1843,1885,1917`）：每 45s（前 120s）/30s（capped 后）一次，返回的 `ret` 未用，RM 撤单计数每次只 `recordCancelRequest()` 一次（扇出 N 笔只记 1 次）。
   - 跨策略安全（只撤本 ctx），但**跨源撤掉本策略同合约的 arb 腿、closeout、risk_reduce 单**，且绕过 Router 使 Router `pending_cancel` 未标 → arb 腿被撤触发 `onLegCancelled` 撤对腿与清 `in_flight`；closeout 发单—zombie 重探撤单振荡；arb 发单链路不查 `isZombieHalted` 继续发单挨重探。
   - **Zombie 合约兄弟非 pending MM 单漏撤风险**（D-13）：`canQuoteForCode` 对 `isZombieHalted` 返回 false 使 `processQuoting` 在 `:1447` 提前 return，走不到 Quoter 的 `verdict.halt_quoting→cancelAll`；首轮 `stra_cancel_all` 未把这些兄弟单标 `PENDING_CANCEL` → 若某笔撤被吞，漏网单裸挂 10–15s 等 STALE。
   - **修复**：zombie 后保留**按 id 降频持续守护撤单**（如每 2–5s 对 zombie `localid` 发 `stra_cancel` 并按 `ok` 记账）；兜底优先只对 tracker 中 `isMMOrder()` 的该合约 id 逐笔撤，避免误伤 closeout/arb；zombie halt 期间按 500ms–1s 节流对 `quoter->cancelAll`（幂等把兄弟 MM 单纳入 pending 与重试链）；若保留 `stra_cancel_all` 兜底必须按 `ret.size()` 计撤单速率并同步 Router pending 标记；`_channel_cancel_resweep_ids` 某次 `ok=true` 移出重扫（`UftFutuMmStrategy.cpp:1257`）后也应由按 id 守护接管而非完全降回 45s。
4. **`WCRT_REJECTED_LIVE` 清 pending 后 5Hz 无上限重撤**（复核确认，休眠高危）：
   - `StrategyCoordinator.cpp:2488-2504` 先 `clearPendingCancel`（踢出 `_pending_cancel_slots`）与 `resetPendingCancelForRetry`（踢出 Router 守护），再立即重撤，仅 200ms 节流、无最大次数与指数退避。
   - 持续拒撤时以 5Hz/单无限发送；zombie 单被清 `PENDING_CANCEL` 却留 `IS_ZOMBIE` 导致 `level.qty`/STP 口径混乱；`_last_uft_ctx==nullptr` 时清了 pending 却不发撤（:2510）。12-25 线上此类循环 0 次（休眠未引爆）。
   - **修复**：保持 `PENDING_CANCEL` 与托管索引不删，只写指数退避后的 `next_attempt`（200ms→400ms→…封顶 2s）；zombie 状态位不动。`WCRT_ALREADY_TERMINAL` 清 pending 后若终态 `on_order` 丢失会重新进入 STALE 循环（需配合终态核对而非盲目长期保留）。
5. **框架侧重连与重启放大器（需框架授权，单独报批，不越界改）**：
   - `TraderAdapter::onRspOrders`（`:2127-2268`）不清 `_orders` 陈旧缓存、对非活单直接 `continue`，重连撤陈旧 OrderID 被拒可能误判 `REJECTED_LIVE` 与上条形成死循环；
   - 断连期成交不经 `onRspTrades` 回补给 sinks 也不进 `UftStraContext::_positions`，而账户 `on_position` 按裁定屏蔽 → 断连期成交丢失导致 `stra_get_local_position` 与策略持仓持续漂移（不能靠删 `is_my_order` 解决，应在框架做本 ctx localid + TradeID 去重定向补账，或断连前后保守停报对账）；
   - 跨重启/跨进程 `makeLocalOrderID` 号段重叠（前文已述）；
   - 孤儿门 `handleOrphanGate` 每次全表 O(N) `pruneOrphansLocked`（≤8192 键在 `_order_map_mtx` 内扫）、超 8192 键直接丢弃可能挤掉本策略早到单、回放不查 1000ms TTL、`_order_ids/_order_codes` 终生只增不删使 `stra_cancel_all` 扫描随运行时间膨胀。

#### （P2）频控、上限与计数失真（复核确认）
- `maxOrders`（`max_orders`）只用于 `reserve`（`UnifiedOrderTracker.h:346-350`），**不限制在途单数**；
- Router `RateCounter` 按 `submit*` 次数而非实际子单数计；ArbBridge 每次 arb 请求只 `recordOrder()` 一次不按子单数；`stra_cancel_all` 扇出 N 笔只 `recordCancelRequest()` 一次；Tracker `max_cancel_rate`/`shouldCancelDueToRate` 零调用且 `_cancel_timestamps` 被非撤路径污染（拒单 `markPendingCancel` 后 untrack 计入 `orders_canceled`，ARB 撤未标 pending 的 untrack 计入 `orders_filled`，未传 `currentTime` 时平均寿命恒 0——均只影响统计，不影响 RM 主频控）；
- 撤单发出端无平滑限速（`maxCancelsPerSec` 只停新 MM 单，重试/halt 撤单照发，易成波撞柜台流控）；
- 紧急平仓频控计量撕裂：提交端 closeout/`RISK_REDUCE` 不查 RM 普通频控（达成防卡死目标），但 `recordCloseoutOrder()` 实际调 `recordOrder()` 计入 `_order_times`（`FutuRiskMonitor.h:348-349`），taker 也计入，反过来触发 MM `ORDER_RATE` WARNING/相位污染；而 `closeoutRatePerSec=0` 又无任何独立上限防 bug 循环。
- **建议**：三轨频控独立计量（MM / closeout / risk_reduce 各自环），紧急路径提交端永不因普通频控卡死，配高上限独立令牌桶（桶空只给 50–100ms 合并重发短冷却）；Router 按有效子单数扣 token、`stra_cancel_all` 按实际发出数计撤单；撤单发送按窗口配额平滑（未发配额下拍自然续发，不丢撤单）；落实真正的 `maxOrders` 在途笔数上限或更正配置/文档命名。

#### （P2）错误计数被任意 ack/成交清零 + 试探期击穿（复核确认）
- `_order_error_count` 在任意 MM 新单首个非撤 `on_order`（`FutuRuntimeOps.cpp:1096-1112`）与**任意来源成交**（`processTradeFill` `:380-383`）清零：
  - 一边 ask 连续被拒、另一边 bid 持续成功 ack → 计数反复归 0 永远不到阈值，单边拒绝失去熔断；
  - `handleQuotingAutoResume`（`UftFutuMmStrategy.cpp:1074-1079`）退避后把 count 设为 `threshold-1`（1000 下即 999）期望「再拒 1 笔立即回 ERROR」，但试探期一笔旧单成交就把 count 洗回 0 → 下一笔拒单只算 1/1000，**试探保险丝被击穿**（30s 无错后 `maybeDecayErrorQuotingState` 还把 streak 清 0）。
  - 线上 `orderErrorThreshold=1000`（8 月临时值残留）叠加 60s 退避上限，在拒单集中时形成「60s 停 + 极短试探」循环；退避计时用 `_exchange_time_ms`（`:1056`）随 tick 静默冻结。`orderErrorThreshold=0` 在代码里被当默认 10 而非禁用（语义与直觉不一致）。
- **建议（不解析错误码）**：改按合约+方向/短滑窗拒单计数（或方向级计数与阈值），只允许同方向真实挂单 ack/成交重置该方向错误计数；试探 `threshold-1` 只被对应 probe 方向的成功 ack 解除；线上 `orderErrorThreshold` 数值是否下调须你拍板并先治保证金源头。

#### 路径 A（`useBilateralQuote=true`）复核结论
确认结构性不兼容：`stra_quote` 返回 `{L,L}` 同 localid 使 Quoter ask 槽登记必被拒 → ask 槽永空每拍强制顶单 churn、卖腿回报误清 bid 槽；Quoter 撤 quote 用 `stra_cancel`（`orderAction`）而非 `stra_cancel_quote`（`quoteAction`）；`TraderAdapter::quote` 双腿硬编码 `WOT_OPEN`（持空买腿变成开多而非平空）；`UftMocker::stra_quote` 不顶单撤旧使回测旧 GFD 单滞留重撮。**建议 loader 对 `useBilateralQuote=true` 直接 fail-closed**，保持线上 `false` 不变。

---

## 六、模块 4：成交偏移逻辑 与 成交报价 retreat 逻辑

### 6.1 名词消歧（审计必须分清的 5 件事）
| 名称 | 位置 | 真实含义 | 当前参数/热更 |
|---|---|---|---|
| **成交后退 `FillRetreat`** | `SelfTradeCalibrator` 状态 + `QuotePolicyChain::FillRetreatPolicy` + `requoteAfterFill` | 成交后冷却期内对同向报价设上限（买后压 bid）/下限（卖后抬 ask），锚定最近一笔成交价 | 线上 `retreatTicks=10`、`retreatCooldownMs=5000`；**均不可热更** |
| **档位偏移 `level_offset`** | `FutuQuoter.cpp:103,172` | `level*level_step*tick` 阶梯外推 | 线上 L1 比 L0 外推 1 跳；`level_step` 可热更 |
| **Alpha 公允价偏移** | `SpreadOptimizer.cpp:115` | `alphaSensitivity*alpha*conf_w*tick` 平移报价中心（≤半宽） | `alpha_sensitivity` 可热更（默认 2.0） |
| **库存 Skew 整档平移** | `SpreadOptimizer.cpp:148-210` | 整数跳 `k` 使 bid/ask 同向平移中心（多头往下移） | 配置项不可热更（`skewTickMax=4` 等） |
| **粘性 `improveRetreatRatio`** | `FutuQuoter.h:350-360` | 撤换存量单时对「撤退方向」容忍倍数（与成交无关） | 线上 `2.0`；与 `sticky_threshold` 均可热更 |

名称澄清：`SelfTradeCalibrator` 的 "self-trade" 指**本策略自己的成交**（our own fills），不是「对倒自成交检测」；`SelfTradePrevention` 类本身是遗留 facade 空壳（真正 STP 在 `OrderRouter` + `UnifiedOrderTracker::checkSelfTrade`）。`is_my_order` 有两种：框架 `UftStraContext::is_my_order`（按 ctx `_order_ids` 判归属）与 `FutuQuoter::isMyOrder`（查 `_order_id_to_level`，仅 MM 单）——后者会被 `on_order` 终态删除，前者进程内只增不删。

### 6.2 Retreat 公式与执行顺序
- 买成交：`bid_retreat_price = P_last_buy - ceil(retreatTicks)*tick`，冷却 `retreatCooldownMs` 内 `l0_bid = min(l0_bid, bid_retreat_price)`（**方向正确**：买后压 bid 不往上追）；
- 卖成交：`ask_retreat_price = P_last_sell + ceil(retreatTicks)*tick`，`l0_ask = max(l0_ask, ask_retreat_price)`（**方向正确**：卖后抬 ask）；
- 状态持久在 `_retreat_states`（不会被下一拍直接抹掉），满 cooldown 硬清零（**阶梯函数无衰减**）；多笔同向**覆盖写** `buy_price` 与 `buy_time`（不 sum、不按手数加权、partial fill 每笔刷新时钟续期）；
- 逐 tick 顺序：SpreadOptimizer（alpha+skew）→ RiskWiden → ArbCloseSync → LimitPrice → ColdStart → **FillRetreat（链内最后）** → pending_drain → Quoter `level_offset` → `force_obligation` cap/floor → `applyPriceProtection`（硬防穿/软保护/`maxPriceDeviation`）→ sticky → B+ 槽位门禁；
- `requoteAfterFill` 顺序不同：缓存 `q.l0` 按 `mid_delta` 平移 → `pending_drain` → `getFillRetreat` → 全档 `refreshQuotes`。

### 6.3 Retreat / 成交偏移优点
- 买卖方向映射 `is_buy = (isLong == (offset==0))`（`FutuRuntimeOps.cpp:95-96`）与框架 `wrapDirectionType` 核对一致，方向本身未写反；只取 `min`/`max` 向更保守侧移动，不会把更保守的目标拉回激进；
- 跨 tick 持久与 per-code `tick_size`（EC=0.5 已修）+ `ceil` 整数跳对齐正确；锁保护齐全；
- 对**加仓方向首笔成交**，单边 retreat（压加仓侧）与 skew（推中心促减仓）在加仓侧方向一致、互补。

### 6.4 Retreat / 成交偏移缺点与建议

#### （P1）时序断链：补挂在 `recordFill` 之前，首笔成交补挂不带本笔 retreat（复核确认）
- `FutuRuntimeOps.cpp`：`processTradeFill` 在 `:226` 调 `requoteAfterFill`，`:239` 才 `recordOrderFill`/untrack，`:319` 才 `recordFill` 写 retreat！
- 本方向 5s 内首笔成交的事件补挂 `getFillRetreat` 读到的是 inactive 或上一笔旧价 → 最该防「原价回挂再被打」的时刻没有本笔退价，随后下一 tick `processQuoting` 才压价导致刚挂的单又要撤换。
- 同时 `position` 在 `:143` 已加本笔成交而 tracker pending 在 `:239` 后才变 → 补挂内 `checkPreTradePosition` 用 `position_after + pending_before` 把本次成交手数算了两次。

#### （P1）静态成交价锚的结构性缺陷 + 线上 `retreatTicks=10` 与义务带宽/偏离度冲突（复核确认）
- **锚定机制复核（纠正前版措辞）**：`min(l0_bid, P_last_buy - R*tick)` 在冷却期内确实能保证「始终比最新成交价至少退 R 跳」（mid 逆向下跌时自然 `l0_bid` 更低，`min` 后离最新成交价更远，不会退回原价接刀）。它真正的问题不在于静态 cap 会向上失效，而在于：**前段固定 R 跳在参数过大（线上 R=10）时把该侧压到几乎不可能成交的位置、而退幅完全不随时间平滑衰减**，同时每次新低成交把 `P_last_buy` 覆盖成最新低价并刷新 5s 时钟（重锚续期），叠加手数无关与无加仓过滤——需要用「距离下限随时间平滑衰减 + 安全偏离护栏」让曲线平滑且始终可挂，而不是推翻成交价锚本身。
- **线上 `retreatTicks=10` 的实际幅度**：MA 退 10 元（`baseSpread` 全宽才 3 元，约 3.3 倍全宽），EC 退 5 元（`baseSpread` 全宽 4.5 元）——前段把刚成交侧推得极远形同短暂停用该侧，过段又突然放开，保护曲线畸形。
- **被义务带宽拉回（线上参数恰好踩边界）**：线上 `retreatTicks=10 == obligationMaxSpreadTicks=10`。`force_*` 时 `askPrice = min(askPrice, mid+10t)`；刚卖成交在 `P_sell`，`ask_retreat = P_sell+10t`，只要当前 `mid > P_sell`（卖在 bid，mid 通常高 0.5–1t）就有 `P_sell+10t > mid+10t` → **retreat 下限被 `min` 压回义务带宽边界，退价在 force 状态下被吃掉**。
- **被 `maxPriceDeviation` 判死成整侧零挂单**：非 force 时 `is_obligation_*` 为 false 走 deviation 检查（线上上限 20 跳）。买成交后若 mid 上涨超过 `20−10 = 10` 跳（MA 10 元、EC 5 元），`P_buy-10t` 距新 mid 超 20 跳 → `validatePrice` false → L0/L1 bid **全部 `qty=0`**，存量撤光且冷却期内挂不出任何买单。

#### （P1/P2）不区分加减仓、不区分来源，retreat 惩罚减仓方向（复核确认）
- `recordFill` 对所有本 ctx 成交无差别写入（`FutuRuntimeOps.cpp:319`），不看 `offset` 开平、不看是否 `quoter->isMyOrder`、不消费 `delta` 或 `contract_max_delta`：
  - 净空持空时**买平减仓成交**触发 `is_buy=true` → bid 被压低 10 跳 5 秒，抑制继续买回减仓；持多**卖平减仓成交**抬高 ask 5 秒，抑制继续卖出减仓（与 AGENTS「retreat 只用 delta」原则在方向上冲突）；
  - taker 紧急减仓、closeout 平仓成交也写入 MM retreat；arb 主动买在 ask 高价成交把 `buy_price` 写成高价，若比原锚高还会因覆盖写**抬高 bid cap 反而放松**原有退让；
  - 双向独立计时导致平回零仓后仍留单边退价尾巴（如 t=0 买、t=3s 卖平仓，[3s,5s] 内买卖两侧同时外推，[5s,8s] bid 恢复但 ask 仍被抬 3s）。
- **参数小陷阱**：
  - `retreatTicks=0` **不是禁用**（`ceil(0)=0`，`bid_retreat_active=true` 且 `bid_retreat_price=last_buy_price`，冷却期内 bid 永不高于最后买价）；真正禁用 retreat 的是 **`retreatCooldownMs=0`**（`SelfTradeCalibrator.cpp:464`）；`retreatTicks` 缺键/负值在 `fromVariant` 静默回编译默认 **2.0** 而非 yaml 的 3/10。
  - `retreat` 与热参 `sticky_threshold` 耦合：存量活单因 retreat 撤换要求 `retreatTicks > stickyThreshold`（严格大于，因 `checkStickyUpdate` 撤退方向用 1 倍阈值严格 `<`）；线上 `10 > 2` 安全，但若热调 `sticky_threshold` 到 `10`（热参上限正是 10）则存量单退价落入粘性带不再撤换。

#### （P1/P2）`requoteAfterFill` 补挂状态机与链完整性问题（复核确认）
1. **`on_trade`/`on_order` 顺序导致补挂缺失与双计**：`on_trade` 先到（回测 100% 如此，实盘也可能）时档 `level.qty` 未更新，`snap.has_valid_bid && has_valid_ask` 常 true → 补挂在 `:2081` 直接 return；随后 `on_order(left=0, isCanceled=false)` 清完槽后，`onOrderEvent` 补挂条件只认 `isCanceled=true`（`FutuRuntimeOps.cpp:1156`）→ **全成即时补挂彻底不发生**，退化为下一 tick；回测分支 `:221` 条件撤单同样因读旧快照而在破坏深度那一笔漏撤（保持回测不挂新单红线不变，仅条件撤判定失真）。
2. **scout 保护依赖易失映射，实盘乱序下静默失效**：`processTradeFill` 用 `quoter->isMyOrder`（查 `_order_id_to_level`）决定是否调 `onScoutFillCancelObligation`；若实盘 `on_order(left=0)` 先到，`FutuQuoter.cpp:880-885` 已删 `_order_id_to_level` 并 untrack → `isMyOrder` false → **scout 成交撤同侧大义务单的防逆向保护被跳过**，而大义务层（10 手）仍在场、`snap` 判深度够，策略既不撤也不补，暴露在同一股主动流下。回测因 `on_trade` 固定先到测不出此问题。
3. **不重跑定价/策略链**：只用上拍缓存 `l0` 按 `latest_mid - q.mid` 平移（`StrategyCoordinator.cpp:2103-2112`），成交后 skew 不重算、`LimitPrice/ColdStart` 不重跑、`long_blocked/short_blocked` 不重查；`latest_mid`/`cs_buf` 在 `preCheck` 早退（如锁板）后可能滞后，补挂硬防穿用了旧盘口价。
4. **补挂误伤健康对侧**：末尾对全档双边 `refreshQuotes`（`:2214`）——补 bid 时若 ask 偏离超 sticky，会先撤健康的 ask 活单，B+ 槽非空当拍挂不出新 ask，且 Quoter 主动撤标了 `_self_cancel_set` 使撤成回调也不补挂 → **健康 ask 被撤到下一拍 tick**，反而制造双边义务缺口。
5. **节流与频控耦合**：`orders_placed==0` 时不写 `_last_requote_ms`（:2230）→ B+ 拥堵期挂不出时 500ms 节流形同虚设，每次事件全量空跑 `refreshQuotes`；`checkRateLimits`（:2072）把 `trades/sec` 也绑在一起，成交 >20 笔/s 被扫货时连恢复做市深度的补挂一起封死（备注：`checkRateLimits` 返回 false 时打 `"ORDER_RATE breach"` 日志，实际也可能是 cancel/trade 窗口触发，日志归因不精确）。

#### （P1）`SideFillBreaker` 线上 5 手的机制与观测问题（红线数值不动）
- 计数已是手数（`count += qty`），线上 `maxConsecutiveSameSide=5`、`sideBreakerMaxWindowQty=0` → 有效手数阈值 5 手，`window=3s`、`pause=5s`（**不可热更**）。
- 6 个问题（均已逐行核实）：
  1. **阈值与 L1 手数 10 手不匹配**：L1 10 手单一次 partial fill ≥5 手（或 3s 内累计加仓 5 手）即触发——12-25 夜盘已触发 5 次，含 `last_fill_qty=8` 与 `1 lots` 累计触发；
  2. **触发后撤全部 MM 单且双边停 5s**：`side_pause_bid = isPaused; side_pause_ask = side_pause_bid`（`FutuRiskMonitor.cpp:1519-1520`）+ `refreshQuotes` 任一 true `cancelAll`（`FutuQuoter.cpp:564-567`）+ 触发当拍 `cancelAll`（`FutuRuntimeOps.cpp:126`）——刚积累了多仓却把**卖出减仓的 ask 也撤掉 5s**，被动扛方向并损双边在场率；
  3. **翻仓整笔豁免**：`pos_prefill=-2` 买 20 手（2 平空 + 18 新开多）因 `pos_prefill>=0` false 判 `adds_inventory=false` → **18 手净新仓不累计**，还清零卖方计数；
  4. **反侧 1 手清零可绕过**：`:102-108` 在判 `adds_inventory` 前无条件清反侧计数——对侧随机 1 手成交即把累计 4 手清零，「双边来回挨打」流永远不触发；
  5. **非 MM 成交混入 + `adds_inventory` 按策略净仓粗判**：arb/taker 成交也喂入 `onSideFill`（线上 EC arb 开启）；`processTradeFill` 用 `_portfolio` 全策略净仓（含 arb 仓）判断加仓，口径混杂；
  6. **UI 完全不可见 + 日志误导**：`side_pause` 不改 `qphase` 也不改 `s.halted`，触发期间 FutuConsole 显示 `报价状态正常`；`zombie_halt`、`maxPosition halt`、`SpreadOptimizer pause_quoting` 同样不反映在 UI。触发 WARN 只打 `last_fill_qty`（打 `1 lots` 容易让人误判为按笔 bug），且 `SideFillBreaker` 时间用 `_exchange_time_ms`（tick 冻结时暂停计时不走），`window_start==0` 在 `now_ms=0` 时反复清窗口（实盘触发概率低，P3）。

#### Retreat 与熔断优化建议（严守红线）
1. **Retreat 改为「当前 mid 的防御距离下限 + delta 软限缩放 + 加减仓过滤」**（先 shadow 后切）：
   - 只对**加仓方向的 MM 成交**（按成交前 `delta` 方向判断该笔是否增加库存）更新 retreat，非 MM 单（arb/taker/closeout）默认不写 MM retreat；减仓方向成交不触发甚至按去库存比例削减已有加仓退价；
   - 把公式从固定绝对价 cap 改为**跟随当前 mid 的距离约束**：买成交后要求 `bid ≤ current_mid − defense_width_ticks(t)*tick`（其中 `defense_width` 由基础宽度 + `k*(|delta|/contract_max_delta)` 加成组成，分母只用 delta 软限，随时间线性/指数平滑衰减回 0，不再阶跃硬切）；可叠加弱价格约束避免追涨；
   - 效果：mid 继续逆向下跌时 bid 与当前 mid 始终保持足够防御距离（不会 mid 一跌就失效接刀），且不会因锚死在旧价而无限漂远；
   - **安全护栏**：输出统一夹在 `current_mid ± safe_dev_ticks*tick`（`safe_dev_ticks` 严格小于 `maxPriceDeviation`，如 12–14 < 20）内，杜绝 `validatePrice` 清 `qty=0`；义务带宽优先级显式化并打点 `retreat_clamped_by_band` 计数；
   - 明确配置语义与默认值对齐：`retreatTicks=0` 文案写清不是禁用，禁用写 `retreatCooldownMs=0`；`fromVariant` 缺省回退与 yaml 对齐，交叉校验 `retreatTicks` vs `stickyThreshold` 和义务带宽。
2. **统一成交回报配对与补挂（与 OMS 修复同批实施）**：
   - 建立有界 per-strategy MM 订单生命周期登记簿（发单时记 `{level, is_bid, orig_qty, is_scout}`，终态标记后保留至 `on_order`/`on_trade` 配对完成或有界淘汰），使 scout 判定与 MM 归属**不再受 `on_order`/`on_trade` 先后顺序影响**；
   - `processTradeFill` 顺序改为：更新组合持仓 → 差值幂等更新 tracker 剩余量与档 `level.qty` → 写 retreat 状态 → 若 `halt_quoting` 立即 `cancelAll` 并返回 → 再判 scout 撤义务与 MM 补挂；`on_order` 清槽后非主动撤全成也触发同一补挂入口（live 才发新单，回测仍只撤不挂）。
   - `_self_cancel` 细分 tag：`REQUOTE_REPLACE`（粘性换单、补挂撤余）撤成后允许补空槽；`RISK_OR_PAUSE`（风控/pause/drain/break/closeout 撤）继续禁止事件补挂防振荡。
   - `requoteAfterFill` 改用共享无副作用定价预览（快照/恢复 SpreadOptimizer 内部 EMA 与滞环 mutable 状态，避免 Td 补挂推进 Md 滤波器节奏），并**只补指定受损侧的空闲槽位、不撤在场健康活单**；补挂对 `orders`/`cancels` 速率做检查，把「尝试频率节流」（如 50–100ms）与「成功挂出节流」（500ms）分开，避免 `orders_placed==0` 无限空跑。
3. **`SideFillBreaker` 机制精修（线上数值 `5` 保持不动，代码机制变更需你批准后上线）**：
   - 传入净加仓手数 `add_qty`（买：`max(0, max(0,pos_pre+vol) - max(0,pos_pre))`），`pos=-2` 买 20 只计 18 手新开多；`add_qty<=0`（纯减仓）不打断反侧序列也不累计；
   - 反侧成交改**按手数部分抵扣**（`count = max(0, count - opposite_add_or_reduce_qty)`）而非清零，消除 1 手骚扰绕过；
   - **只停本次加仓侧、保留减仓侧**：`SideBreakerState` 记 `pause_is_bid`，`side_pause_bid` 只驱动 `cancelSide(bid)` 与该侧 `allow_bid=false/qty=0`，保留 ask 侧正常挂单减仓；触发当拍也只 `cancelSide(is_buy)`；
   - 默认只统计 MM 单成交；暂停计时实盘用 `steadyNowMs`（回测回放钟），`window_active` 布尔替代 `window_start==0` 哨兵；
   - 日志打印 `window_accum_lots` 与 `threshold`；UI 快照增加统一 `quote_block_reason`（含 side_pause 剩余秒数、zombie、max_pos、opt_pause、one_sided_book 等）推给 FutuConsole；
   - 线上 `maxConsecutiveSameSide` 数值 `5` **一字不改**；先用脚本统计其触发频率、停报占比和触发后 5s 库存风险变化，形成报告供你日后拍板是否调整数值。

#### 真正的 STP（自成交防护）现状评价与补强建议
- **现状**：
  - 真正生效的 STP 只在 `OrderRouter` 的**非 MM 发单入口**（`submitBuy/Sell/ExitLong/ExitShort`）调用 `checkSelfTrade`：拿拟发非 MM 单价格与本策略 tracker 内 **MM 对手侧挂单**比价格交叉（买价 ≥ MM 卖价 / 卖价 ≤ MM 买价，同价即冲突）；
  - 紧急源（`CLOSEOUT`/`RISK_REDUCE`）额外把 `PENDING_CANCEL` 的 MM 对手单也算冲突（`OrderRouter.cpp:576-603`），被拦后先不发货、释放 Router 锁后调 hook 撤冲突侧 MM（`CANCEL_MM_FIRST`），写 200ms 短冷却重试——**这部分设计合理且值得肯定**（锁外 hook 无锁序反转、pendingCancel 纳入防撤单飞行期对倒）；
  - 普通 `ARBITRAGE`/`HEDGING` 源 STP **排除 `PENDING_CANCEL` MM 单**（`UnifiedOrderTracker.cpp:568`）→ MM 撤单在途未确认时，arb/对冲对手价单仍可能直接发出去打到自家未离场 MM 单（**P1 自成交时序风险**）。
- **MM 侧自成交边界**：
  - MM 单（`FutuQuoter`）直接 `stra_buy/sell` 不查 STP，靠 `applyPriceProtection` 与市场盘口防穿保证自家 bid<ask；但**不检查本策略在途的非 MM 对手单**——若 arb 发出 GFD（`order_flag=0`）或 FAK 在途残余卖单挂在离 mid 较近位置，MM 下一拍价格上移可能挂到与自家 arb 卖单交叉的位置造成对倒；
  - 普通 arb 源被 STP 拦截时虽不撤 MM，但 `ArbBridge` 会撤同 pair 对侧腿并 `markLegRejected` → MM 报价越贴近盘口，arb 开仓越容易撞 MM 触发撤对腿，增加撤单率（MM+arb 同合约混跑的内生摩擦）；
  - 跨策略/跨进程因 `is_my_order` 隔离看不到对方挂单，策略层 STP 只防「本策略 MM vs 本策略 Router 单」——这是隔离裁定的必然边界，需由外部投资者级自成交规则或账户级监控兜底。
- **建议**：
  - 非紧急源遇到价格交叉的 `PENDING_CANCEL` MM 单时，不盲发也不当腿失败撤对腿，改为进入**最长 200–300ms 短时挂起队列**：冲突 MM 终态到则立即放行，超时未撤再按明确策略处置；
  - 在 Coordinator 层生成 `l0_bid/l0_ask` 后、调 `refreshQuotes` 前，做一次轻量「在途非 MM 对手单交叉预检」（读 tracker `!isMMOrder() && isActive() && !isPendingCancel()` 的少量单子）：若交叉则把报价向外退到非 MM 单价外侧 1 跳或本拍抑制该侧（不引入新锁、不改 `is_my_order`）；
  - arb `order.is_close` 平仓意图改走 `OrderRouter::submitExitLong/Short`（按 `live_pos` 方向决定平多/平空纯退出）而非 `submitBuy/Sell`（防 ActionPolicy 开仓优先把平仓拆成开新仓——当前线上 `arb_close.enabled=false` 下休眠，开启前必改）。

---

## 七、模块 5：毒性检测与成交流推断逻辑

### 7.1 当前线上真实状态（复核确认）
1. **硬停整体关闭**：`vpinShadowOnly` 默认 `true`（`ToxicFlowDetector.h:72`），线上 EC/MA `coordinator` 的 `toxicityDetector` 段**都没写这个键** → `ToxicFlowDetector.cpp:176` 强制 `is_toxic = false`（不仅关 VPIN，连 `adverseThreshold=0.80` 综合分与 extreme 通道一起关掉）→ `_toxic_pause_active` 恒 false → TOXICITY 相位由毒性检测触发次数 **0**（12-25 日志实测为 0）。`coordinator.yaml`/`CONFIG.md`/`README.md` 注释均未写明这个总闸语义，使 `enabled: true` 极具误导性。
2. **观测链名存实亡 + 历史标定证据失真**：
   - `getObservedVpin/getObservedToxicScore` 等观测 getter 生产与 UI 桥**零调用**；
   - 唯一毒性周期日志 `StrategyCoordinator.cpp:1322-1326` 是 `debug` 级且把 `tox.predictive_toxicity`（实为 `combined_score`）打印在 `vpin=` 位置，还叠了 `%50` × `HotLogGate` 1/10 双重抽样；线上 `logcfg` `info` 级使该 debug 行在线上**一条都不落盘**（12-25 实测 debug 行 = 0）；
   - 离线脚本 `scripts/analyze_toxicity_markout.py:31` 把 `vpin=` 当真 VPIN 统计分位数 → `AGENTS.md` 与 yaml 中「`vpin p99=0.451`，故 `vpinThreshold=0.60` 安全」的论据**实为 `combined_score` 的 p99**（真 VPIN 完全可能在 `vpin>0.60` 独立 OR 超阈时 `combined` 仍只有 0.45，例如 `vpin=0.85, alpha=0.05`）。一旦据此关 `vpinShadowOnly` 会严重低估 VPIN 通道触发率。
3. **无方向性毒性响应**：V10-R10（2026-09-02）已删 `toxic_side`、`ToxicityPolicy` 和 GLFT 毒性加宽，设计上变成单层「检测即双边暂停」。R1 方向语义（激进买流 → 抑制 ask 防卖飞）在经济学生态上是对的（买方激进流攻击的是我方 ask；减少 bid 是库存约束或均值回归判断而非防逆向），但当前方向链已拆除、无活性双重取反 bug，只剩双边 0/1 阶跃响应（且当前被 shadow 关死）。残留注释（`SpreadOptimizer.h:51` 等）仍写毒性拉宽易误导后人。
4. **当前真正在生效的成交后保护只有 `retreatTicks`**，而校准系数（`toxicity_level` 等）对报价的实际反馈为 **0**（不进 spread、不进 offset，唯一出口 `is_toxic` 被 shadow 屏蔽）；`selfTradeCalibrator.adverseThreshold=0.6` 只写无人读的 `high_toxicity`/`recommended_side`（**安慰剂参数**），`decayCalibration` 只在 `in_cooloff` 为真时调用（`RiskCoordinator.cpp:566-568`），shadow 下永不执行。

### 7.2 现有设计优点（值得保留）
- 毒性响应属主统一到 `StrategyCoordinator` Step7，先算毒性再进 `checkRisk` 与 `processQuoting`（已消除旧版 1-tick 滞后）；`tryResumeFrom(expected)` CAS 与 `canTransitionQuoting` 对 `RISK_HALTED` 和 `ERROR`（特别是 `ORDER_RATE` 来源）保护严密；
- L1 OFI 四分支符号正确、窗口未超容量时 `_cumulative_ofi == sum(history)`（已修双重衰减）、跨 >5s gap 源头重置状态（断在外层聚合 sticky-valid）；
- `PredictiveToxicity` 单桶 imbalance 有界 `[0,1]`、`totalvolume` 按 code 差分回退基线与跨日/回落保护（兼容 Esunny/CTPOpt `volume()` 为 0）、预热门不凭空稀释 alpha（动机合理）；
- `SelfTradeCalibrator` 按 mid 比较、买卖方向 adverse 定义正确、成熟期 `[win/2, win]` 排除瞬时弹跳、per-code `tick_size`、叶子锁保护；门面 `ToxicFlowDetector` 当前所有公开方法已纳入 `RecursiveSpinLock` 锁内拷快照（12-24 复核指出的无锁问题已修）；
- `vpinShadowOnly` 默认不硬停的**安全意图本身审慎**（在 VPIN 未经实盘标定前不盲目熔断），问题出在配套观测断链、文档未同步与内核 bug 尚未修完。

### 7.3 休眠内核缺陷（若直接开 `vpinShadowOnly: false` 会引爆，故开前必须修）

1. **（P1）单实例跨合约混桶 + 共享 `_toxic_resume_time` 株连**：
   - 每策略实例只建一个 `ToxicFlowDetector`（`FutuModuleAssembler.cpp:650-655`）。线上 `futu_mm_ma_live` 内含 `MA701`（活跃）与 `MA705`（清淡）两合约，但 `PredictiveToxicity` 的 `_current_bucket`、`_buckets`、`_vpin`、`_latest_alpha`、`_realized._latest_calibration` 全是**实例单份不分合约**（`MA701` 与 `MA705` 成交量灌同一个 50 手桶）；
   - `_toxic_resume_time` 与 `_toxic_pause_active` 是协调器单标量（`StrategyCoordinator.cpp:1330-1355`）：A 触发 toxic 后 5s 内，B 合约来普通 tick 会因 `_toxic_pause_active=true` 被插入 B 的 `_toxic_pause_codes` 并撤光 B 报价。
2. **（P1）`RealizedToxicity` 快照断链与自锁**：
   - 只在 `processTradeFill`（成交时）推一次 `getCalibration` 快照给 Realized（`FutuRuntimeOps.cpp:319-325`），Md tick 上 `SelfTradeCalibrator::onTick` 更新内部评估后**不再推送**；
   - 后果一：**漏采孤立逆向成交**——t=0 一批成交后再无成交，它们在 [2.5s,5s] 成熟期间无人触发 `getCalibration` 推送，到 t=10s 新成交来时早已出窗被跳过；
   - 后果二：**快照无限冻结与自锁**——若某次推送的 `sample_size>=3` 快照分数偏高，随后清淡无成交，`_realized._latest_calibration` 一直保留这份旧快照参与 `0.6*pred + 0.4*decayed_score` 混合；一旦触发 TOXICITY 停掉自身报价，成交消失 → 快照冻结高位 → `cooloff` 到期拍 `is_toxic` 仍真又续 5s，形成自我续期死锁（VPIN 冻结在 >0.60 走独立 OR 时同样锁死）；
   - 后果三：A 合约成交推入的 calibration 存进单份 `_realized`，下一拍影响 B 合约的 `toxic_score`。
3. **（P2）`SelfTradeCalibrator` 缓存冻结与伪指标**：
   - `SelfTradeCalibrator::onTick`（`:173-188`）更新 `mid_price` 后调 `analyzeFills` 却**不置 `cache_dirty=true`**，而 `analyzeFills`（`:204`）在 `!cache_dirty && sample_size>0` 直接 return → 首次在 t≈2.5s 算出非空结果后，到 t=10s `pruneHistory` 弹旧样本或来新成交前，**mid 大幅变化也不会重算 adverse**，校准结果冻结在首次成熟那一刻；
   - `RealizedToxicity.cpp:44` `avg_adverse_move = toxicity_level * 2.0` 是用比例乘常数凑出来的假指标（真 `total_adverse_move` 在 `SelfTradeCalibrator.cpp:257` 累加后未传出），门面 `ToxicityMetrics` 的 `avg_adverse_move/total_fills/adverse_fills` 恒未赋值 0；`decayed_score` 无时间衰减；
   - 样本门槛分裂：calibrator `minSamples=5`、门面把 Realized `min_samples` 硬写 3（`ToxicFlowDetector.cpp:58`）、混合门又写 `total_fills>=3`（:156）→ 第 3 个样本出现时 realized 权重瞬间 0→0.4、predictive 1→0.6，分数台阶跳变；`confidence` 被样本量连乘折两次；
   - 不按 `localid` 聚合 partial fill、不按 `vol` 手数加权（`fill_qty` 存了未读），一笔母单拆 10 笔回报算 10 个样本刷满置信度；所有来源（arb/taker/closeout）成交混入；`moveThresholdTicks=1.0` 用严格 `<`/`>`，在 0.5 tick 步进的 mid 上实际需 ≥1.5 tick 才算 adverse；`direction_bias` 在单侧无样本时把该侧比率当 0 相减虚偏（死字段）。
4. **（P1）VPIN 桶算法三重失真**：
   - **单次 `if` 闭桶不循环（复核 `PredictiveToxicity.cpp:72` 确认）**：`bucketSize=50` 下一笔 2000 手买切片只闭 1 桶、`excess=1950` 留 `_current_bucket`，后续每笔新成交只再闭 1 桶且方向仍被残余买量主导 → 该脉冲被涂抹复制进后续约 39 个桶（覆盖整个 20 桶窗口）使 VPIN 钉在 ~1；若后续无成交，残余余量还挂在那里。现有测试用 `bucket=1000`、首笔 1200（`excess=200<1000`）恰好避开多桶溢出；
   - **500ms 切片几乎 100% 单向归类**：只有 `price` 严格在 `(bid, ask)` 内且 mid 不变才 50/50 拆（`PredictiveToxicity.cpp:188-212`）——1 跳价差盘口里 `(bid,ask)` 无整数 tick 可成交，分支几乎不可达；首拍无历史默认 `isBuy=true`。整片量非 0 即 1 使桶 imbalance 趋近二值 0/1，VPIN 分布天然偏高偏离散（未采用适合快照的 BVC 连续分配）；
   - **固定 50 手手数桶无 ADV 自适应、假 `0=auto`**：`PredictiveToxicity.h:39` 注释写 `0=auto`，代码（`:33-36,179-182`）为 0 回退 `_cfg.vpin_bucket_size`（代码默认 1000 vs yaml 50 差 20 倍）或永不灌桶，无任何 auto 逻辑；50 手对主力活跃合约一桶只够一两个切片（频繁触发溢单 bug），对清淡远月几十秒~几分钟闭不满一桶导致 VPIN 长期冻结；`setConfig`（`:86-90`）改 `vpin_bucket_size` 不更新灌桶成员 `_bucket_size`；`window/minWarmup`/`bucketSize` 无参数关系校验（`window=0` 使桶恒空）。
5. **（P2）融合尺度与跳变、max 上限矛盾**：
   - OFI 毒性用经 p95 归一 clamp 后的 `alpha.ofi_component`（常态偏 0.5–1.0），Trade 毒性用未过 p95 的 `net_flow_normalized = tanh(sig/3)`（幅值偏小）→ 名义 `alphaWeight:bookWeight=0.5:0.3`（OFI 0.625 / Trade 0.375）下 OFI 方差贡献更大；`bookWeight` 名字带 book 实配 Trade imbalance；未按实际存在的信号通道重归一权重；alpha 热参权重调整不影响毒性权重（易误解）；
   - `vpin_ready` 在第 5 桶从 false→true 时，`_vpin` 只是 5 桶均值且 `alpha` 权重同拍从 **1.0 跳到 0.5**，造成分数非市场原因台阶；
   - `extreme_signal` 乘 `extremeSignalWeight=0.8` 后上限恒 ≤0.8，而 `adverseThreshold` 严格 `>` 0.80 → **extreme 层单独数学上永远触发不了 `toxic_score > 0.80`**（yaml 注释自承该通道关闭，属死兜底）；
   - 另有独立 OR `vpin > vpinThreshold(0.60)`（`ToxicFlowDetector.cpp:170-171`）绕过 `adverseThreshold` 直接判 `raw_above`——关 shadow 后真正危险的恰恰是这条独立 VPIN 支路，而它用的是混合约未标定的 VPIN。
6. **（P2）churn、义务层一并撤与全局副作用**：
   - 单层阈值 + 5s 滑动 hold（无 enter/exit 双阈值滞回）：绕阈震荡每拍续 5s；历史 R1（0.10 阈值接通 OFI）成交 -77% 至 5,104 笔，R10（双边停）在 v5 数据 51% blip 下暂停占会话 52%，现在 CORE-06 shadow 又直接归零——在「过度抑制」和「完全无保护」两个极端摆动，缺中间标定好的工作点（不能拿 R1 历史 -77% 直接否定当前配置，因为当前是 0.80 + shadow，但证明该检测核输入尺度对阈值极敏感）；
   - 文档写「边沿 cancelAll 一次」，实际代码在暂停活跃期每 **500ms** 调一次 `quoter->cancelAll`（`StrategyCoordinator.cpp:1376-1384`）且包含 obligation 义务层（无义务豁免）；市价波动 MARKET 停同样双边全停；
   - 全局 `qphase=TOXICITY/MARKET` 使 `TradingState::canQuote()` 全局 false → `processTick:773-779` `normal_quoting_state` 对所有合约 false → **健康合约 B 的 STALE 撤单维护被停**（`processCancelMaintenance` 传假码跳过 STALE），B 正常报价却在价格偏离时不撤旧，反而增加 B 风险；
   - 若把 `HaltGate` 切到 `union/bits`，`HaltGate` 是进程级 static `_mode` 且判 `bits != 0`，位图里含 `HR_LONG_BLOCKED/HR_SHORT_BLOCKED` 单边软禁与全局 `HR_QPHASE_*`/`HR_ZOMBIE_LATCH` 镜像 → **单边软禁和 A 合约毒性/zombie 会株连健康合约/对侧全停**（关于彻底废除三档 mode 并收敛单一合理门禁的简化重构方案，见文末附录 B）。
7. **（P1）跨 session 状态残留与回测/实盘不对称**：
   - 实盘 20:40 进程跨午夜到次日 09:00 **不触发 `resetSession`**（回测每天 `on_session_begin` 触发 reset）：`_current_bucket` 隔夜余量与旧桶、`_last_ticks`（隔夜跳空方向乘今晨首片量灌桶）、`_latest_alpha`（warmup 20 拍内用昨夜 alpha）、`_latest_calibration`、TradeFlow `_trade_sizes` 全部跨夜残留；`resetSession()` 本身还漏了 `_self_trade_calibrator->reset()`（生产 0 调用）；
   - `processSectionBreak` 午休进出也不清信号/TradeFlow/retreat 之外窗口（`SelfTradeCalibrator` 隔夜清理完全缺失）；若 `_backlog_ladder.level >= 1`，`SelfTradeCalibrator::onTick` 连 `pruneHistory` 都不执行（`:1308` 门控）；
   - `preCheck` 在每节最后一分钟（`isHhmmOrderable` `bStrict=true`，`:612-621` 注释明确如 11:30/15:00 整分钟排除）与集合竞价撮合分钟、锁板 `bid/ask<=0`、closeout 非稳态时 return false，均**跳过 `updateSignals`**：这些时段的盘口/成交/波动不进 OFI/Vol/TradeFlow，且 VPIN 在 `volume()>0` 分支直接消费 `tick->volume()`（单 500ms 增量）→ **策略跳过的那几帧成交量对 VPIN 桶永久漏记**（漏掉的恰是尾盘与锁板剧烈波动时最毒的成交，选样偏差严重）；
   - `TickTransactionInferer` 用 `linearMsOfDay` 在 00:00 回绕当跨日清窗（对交易到凌晨的同一 `trading_date` 夜盘属误清），而 OFI/Vol 又无回绕守卫，三者跨午夜行为互相矛盾；
   - `episode` duration（`StrategyCoordinator.cpp:1413`）用 `tc.timestamp - _toxic_episode_start_ms` uint64 裸减，跨合约更早 tick 到达时下溢成巨大值。

### 7.4 毒性检测优化建议（先修观测与内核，绝不现在直接关 shadow）

**第一步（当前 shadow 下即可做，低风险高价值）**：
1. **配置透明化**：`coordinator.yaml` 显式写 `vpinShadowOnly: true` 并改注释说明「`enabled` 只算分，`vpinShadowOnly:true` 强制 `is_toxic=false`、不触发 TOXICITY」；启动打一条醒目 WARN 表明处于 shadow-only；同步更新 `CONFIG.md`、`README.md`。
2. **修观测与离线脚本**：
   - C++ 输出真 `vpin`（门面锁内读 `_predictive.getObservedVpin()`）与 `pred_combined`、`toxic_score`、`ofi_tox`、`trade_tox`、`realized_ratio/n` 分开的低频 INFO 周期统计（如每 5–10s 聚合一次均值/p95/max/超阈计数，不走 debug 也不走热路径逐笔格式化），并把 `toxic_score` 与 `real_vpin` 放进 UI 快照；
   - 修 `analyze_toxicity_markout.py`：
     - 解析真 `real_vpin` 字段，废弃旧「`vpin p99=0.451`」论据；
     - **markout 改用市场 mid 快照序列**在 `ts+h` 二分查价（不要用下一笔自有成交价），并修复 `:183-184` 把过滤子集传入 `markouts` 的索引错误（应传全量时间序列作查找索引、只对满足分组条件的起点样本计算）；
     - `int(float(tstr))` 防小数字符串崩溃、跨日时间用真实日期纪元、episode 窗口按 `code` 维度配对而不是全局窗口套所有合约。
3. **修当前活输入链（TradeFlow/OFI/Vol）**（详见模块 1 建议，与报价公允价共用同一修复包）：`totalvolume` 差分约束 TradeFlow 量、粘性 `valid` 消除、每拍时间 prune、Vol gap 清 `vol_tier` 与 `valid` 门、统一 `replayMsFromTick` 信号时间戳。

**第二步（开启任何硬停前必须先完成的内核重构，且在 shadow 下验证 1–2 周）**：
1. **per-code 隔离**：每合约独立 `ToxicFlowDetector`（或内部全部状态按 code 存）；`_toxic_resume_time` 改 per-code map、删除共享 `_toxic_pause_active` 标量对其他合约的判停；`processCancelMaintenance` 按当前合约自身是否 pause 决定 STALE，不再用全局 `canQuote()`；`HaltGate` 保持 `legacy`。
2. **Realized 链路修复**：Md tick 每 200–500ms 节流推送本合约校准（不再只在成交时推）；按 `localid` 聚合母单、按手数加权、只统计**被动 MM 成交**（排除 arb/taker/closeout）；固定 horizon（如 +3s）到期一次性评估入滚动窗并加真实时间半衰期衰减、无样本/超窗自动退出混合；统一 `minSamples` 单一来源，权重随样本置信度平滑爬升不跳变；输出真 `avg_adverse_move_ticks` 与整数 adverse 计数；基准 mid 用成交时刻最新盘口中值而非滞后 `_last_mid`；修 `onTick` `cache_dirty`；`resetSession` 补清 `SelfTradeCalibrator`，加 `tdate` 日切兜底。
3. **VPIN 正确化**：`if` 改 `while` 循环按精确桶量切分闭桶直至余量 `< bucket_size`（补「1200 手/桶 50 → 立即闭 24 桶余量 0」测试）；方向改 **BVC**（用切片 VWAP 或 mid 变化的标准正态 CDF 连续分配买卖量，消除二值 1.0）；桶大小按品种 ADV 或近段均量自适应（目标桶跨度 10–30s）或 per-contract 显式配置，实现或删除假 `0=auto`；`setConfig` 同步 `_bucket_size`；预热权重渐进爬升；VPIN 成交量统一用「上次已消费 `totalvolume` 基线」差分，使策略早退跳过的帧成交量在下一有效拍补回（跨长休市只重置基线不灌休市量），消除尾盘最后一分钟与锁板成交量漏记。
4. **连续分级响应 + 双阈值滞回 + 元防护**（落地 AGENTS Step-3 长期未做计划）：
   - 在线滚动分位数 `enter p99/p99.5`、`exit p95`，连续 2–3 拍确认进入、低于 exit 且最小驻留后退出；
   - **元防护上限**：每小时毒性暂停占比上限（如 ≤5%）与滚动 10 分钟进入次数上限，超限自动降级为「只加宽不停报价」并告警——从制度上杜绝 quote duty cycle 崩到 50% 以下；
   - **分级连续响应替代纯双边阶跃**：中档先温和加宽 `spread_mult` 或将易逆选侧外移 1–2t、qty 微降（义务底线内），高危才短时停报；
   - 将「硬停总开关」（如独立的 `toxicityHardStopEnabled`）纳入带锁与边界校验的热参，使盘中可一键热关硬停而不必重启；
   - 未来若证据支持恢复单边抑制，方向标签必须来自**未来 Δmid 方向预测**（预期涨→保护 ask 防卖飞），不沿用当期 OFI 与 trade imbalance 同号投票，并先过离线 AUC 验证。

---

## 八、跨模块共性问题与「参数/开关 Placebo 速查表」

### 8.1 五条共性根因主线
1. **回调时序乐观假设过多**：同步孤儿回放早于登记（D-01）、`on_order`/`on_trade` 乱序清映射与漏补挂、`on_trade` 内先补挂后记账——需要统一用「最外层回调 RAII 延迟回放（带快照）+ 订单生命周期登记簿 + 差值幂等数量更新」一套底座治理。
2. **三套时钟域混用**：业务 tick 时间（`replayMsFromTick`）、墙钟、单调钟在超时/退避/冷却/频控里交叉使用——实盘等待时长一律用 `steadyNowMs`，回测显式回放钟；信号时间序列用跨日连续 `replayMsFromTick` 消除午夜回绕。
3. **多套停报状态并行而 UI 只暴露 `qphase` 与 `s.halted`**：至少 6 处门禁（`qphase`、RM `isTradingHalted`、zombie halt、`side_pause`、`maxPosition halt`、`_pause_quoting_codes` 与锁板早退）能让策略不发单，但 FutuConsole 主表/详情只显示 `报价状态正常`——这是当前排障体验最大的盲区，补一个统一的 per-code `quote_block_reason` 枚举与剩余秒数即可显著改善。
4. **回测与实盘 5 个结构性不对称**：① 回报顺序（mocker 固定 `trade→order`，实盘无序）；② 发单回报时机（mocker `postTask` 延后，实盘有同步孤儿回放窗口）；③ 撤单结果（mocker 必撤成无重试/zombie，实盘会 false/超时/zombie/撤拒）；④ 跨日重置（mocker 每日 `on_session_begin`，实盘进程跨午夜不 reset）；⑤ 成交后动作（回测下一 tick 重挂，实盘 `on_trade` 内事件补挂——红线保留）。
   - 后果：不能拿 mocker「0 zombie / 0 timeout / scout 保护生效 / 成交笔数接近」证明实盘 OMS 路径正确；实盘修复补挂后实盘与回测成交笔数差异会合理扩大。
5. **进程级 static 共享**：`HaltGate._mode` 是 static（两策略配不同 mode 会互相覆盖）；`HotLogGate` 阈值为 static；`OrderApiGuard` 的 `orderApiMutex` 是进程级 mutex（多策略持 `Quoter._lock → orderApiMutex → Tracker._lock` 且内部同步重入回调，跨策略 convoy，未来若有非 `_cb_mtx` 调用方会暴露锁序假设失效）；`UftFutuMmStrategy.cpp:1187` 函数级 `static uint64_t ll_dbg_counter` 非原子自增（两策略不同 `_cb_mtx` 并发有数据竞争，仅 debug 计数）。

### 8.2 参数 / 开关 Placebo 与口径误导速查表（已按二次复核修订，可给值班与调参同事直接参考）

| 配置项 / 键 | 线上当前值 | 直觉/注释给人的预期 | 代码实际行为（复核结论） |
|---|---|---|---|
| `toxicityDetector.enabled` | `true` | 开启毒性检测保护 | 只算分；`vpinShadowOnly` 默认 true 且 yaml 未写 → `is_toxic` 恒 false，**毒性硬停关闭** |
| `selfTradeCalibrator.adverseThreshold` | `0.6` | 逆选比例超阈触发保护 | 只写无消费者的 `high_toxicity` 等字段，**对报价零影响**；实际只有 `retreatTicks/retreatCooldownMs` 影响退价 |
| `risk.maxDailyLoss` | `-50000` | 日亏 5 万触发强平 | Esunny `preclose=0` → 按裁定 `DAILY_LOSS` 数值强平**被抑制**（镜像日亏只展示） |
| `maxConsecutiveSameSide` | `5` | 同向连续成交 5 笔熔断 | **3s 内加仓手数累计 ≥5 手**触发，撤全部 MM 单**双边停 5s**；不可热更、UI 不显示 |
| `maxOrders` | `32` | 在途订单最多 32 笔 | 只做 `reserve` 预分配，**不限制在途笔数** |
| `quoting.levelQtyMultiplier` | `0.7` | 档位手数 10→7 递减 | 在 `numLevels=2, obligationLevel=1` 下 L0 被 `scoutQty=1` 封顶、L1 用 `baseQty=10` → **完全不起作用**（实际 L0=1 手、L1=10 手） |
| `spreadOptimizer.depthSensitivity` | `0.5` | 深度影响价差缩窄 | 正深度时 `depth_adj≤1` 使 `spread≤base`，被下限 `minSpreadMult=1.0` 钳回 `base` → **正深度时无效**（只有 `avg_depth<=0` 1.5 倍与 vol 加价抬价） |
| `volatility.elevatedThreshold` | `0.0005` | 波动升高拉宽价差 | 只驱动无调用方的 `should_widen`；实际拉宽用 `vol_percentile`（且 `vol_percentile` 是线性比值非真分位数），停报用 `extremeThreshold` |
| `signals.trade_flow.window` | `100` | TradeFlow 窗口条数 | 存进死字段，真实窗口硬编码 5s/100；ConfigAudit 仍记已读 |
| `signals.momentum.emaAlpha` | `0.1` | 动量 EMA 平滑 | 只算 `_ema_momentum` 诊断成员，输出 `_result.alpha` 用未平滑均值（`MomentumSignalSource.h:162-165`） |
| `signals.lead_lag.window` | `50` | LeadLag 平均窗口 | 循环用满 `history.size()`（最多 64），不按 window 截断 |
| `model.strongThreshold` / 热参 `strong_threshold` | `0.7` | 强信号阈值 | 只算无消费者的 `is_strong_signal`，**热参调它行为零变化** |
| `deltaCriticalMult` | `1.5` | 注释写「Delta 硬限制倍数」 | 代码只打 WARN 不产 violation（符合 delta 软限红线，纯注释误导） |
| `positionWarningL1/L2` | `0.8 / 0.9` | 名字像 position 硬顶比例 | 实际是组合 `|total_delta|/portfolio_max_delta`（delta 软限）软加宽阈值（用 delta 合规，命名误导） |
| `retreatTicks: 0` | （线上为 10） | 0=禁用退价 | 0 是「bid 不许高于最后买价」原地封顶；真正禁用退价是 **`retreatCooldownMs: 0`** |
| `sticky_threshold` 热参 | 静态 2.0，热参范围 `[0.01,10]` | 随意热调粘性 | 若调到 `≥ retreatTicks`，存量单不再因 retreat 撤换（线上 `retreatTicks=10`，调到 10 即踩边界） |
| `base_qty` 热参 | 线上静态 10 | `allowRiskHotUpdate=false` 下受风险锁保护 | `risk_tier=0`，不受该锁保护，可热调到 **100 手**；`level_qty_multiplier` 热参范围 `[0.1,10]` |
| `protect_ticks` 热参 | 静态 `-1.0` | UI 调它会改报价保护 | 线上 `priceProtection=false` 下热改它返回成功但**报价行为不变**（开关本身非热参） |
| `CorrelationManager` `windowSize/minCorrelation` | `100 / 0.5` | 相关性窗口与最小相关阈值 | 均不被消费（`windowSize` 不截断历史、`minCorrelation` 0 读取），且 `CROSS_TERM` 使 `hr` 恒 1.0 |
| `maxAgeMs`（lead_lag） | `0` | yaml 注释写 `0=关闭` | 代码把 `0` 映射为安全默认 **3000ms**（代码更安全，yaml 注释错） |
| `BilateralQuoteStats` `ratio` / `cov` | `ratio` 偶见 0.0005，`cov` 偶见 1.0875 | 双边覆盖率 | `ratio` 因 flush 清分子+全天分母严重偏低失真；`cov` 在重启/flush 边界基线不齐可 >100%——两者都需修后才可硬考核 |
| `orderErrorThreshold` | `1000` | 连续错误阈值 | 实际是累计计数阈值（loader 默认 10、样例 3），且会被任意 MM 首 ack/任意成交清零 |

---

## 九、分阶段优化路线图（所有改动均须先写方案入 `AGENTS.md` 经确认后执行）

> 通用纪律：源码修改仅限授权目录（策略层改动限 `src/WtFutuCore/`，框架层项目须单独授权）；Linux 原生 ext4 构建（严禁 `/mnt/d` 增量 make）；改头布局后全量重编 `.so` 与全部测试二进制；私有布局变更须 **5 件套整包同批部署**；避开交易时段与 22:58 closeout；线上回滚也须整包。

### 阶段 0：零代码 / 运维与参数决策（立即可做，数值改动须你拍板）
1. **治理白天拒单源头（收益最大）**：核查 Esunny 仿真账户保证金占用、残留孤儿挂单/持仓清场 SOP；线上 `baseQty`（当前 10）是否下调到与仿真资金及 `maxPosition=24` 匹配的水平（如 2–4），由你拍板（`base_qty` 支持热更但改变建仓速度，需评估对策略行为与熔断的影响）。
2. **明确线上 EC 套利去留**：在 arb 队列 HALT 漏单 P0 修好前，是否临时关闭 EC `useSpreadArbitrage` 与 `spread_arbitrage.enabled`（须你批准）。
3. **值班认知对齐**：明确当前线上「数值日亏强平因 `preclose=0` 停用」「毒性硬停因 shadow 停用」；`BilateralQuoteStats` 只看趋势与 `inv[]` 原因桶，不拿 `ratio` 或未校验的 `cov` 做硬阈值。
4. **拆进程预备规范**：每进程唯一 `trader id`、启动错开 ≥1s、按份额分配账户风险预算、独立 `wt_restart.sh` 参数与失败计数。

### 阶段 1：P0 策略层安全修复包（全部限 `src/WtFutuCore/` 内，不碰框架与红线）
1. **Arb 队列硬门禁**（关停用队列清空、`processPendingOrders` 查 `enabled`、回调 HALT/时段/年龄三硬门、外层 `on_tick` 补 `qphase` 门）。
2. **平今/平昨三层链修复**（装配缓存 `coverMode` 或 `fullCodeToStdCode`、本地今昨估算桶 + 共用 `CloseBucketPlanner` 两批纯平仓、游标跨 reset 延续与拒单翻转、修正 halt 下 `self_canceled` 归类）。
3. **同步孤儿回放延迟队列（D-01）**（最外层回调深度 RAII + 入队快照引擎持仓/盈亏字段 + 出口统一排空 + 有界终态墓碑兜底）。
4. **Closeout 收敛与终态告警**（零成交轮次驱动 `chase_ticks`、无进展超时转 `FAILED`、跨节处理覆盖 `EXECUTING`、收盘残仓 `FAILED_FINAL` 告警与 `state==FAILED` 解耦、滑点夹逼不与对手价倒挂）。

### 阶段 2：P1 核心公式、时序、撤单与风控闭环修复包
1. **成交回报顺序与多子单校准**：MM 订单生命周期登记簿（保 scout/MM 身份跨乱序）；`processTradeFill` 先更新 tracker 剩余量/档深与 retreat 状态再做补挂；子单整数分摊 + `on_order` `totalQty` 校准 `original_qty`；Router `qty` 随 `leftQty` 更新；超 `maxPosition` 立即撤存量；`requoteAfterFill` 共享无副作用定价预览 + 只补受损侧空槽不撤健康侧（回测仍只撤不挂）；`_self_cancel` 区分换单 vs 风控撤。
2. **定价与库存软控**：修 `projected` delta 符号；`maxSpreadMult` 与 runaway 解耦 + 低置信/ColdStart 单一加宽源；`maxPriceDeviation` 非 force 向内钳边界；义务带宽全宽口径统一与 force 去 `level_offset`；参数 loader 危险值 fail-fast 与热参交叉门补齐（含 `pc.bs`、`base_qty` 尺码安全上限、per-contract `maxDelta` 与 `maxPosition` 关系提示）。
3. **Retreat 与 `SideFillBreaker` 机制**：retreat 只对加仓方向 MM 成交、改「离当前 mid 防御距离随时间衰减并按 delta util 缩放」+ 偏离安全护栏；`SideFillBreaker` 净加仓手数 `add_qty`、反侧抵扣、只停加仓侧保留减仓侧、MM 源过滤与实盘单调钟（**线上 5 数值不动**）；UI 桥加 `quote_block_reason` 与各停报剩余时间。
4. **撤单与频控时钟**：MM 重试按 `stra_cancel` 真实 `ok` 记账；zombie 按 id 降频守护 + 限域 MM 撤单替代跨源 `cancel_all` + zombie halt 幂等驱动 Quoter `cancelAll`；`REJECTED_LIVE` 保持托管指数退避；本地空 localid 拒发退避与尝试频控；错误计数改方向/窗口口径保护试探期；实盘超时/宽限/频控统一 `steadyNowMs` 与回测 replay 模式显式分离；撤单平滑配额与三轨频控独立计量。
5. **风控恢复与硬顶闭环**：锁板/单边 `preCheck` 早退前先撤存量并继续维护锚与盯市，修 `_price_stale` timer 心跳；taker 按实际成交/在途驱动冷却；`_forceFlatPass` 在途扣减含 grace 内 pending；受控人工恢复 IRREVERSIBLE 完整入口；`onChannelReady` 恢复走预算/PnL 门；`exitToQuoting` 不抹 `ERROR`；`canRecover` 持仓门对齐 `maxPosition`；非完整重启日亏恒等式不得标锚有效（或按批准持久化 BOD/现金流账本）+ `tdate` 日切兜底。
6. **信号活输入链**：TradeFlow `totalvolume` 差分约束与每拍时间 prune；OFI/Trade/Book `valid` 真实传播；`Vol` gap 清 `vol_tier` 且 `should_pause` 查 `valid`；信号时间戳统一连续域与跨节 IC reset；`loadConfig` 失败与旧扁平 schema fail-closed。

### 阶段 3：P2/P3 模型质量、跨合约传导、毒性重构与工程收尾
1. 权重框架与归一化修复（`consistency_boost` 多数派不劣于少数派、`w_base=0` 不抬 floor、单源 consistency 保守、p95 预热过渡平滑、相关信号组权重上限）；清理或接通 placebo 参数（UI 隐藏/标记废弃死热参但不动枚举槽序以兼容快照）；OFI `window` 上限与构造走 `setConfig`。
2. 非 anchor 随 anchor 跳价的保护性撤单/重定价（先撤逆向侧或全撤后小流量灰度）；LeadLag `window` 生效与短半衰期衰减、`maxAgeMs` 注释修正；`CorrelationManager` 精简为同品种跨期并省死计算、`smoothUpdateHedgeRatio` EMA 与 `_agg_dirty` 修复。
3. 毒性 per-code 化、Realized 固定 horizon/母单聚合/周期刷新/真衰减、VPIN `while` 闭桶 + BVC + 自适应桶、shadow 真 VPIN 观测与脚本修复，跑 1–2 周影子标定后再决定是否上以元防护为底的 `enter p99 / exit p95` 分级保护，并把硬停总开关做成安全热参。
4. `BilateralQuoteStats` 全天/段内累加器分离（保留新字段名平滑下游）、回测强制 `useAsyncArbThread=false` 双保险、`useBilateralQuote=true` loader fail-closed；不拆 `_cb_mtx` 前提下把告警广播、慢日志与跨模块回调移出自旋锁/大锁长临界区、自旋锁改 TTAS 并加超阈值 `yield`、`monotonicNowMs` 时钟函数缓存减少自旋内 `std::mutex` 竞争。

---

## 十、验证体系与北极星指标

### 10.1 单元测试与故障注入（补齐回测盲区）
1. **同步/乱序 mock `IUftStraCtx`（不用 `UftMocker`）**：在 `stra_*` 函数体内同步回调 `on_entrust(false)` / `on_order` / `on_trade`；覆盖 `order→trade` 与 `trade→order` 全排列、多子单 `{totalQty}` 拆分（有/无首帧 ack）、部分发送失败；断言所有账本终态无残留、同档无双活单、pending 不双计、无假 `shadow_stale`、closeout 拒单不误进 MM 错误计数。
2. **严格今昨桶 mock 柜台**：对 `CM_CoverToday` 模拟今/昨桶独立校验（策略代码本身不读任何错误码，只看 localid 与 bool），测纯今、纯昨、昨 3 今 7 混合、halt/非 halt 下收敛性。
3. **三时钟独立注入**：分别推进业务 `replay_ms`、墙钟 `wall_ms`、单调 `steady_ms`，测试断流、积压快进、时间回退下撤单超时/退避/频控窗口与 cooldown 的确定行为；注入「20:40 启动跨午夜到次日 09:00 无 `on_session_begin`」序列验证隔夜重置兜底。
4. **VPIN/Realized 专项**：单切片 1200 手 / 桶 50 断言立即闭 24 桶余量 0；BVC 后分布不再二值饱和；无新成交时 Realized 到期刷新与超窗清零不自锁；跨 A/B 两合约验证互不污染；simultaneous fills 聚合与手数加权验证。

### 10.2 回测与构建纪律
- Linux 原生 ext4 全新/全量 Release 构建，改公共头后同步重编所有 `test_*`；基线与变体在固定 `time(NULL)` shim 或固定种子下各跑多轮（≥5 次）报中位数与分位区间，两组内部先验证逐字节可复现；
- 明确回测只负责验证逐 tick 路径（SpreadOptimizer/PolicyChain/retreat 逐 tick/静态参数/下一 tick 风控）；实盘事件补挂、同步回放与 zombie 由确定性 mock 单测和线上 shadow 验证，不用回测笔数差强行否决正确的实盘补挂。

### 10.3 上线灰度与核心观测指标（先看结构健康，再看 PnL）
- **报价占空比**：每合约交易时段内合格双边在场时长占比（配合修好的统计与桥快照），识别「`qphase=NORMAL` 但实际不报价」时长；
- **拒单与停报**：`on_entrust(false)` 速率、本地空 localid 尝试次数、`ERROR` 停报时长占比（目标 <1%）、`side_pause`/`zombie`/`max_pos` 各自触发次数与累计时长（推 UI 可见）；
- **逆向选择与库存效率**：成交后 `+1s/+5s/+10s` 市场 mid signed markout、`delta` 超软限（util>0.8）驻留时间、`force_obligation` 方向与实际库存反向的比例（修 `projected` 后趋近 0）、`|position|>maxPosition` 持续时长与 taker 收敛耗时；
- **Closeout 质量**：触发到 COMPLETED 总耗时、追价轮次与滑点分布、收盘残余手数与 `CLOSEOUT_FAILED_FINAL` 对应率（目标：凡收盘未平完 100% 有告警）；
- **订单与流控健康**：`stra_cancel` 同步 false 率、pending_cancel 停留时长 p99/max（单调钟）、zombie 重探波及非 MM 单数量（目标 0）、单 localid 撤拒频率（>30 次/分立即告警）、10s 撤单峰值与报撤比；
- **跨合约保护收益**：anchor 跳幅 ≥3t 且非 anchor ≥1s 无 tick 的片段内，非 anchor 被成交手数与 adverse markout（衡量跨合约保护撤单避免的损失是否大于多撤单损失）；
- **影子保护净价值**（毒性开启硬停前必算）：`避免的 adverse markout 损失 − 错失的正常双边 spread capture` 是否显著为正，且模拟暂停占空比落在目标区间（如日均可选区间 0.5%–3%）。


---

## 附录 A（2026-12-26 与用户讨论后补记）：`useBilateralQuote` 原生 quote 语义与 Esunny 网关实证

1. **概念澄清**：`useBilateralQuote` 控制的是「走柜台原生双边报价接口（`stra_quote` → `quoteInsert`），还是走两笔普通单边订单（`stra_buy`/`stra_sell`）实现买卖双边挂单」。**`useBilateralQuote=false` 不代表只做单边**，线上当前就是用普通买卖单同时挂双边（L0 买卖各 1 手 scout、L1 买卖各 10 手义务）。
2. **用户架构判断确认成立**：
   - 没有做市/报价资格时原生 quote 会被柜台/交易所拒绝，只能用普通单；
   - 存在一边被 block 时，原生一对报价接口无法表达「单边不挂」，只能回退普通单挂没被 block 的一侧。
3. **线上 Esunny 网关源码实证**（`TraderEsunny.cpp:1762-1885` + `EsunnyQuoteState.cpp:8-37`）：
   - Esunny 原生报价接口为 **`ReqOfferInsertNew`**（`DstarApiReqOfferInsertNewField`）；
   - `validateQuoteQuantityU16` 要求每腿手数为 **`1.0~65535.0` 整数**——**任何一边 0 手在本地校验即被拒**，故「一边 block 一边挂」原生接口做不到；
   - `requiresEqualQuoteQuantity`：**CZCE/SHFE/DCE/GFEX 强制买卖两腿手数相等**（INE/CFFEX 允许不等量）→ MA 与未来 SHFE 品种无法用原生 quote 做非对称数量偏移，也无法支持不同层不同手数（scout 1 手 vs obligation 10 手）；
   - `validateQuotePrices` 要求 `bid > 0 && ask > 0 && bid < ask`；
   - `TraderAdapter::quote` 把两腿 offset 均硬编码为 `WOT_OPEN`（`TraderAdapter.cpp:1782,1790`），持空买腿不能平空；
   - `quoteInsertImpl` 写死 `req.ReplaceId = DSTAR_API_REPLACE_NORMAL`（`TraderEsunny.cpp:1847` 注释 `v1 never assumes native replace`），**不用柜台原生顶单替换旧报价**；而 `FutuQuoter.cpp:341-350` 路径 A 只标旧 id pending 不发 `stra_cancel`，直接指望顶单撤旧 → 在 Esunny 下会新旧报价叠单；
   - `TraderEsunny::quoteAction`（`:1868`）注释说明 Esunny 无独立 quote 撤单 API，实际用 `ReqOrderDelete` 按 OrderId 撤；
   - 叠加框架 `UftStraContext::stra_quote` 返回 `{localId, localId}` 同号导致 Quoter ask 槽登记失败，路径 A 必须保持关闭（建议 loader fail-closed 禁止 `true`）。

## 附录 B（2026-12-26 与用户讨论后补记）：废除 HaltGate mode、收敛单一合理门禁的共识方向

用户指示：「haltgate 等等是否可以重构简化，废除 haltgate model，直接按照默认模式重构，当然首先要保证这个模式合理，不一定就是 legacy，其他方向认可」。

1. **结论**：可以且应当废除 `HaltGateMode` 三档开关和进程级 `static _mode`，但**最合理的单一默认模式既不是原样照抄 `legacy`，也不是 `union/bits`**，而是：
   - 以现有 `canQuoteForCode` 的**按合约隔离**逻辑为基底；
   - 用**一个无状态纯函数 `evaluateQuoteGate(code)`** 统一求值并输出结构化结果 `{allow_bid, allow_ask, cancel_bid, cancel_ask, QuoteBlockReason reason}`；
   - **把「能否挂新单」与「是否撤存量单」分成两维**，使逐 tick 报价 `processQuoting` 与事件补挂 `requoteAfterFill` 走同一裁决（消除当前 `requoteAfterFill` 对超 `maxPosition`/zombie 只 return 不撤存量、以及 zombie 合约兄弟 MM 单漏撤的缺陷）；
   - **彻底删除 `HaltReasons` 有状态影子位图双写与 `sampleHaltShadow`**（UI 和日志要展示原因时直接实时调 `evaluateQuoteGate` 获取，从数学上杜绝「实际停报但 UI/位图显示 NORMAL」）；
   - 顺带合并 `RM` 与 `TradingState` 双份 `_long_blocked`/`_short_blocked`（统一由 `TradingState` 存储，RM 方法委托），并把原本「置了位报价门却不读」的 `pauseQuoting()` 纳入统一门禁（已核实其生命周期成对清理、现有置位点均已处停报态，现网行为无额外误伤）。
2. **相对当前 `legacy` 的有意差异（均为已审计确认的缺陷修正）**：① 事件补挂与入口对 `halt_quoting`/zombie halt 立即撤存量；② `_pause_quoting_codes` 与 `isQuotingPaused()` 统一入门禁；③ 健康合约 B 的 STALE 撤单维护不再被兄弟合约全局 `qphase` 镜像株连关闭；④ 方向软禁双源合一。其余逐 tick 价格/手数公式与 `TradingState` CAS 相位转移逻辑保持不变。
3. **计划状态**：详细分文件修改清单、测试同步与验收判据已按模块规则**纯追加写入 `src/WtFutuCore/AGENTS.md`**（标记「待用户最终确认本计划后执行」）。当前**未修改任何代码**，线上配置中的 `haltGate.mode` 键将做兼容读取（防 ConfigAudit 报 unknown）但不再切换门禁模式。


---

## 附录 C（2026-12-26）：HaltGate 门禁纯化 V3 与 `useBilateralQuote` 锁死实施及验证报告

用户复核并确认「按照 V3 版本执行」后，已在本地完成实施与全量验证（**未 commit/push、未动线上配置/文件/进程**）。完整逐条执行清单与两处保守裁定记录见 `src/WtFutuCore/AGENTS.md` 末尾《执行与验证记录 V3 实施完成》。

### C.1 核心变更摘要
1. **废模式、删影子双写**：删除 `HaltGate.h`、`HaltReason.h`（以及 `HaltGateMode` 三档开关、进程级 `static _mode`、`HaltReasons` 位图及全部 `mirrorQPhase`/`_hrRaise`/`_hrClear`/`setHaltReasons`/`sampleHaltShadow`/`halt_shadow` KPI）。新增纯无状态头 `QuoteGate.h` 与唯一门禁 `StrategyCoordinator::evaluateQuoteGate(code)`（`can_quote` / `cancel_mm` / `QuoteBlockReason` 三字段纯 POD 输出）。
2. **防自锁与纯度保证**：`_pause_quoting_codes` 不进 tick 入口 gate（保留 `requoteAfterFill` 原位单独判，杜绝 `SpreadOptimizer` 不再重算导致 `erase` 不可达的自锁永久停报）；gate 绝不内部调用 `checkPreTradePosition` 或 `checkRateLimits`（不偷 `log_soft` 软告警预算、不触发 `ORDER_RATE` WARN 节流、不改滑窗）；休市/break、closeout、频控、时段门全部留各入口原行原位且维持只停新不越权撤单；单边 `long_blocked/short_blocked` 只作用 `:1610-1611` 的 `allow_bid/allow_ask`，绝不整轮停健康对侧。
3. **4 处明示行为差异（除此之外无暗改）**：① zombie 合约 tick 与事件入口立即撤存量 MM 单；② 事件补挂在 `maxPosition halt` 与 `side_pause` 补撤 MM 存量；③ 健康合约 B 的 STALE 撤单维护不被兄弟合约 A 的全局 `MARKET/TOXICITY` 镜像株连（同时保留外层 closeout 守卫）；④ `isQuotingPaused()` 纳入统一门禁（现网可达置位均已被其它门拦截，线上零额外影响）。
4. **A/B 简化落地**：不可达 `:1457-1461`、`:1670` 重复查询、`canQuoteForCode`、三个零调用包装、`TradingState` 整套 `setExternalLocking`/`_writer_tid`/`_check_writer_thread` 调试残留（含 `UftFutuMmStrategy.cpp` 两处调用）、closeout 子集冗余 OR（数学恒等化简并少拿一次锁）全部清除；方向软禁合并为 `TradingState` 单源（RM 内部 6 个私有访问器承接所有读写，内部 0 直摸本地成员，裸 RM 单测回退本地成员）；`exitToQuoting` 补清 `_error_origin`。
5. **`useBilateralQuote` fail-closed**：loader 改为 `if (_config.quoting.use_bilateral_quote) return false`，彻底关闭原 `obligationLevel=0` 组合放行漏洞；键读取保留防 ConfigAudit unknown；`FutuQuoter` 路径 A 代码保留不删，既有单测零改动全过。

### C.2 验证结果
| 项目 | 基线 `HEAD c057ddc6` | V3 实施版 | 结论 |
|---|---|---|---|
| ext4 全新 Release 构建 | rc=0（`/root/v3_ab/base/build`） | rc=0（`/root/v3_ab/v3/build`） | 生产库/回测/三个测试目标/存储库全量重编通过 |
| `TestUnits` | 493 / 493（rc=0） | **495 / 495（rc=0）** | 净增 2 个用例（删 13 旧位图/影子、增 15 新） |
| `TestUnitsCore` / `TestUnitsUft` | —（框架未动） | **52 / 52**；**35 / 35** | 全绿 |
| Python pytest | —（Python 未动） | UI **16/16**；ops **49/49** | 全绿 |
| 静态红线 | — | 框架 0 diff；0 `pre_settle`；0 错误码解析；0 伪造 `on_entrust`；`_cb_mtx`/线上 `maxConsecutiveSameSide`/yaml 零动 | 通过 |
| `CONFIG-AUDIT`（回测启动汇总） | `coordinator.yaml`: `present=115 read=95 unknown=0 read_missing=1` | **逐项数字完全相同**（另两源也完全相同），`unknown=0` | `haltGate.mode` 兼容读取零审计漂移 |

### C.3 回测 A/B 结果与精确归因（固定时钟 `full_clock2_a.so` + `WT_BT_SEED=42`，`ec_native3_1d.yaml`，两边各 2 次独立运行）
- **可重复性**：基线与 V3 各自的 2 次运行，四个结果 CSV 的 sha256 均 **100% 一致**。
- **期末状态与全部成交经济要素完全一致**：跨基线/V3 的 **`funds.csv` 与 `positions.csv` sha256 完全一致**；全天 **1500 个成交毫秒全部满足「按 `(code, time, direct, action, price)` 聚合后的手数 100% 相等」**（总成交 `3969` 手、总手续费 `27386.1`、`closes` 聚合手数均相同）。
- **表面 CSV 行级 sha 差异的唯一来源**：`trades.csv` 行数 3037 vs 3040，源于 `14:00:09.000`、`14:21:49.500`、`14:36:53.500` 三个时刻的同刻同价同向平仓回报被拆成「两行 1 手 vs 一行 2 手」（或相邻同刻 `OPEN`/`CLOSET` 顺序互换），进而改变 `closes.csv` 的局部配对顺序。策略 info 日志逐文件 diff 显示差异也全部是同毫秒回报次序（终值完全相等）。
- **根因归属（符合预期，非隐藏回归）**：当日 13:55–14:15 等窗口策略多次处于 `qphase_market=true market_set=1`（集合内 A 暂停、全局镜像 `qphase=MARKET`、部分 B 合约不在集合内）。基线 STALE 维护用全局 `_trading_state->canQuote()`（要求 `qphase==NORMAL`）把健康 B 的 STALE 检查一并关闭；V3 按 V3 明示差异③改用本合约 `evaluateQuoteGate(code).can_quote`，健康 B 继续正常做 STALE 撤单维护（叠加差异①②撤单补齐），从而改变同毫秒批次内撤单/回报派发顺序，但全天未改变任何一笔成交的价格、时刻、方向、数量与盈亏总额。
- **retreat 与 UI 未混入**：本批未改任何 retreat 公式/时序、未改 UI 桥或前端。retreat 专项修正（`recordFill` 时序、存量 sticky 豁免、`maxPriceDeviation` 超界取舍与参数）及 UI `quote_block_reason` 展示作为后续独立批次另行报批。


---

## 完成与验证记录：A / B1 / B2 三报价内核重构 + Scout 插件 + UFT 双 localid 报价配对（2026-12-27 执行批次）

> 边界遵守：本批全程**未 commit、未 push、未部署线上、未改动线上配置/文件/进程**；`HEAD == origin/master == 8fdb528c5e0c182914798da52b745007de83267b`。仅修改 `src/WtFutuCore/`、`src/TestUnits/` 及用户明确授权的 `src/WtUftCore` quote 配对代码；`src/WtCore`、`src/TraderEsunny`、`src/TraderCTP`、`src/Includes/IUftStraCtx.h` 零改动，`TraderAdapter::doEntrust` 函数体与 HEAD 逐字节一致，`DSTAR_API_REPLACE_NORMAL` 保持不变。

### 1. 落地清单
1. **三模式枚举与内钳纯函数**（新增 `src/WtFutuCore/QuoteMode.h`）：`QuoteMode::A/B1/B2`；`parseQuoteModeString` 严格精确解析（去首尾空白后只收 `A`/`B1`/`B2`，拒绝 `legacy`/空串/`B3`/`b1`）；`computeObligationBand` 在整数 tick 空间计算内钳报价对，保证 `bid < ask`、全宽 `<= W_target`、防穿市场对手价（`bid<=best_ask-t`、`ask>=best_bid+t`）与涨跌停约束，超宽时按 `prefer_tighten_ask`（库存方向）优先向促减仓侧收紧，无合法区间返回 `valid=false`。
2. **Quoter 彻底重构（无 legacy、无混排）**：`FutuQuoter.h/.cpp` 主门面按 `quote_mode` 分发；原 `obligation_level` 混排与旧 Path A 删除（`use_bilateral_quote`/`obligation_level` 从 `QuoterConfig`/`FutuQuoter` 移除；loader 中保留键读取审计，配 `useBilateralQuote: true` 仍 fail-closed 拒绝并提示改用 `quoteMode: "A"`，`quoteMode` 缺省 `B1`）。
   - `FutuQuoterB1.cpp`：单层主義务对（槽位 `_ob_bid_level`/`_ob_ask_level`），运行时直读 `_cfg.base_qty`（热参实时生效，不低于 `min_valid_qty`/`obligation_min_qty` 整数手）；`ObligationBand` 内钳（不受 `maxPriceDeviation` 缩手数影响）；双阈值滞回 `keep_ok`（深度 `min_valid_qty` + 正价差全宽 `<= W_max` + 两侧价距内钳目标带偏离 `<= drift=max(1,(W_max-W_target)*0.5)` 跳，`band` 瞬时无效不强撤）；B+ 先撤后挂（槽 `order_ids` 清空才挂新）、失配优先只撤改失配侧；风控甲（`allow=false`/`pending_drain`/`verdict` halt/side_pause 照常抑制或停报，计入豁免）。
   - `FutuQuoterB2.cpp`：纯多层自由报价（`computeQty(level)` 无 `scoutQty` 截断），保留库存 util 衰减、`block_add`、`force_*_obligation` 自由层退场、allow 单边清 0，允许单边挂单；挂单硬防穿对手价与 `bid<ask` 自清零保护。
   - `FutuQuoterNativeA.cpp`：原生报价对状态机 `IDLE -> WORKING -> CANCEL_PENDING -> IDLE`；统一双腿等量 `Q`（≥`base_qty` 且 ≥`min_valid_qty` 整数手）；`CANCEL_PENDING` 双腿终态确认前绝不叠挂新对、按 `quote_cancel_retry_ms`（默认 500ms）节流重试撤；`WORKING` 一腿单独终态立即撤剩余整对；`quote_min_interval_ms`（默认 200ms）发对限速 + 失败/非法同号 `{L,L}` 尽力 `stra_cancel_quote` 并指数退避（500→10000ms 封顶）；腿 ID 只放私有 `_nq_tracked_lids`（只保留当前活跃对 2 个 ID）经 `isMyOrder` 路由 `onOrder`，**不进 `UnifiedOrderTracker` 普通 MM 池**；`cancelAll`/`cancelSide` 在模式 A 下统一走 `stra_cancel_quote` 整对撤。`useBilateralQuote()` 保留返回 `_cfg.quote_mode == QuoteMode::A` 兼容外部只读查询。
3. **Scout 探测插件**（`FutuQuoterScout.cpp`，本批仅对 `B1` 开放；`B2+scoutEnabled:true` 与 `A+scoutEnabled:true` loader 拒绝）：
   - 独立槽位 `_scout_bid_level`/`_scout_ask_level`（`level_index=200` 注册 tracker，`OrderLevelInfo.kind` 区分 `KIND_B2_LEVEL=0`/`KIND_B1_OBLIGATION=1`/`KIND_SCOUT=2`）；固定 `scoutQty` 手数不衰减；不进入 B1 主義务对快照统计。
   - 价格包络严格夹在自家实时主義务对向价之内且与对手价保持安全间隔，新发前显式 `tracker->checkSelfTrade(...).has_risk` 检查；盘口逆向超 `scoutMoveCancelTicks`、掉出包络立即快撤（快撤不被预算/间隔延迟）；成交回调 `onScoutFillCancelObligation` 返回 true 跳过上段通用补挂，默认 `scoutEscalateMain=false` 只快撤 scout 不撤主義务对，置 true 才连动撤同侧主義务。
   - 撤单窗口使用率超 `scoutCancelBudgetRatio` 只暂停新发 scout；新增 `FutuRiskMonitor::getCancelWindowUsageRatio()` 纯只读接口（只锁 `_rate_lock` 读 `_cancel_times.size()`，`max_c==0` 返回 0，不剪窗不写节流戳），由 `FutuModuleAssembler` 注入 `setCancelWindowUsageFn`。
4. **配置校验链**：`UftFutuMmStrategy.h` `FutuQuotingConfig` 增加 `quote_mode` 与 scout/内钳/模式 A 节奏字段；`FutuConfigLoader.cpp` 严格校验 `quoteMode`（非法值 `load` 返回 false）、`A/B1` 显式 `obligationMinQty` 时要求 `baseQty >= obligationMinQty`（未显式配 `obligationMinQty` 的极简配置收敛默认阈值 `min(baseQty, 默认10)` 防默认值误伤）、`obligationMaxSpreadTicks >= 2`、`obligTargetSpreadTicks` 为 0(自动 `max(1, floor(W_max*0.6))`) 或 `1..W_max-1`、scout 子参数范围；模式专属键按需读取减少 READ-MISSING；权威样例 `config/config.yaml` 加 `quoteMode: B1`。
5. **retreat 去污染与时序修复**（`SelfTradeCalibrator.h/.cpp`、`FutuRuntimeOps.cpp`）：`recordFill` 新增默认参数 `int retreat_anchor_mask = 3`（bit0 买锚、bit1 卖锚，默认 3 兼容直调），`fill_history` 全量保留毒性校准；`processTradeFill` 中 `recordFill` 前移到补挂决策前，锚掩码只对 MM 自有成交（`matched_mm_quoter`）且按成交前净仓方向给值（净多 `pos_prefill>=0` 只买成交写买锚、净空 `pos_prefill<=0` 只卖成交写卖锚，减仓成交与非 MM 成交给对应 0 掩码），通用补挂/回测深度撤单块加 `matched_mm_quoter` 门控。
6. **`BilateralQuoteStats` 重写与后置采样**：单调锚点 `accrueUntil`（同秒 `delta=0` 只更新状态、静默间隙 `>120s` 不虚计双边）；构造函数初始化全部基线成员（首轮单测曾抓出漏初始化 `_section_start_units` 等基线字段，已修复并有回归测试）；`flushSection` 只推进段基线不清 `_total_bilateral_units`、不打断 `_is_bilateral`；`update(..., risk_exempt=true)` 风控豁免段单独累计 `_risk_pause_units`（`riskp=` 字段）且不污染 `inv` 质量计数；宽度判据加 `1e-9` epsilon、`cov` 数学钳 `<=1`；`makeSnapshotString` 保留原前缀字段顺序兼容 `sscanf`。`FutuQuoter::refreshQuotes` 改为发撤完成后后置采样，Coordinators 休市/break/closeout/门禁/暂停等早退调 `recordRiskExemptSample`。另修 B2 快照改逐层调 `computeLevelLiveStatsUnlocked` 实时读 tracker 非 pending 量/价（原先读缓存 `level.qty` 会把刚发撤未确认的旧档量算进加权，回测出现 5 次瞬时 `inv_crossed`，改后降为 0 且 B2 成交 sha 不变）。
7. **UFT 双 localid 报价配对**（仅 quote 代码）：`TraderAdapter::quote` 返回值改 `std::pair<uint32_t,uint32_t>`，分配两个独立 localid 与各自 `UserTag`（`{pattern}.{lid}`）、共享 `quoteEntrustID`；`_quote_pairs_by_key`/`_quote_pair_key_by_lid` 在独立 `_mtx_quotes`（`std::mutex`）下维护（不嵌套 `_orders` 锁、不在锁内调 API）；`onPushOrder` 更新 quote 腿终态并在双腿终态后清配对映射；`cancelQuote` 用配对记录 `quoteEntrustID`+`WAF_CANCEL` 调 `quoteAction`（单腿终态从 `_orders` 移除后仍可撤）；普通 `cancel` 命中 quote 腿路由 `cancelQuote`，`cancelAll` 跳过 quote 腿并对每对只撤一次、返回 1 个代表 ID；`quote` 同步拒发回滚双腿 undone 预留。`UftStraContext::stra_quote` 对两个 localid 分别 `registerOrder` 并返回 `{bidLid, askLid}`。`TraderAdapter.h` 保持原 CRLF 行尾零噪音 diff。

### 2. 验证结果（Linux 原生 ext4 独立源码树 `/root/qmode_rel/src`、构建目录 `/root/qmode_rel_build` 全量 Release 构建；进程重启后复核通过）
- **C++ 单测**（日志持久化于 `/root/qm_verify_logs/`）：
  - `TestUnits`：**506/506 通过**（基线 495 + 新增 11 条，含 `test_quote_modes.cpp` 5000 组伪随机内钳性质测试、B1/B2/A/scout/统计/retreat 掩码测试、loader 模式契约测试；同步适配存量测试配置夹具）。进程重启后再次运行仍 **506/506 rc=0**。
  - `TestUnitsCore`：**52/52 通过**（重启后复跑 **52/52**）。
  - `TestUnitsUft`：**37/37 通过**（新增 2 条 `UftQuotePairContract` 双 localid 配对测试连跑 **100 次 100% 通过**；含 `adapter.release()` 的最终二进制重启后复跑 **37/37 rc=0**）。
  - 生产目标 `WtBtRunner`、`WtUftRunner`、`libWtFutuCore.so`、`libWtUftCore.so` 均在本构建树编译链接通过（`WtUftRunner` 于重启后补编验证 rc=0）。
- **TestUnitsUft 既有并发测试非 ASan 偶发 abort 的如实披露（非本次引入，未越权修改）**：
  - 非 ASan Release 全量二进制跑多次时，约 15% 概率在 `ReviewTraderAdapter.ConcurrentRejectStrictOrderExactlyOnceAcrossSinks`（4 线程并发 `onRspEntrust`/`onPushOrder` 压测，执行顺序在我们追加的 `UftQuotePairContract` **之前**）触发 glibc `malloc(): invalid next size` / SIGABRT。
  - **基线对照证据**：未改动的 `8fdb528c` 构建 `/root/v3_ab/v3/.../TestUnitsUft` 全量跑 10 次也有 2 次在同一用例同错崩溃，更早基线 `/root/v3_ab/base/...` 也是 2/10 同错崩溃；本轮新二进制统计 20 次中 17 次完整 37/37 通过、3 次同点 abort，过滤跑 `ReviewTraderAdapter.*` 20 次及 ASan（`detect_leaks=0`）全量连跑 **15/15 全零错误**。根因在基线非 quote 并发回报路径/堆使用，超出本次授权修改范围（`doEntrust`/`onRspEntrust` 禁改），故保持原样不掩盖，留待用户另行授权排查。
- **Python 测试**（无编译负载、`PYTHONDONTWRITEBYTECODE=1 -p no:cacheprovider`）：UI `test_hotparam_api.py` **16/16 通过**；`test_ops_scripts.py` **49/49 通过**。（首轮曾在 `-j8` 编译高负载下偶发 1 条超时断连，单独/干净环境复跑全绿。）
- **固定时钟/种子回测**（`LD_PRELOAD=full_clock2_a.so` + `WT_BT_SEED=42`，模板 `/root/audit_bt_base/ec_native3_1d.yaml` 交易日 `20260608`，每边整套同源 `WtBtRunner`+`libWtFutuCore.so`+`libWtUftCore.so`+存储库，跑于持久盘 `/root/bt_qm2_*`；CSV 重启后重算 sha 复核）：
  - 5 组全部 `rc=0`，2 次重复运行 `trades.csv`/`closes.csv`/`funds.csv`/`positions.csv` 的 **sha256 两两 100% 一致**（`det_all=True`）；`CONFIG-AUDIT` 三个配置源（`config.yaml@uft`、`coordinator.yaml`、`spread_arbitrage.yaml`）全部 **`unknown=0`**。
  - 各组相互区分的实测结果（末行 `funds.csv` 中 `dynbalance = closeprofit + positionprofit - fee` 为**当日净盈亏**，非账户净值；末段统计为 `INE.ec.ec2609` 14:45 `type=section`）：

| 组别 | 成交笔数 | 当日净盈亏(元) | ec2609 session 双边 ratio | ec2609 末段 cov | 末段 inv(空/缺买/缺卖/交叉/超宽) | riskp(s) |
|---|---:|---:|---:|---:|---|---:|
| 旧 V3 基线(`8fdb528c`, 原 yaml 混排 obligationLevel=1) | 3040 | -174,036.10 | 0.228593 | 0.684257 | 698,1548,1186,0,545 | (旧格式无) |
| 新内核**缺省 B1**（原 yaml 一字不改） | 4882 | -473,686.50 | 0.728593 | 0.774723 | 1635,4562,2706,**0,0** | 261 |
| 新内核 B1 + scout（`scoutOffsetTicks=0`） | 6453 | -548,211.40 | 0.730815 | 0.769845 | 1836,5419,2795,**0,0** | 265 |
| 新内核 B2 自由多层 | 5828 | -458,194.10 | 0.326074 | 0.512639 | 6247,4523,13545,**0**,408 | 275 |
| 新内核 A 原生报价（回测经 `UftMocker` 普通单模拟撮合） | 4961 | -414,203.30 | 0.837852 | 0.909091 | 1888,1323,95,**0,0** | 261 |

  - **回测解读与风险如实说明**：
    1) 义务内钳与统计修复效果明确：B1 超宽 `inv_spread_wide` 从旧基线 **545 → 0**、自身交叉 `0`，session 双边比 **22.86% → 72.86%**，且 `cov` 不再因 flush 失真跳变、新增 `riskp` 独立列示；缺省 B1 原 yaml 不填 `quoteMode` 即按 B1 运行且 `unknown=0`（仅未显式写新可选键产生默认回退 `READ-MISSING` 提示，不影响运行）。
    2) 该模板对应 `2026-06-08` EC 从 3710.5 单边涨至 3900+ 的**强上涨趋势日**：均值回归做市逆趋势成交增多，所有组当日净盈亏均为负（旧基线 -17.4 万，新 B1 满手数义务报价成交更勤、库存逆势敞口与手续费更高，当日净盈亏 -47.4 万）。**本次回测证明的是模式隔离、状态机/内钳逻辑、确定性与统计正确性，不代表盈利改善**；B1 在线上强趋势日的逆势成交与库存风险必须靠既有 `maxDelta`/库存风控/撤单预算/`quoteGate` 约束，上线后需重点盯盘观察。
    3) 模式 A 回测通过 `UftMocker::stra_quote`（内部以普通买卖单模拟、返回两个不同 localid）验证了状态机、腿终态路由与撤补节奏，**不代表实盘交易所原生 quote 撮合优先级或 Esunny 柜台实测表现**；实盘模式 A 上线前仍需仿真/柜台环境单独验证 `quoteInsert`/`quoteAction` 配对回报。

### 3. 线上切换与部署要求（本次未执行，供后续报批参考）
- **整包原子部署**：本批改了 `libWtUftCore.so`（`TraderAdapter` 类布局变更，仅 `libWtUftCore.so` 内部 `TraderAdapter.cpp`/`UftStraContext.cpp`/`WtUftEngine.cpp` 引用）与 `libWtFutuCore.so`；`IUftStraCtx` 虚表未变。上线必须使用 `scripts/deployment/build_futu_release.sh` 在 Linux 原生 ext4 全量重建并按标准 **5 件套**（`WtUftRunner`、`libWtUftCore.so`、`uft/libWtFutuCore.so`、`traders/libTraderEsunny.so`、`parsers/libParserEsunny.so`）在 `WtUftRunner` 进程完全停止后**整包原子同批替换**，严禁在线热覆盖或只替换单个策略 so。
- **上线前配置核对**：线上缺省即 `B1`（确认线上期望 `B1` 已获用户拍板）；确认 `useBilateralQuote: false`（若线上残留 `true` 会启动拒绝）；若省略 `quoteMode` 建议显式写 `quoteMode: B1` 以消除 `READ-MISSING` 审计提示；确认线上 `baseQty`/`obligationMinQty`/`obligationMaxSpreadTicks` 满足上述强校验，避免启动 fail-closed。
- **过程插曲记录（已纠正且不影响最终产物）**：调试回测脚本时曾因外层 Python 漏 `import os` 及旧脚本重复生成 `quoting:` 键，误跑过一批 4 组全相同的无效配置（`/root/bt_qm_*`），定位后已修正脚本重跑 5 组有效对照并**彻底删除**那 8 个误导性旧回测目录，仅保留经重启后 sha 复核的 `/root/bt_qm2_*` 有效产物。
