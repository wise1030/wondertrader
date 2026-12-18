# WtOptionCore `quote` / `buy_sell` 双模式报价设计（实施版 v2）

> 本文档是后续实施的**唯一有效版本**。早期 G1–G8、H1–H6、F1–F5、R1–R13 的复核过程已由本文吸收；如旧修订记录与本文冲突，以本文为准。
>
> 本轮仅修订设计，尚未实施 `quoting_mode`、双 localid、pair OQM 或柜台修复。

- **初稿日期**：2026-12-13
- **实施版收敛**：2026-12-17
- **实施状态**：2026-12-17 已按本版实施 v1 代码；生产默认仍为 `buy_sell`，未在任何配置开启 `quote`
- **已验证（2026-12-17）**：Linux ext4 Release 构建 `WtCore/WtOptionCore/TraderCTP/TraderEsunny/WtUftCore/WtBtRunner/WtDataStorage` 通过；`test_oqm_config_loader`、`test_order_gateway`、`test_quote_pair_lifecycle`、`test_enhancements`、`test_live_pressure_fixes`、`test_ctg_retry_closure`、`test_esunny_quote_state` 全绿；`scripts/check_abi_headers.py` 通过；`configbt_option_replay.yaml` 四日回放完成，`default.golden` structural diff 为空，HARD runtime error=0。CTP 首回报前撤单、0/0 子单映射与显式 Bid/AskOrderRef 仍属阶段二生产柜台实测项
- **源码基线**：`16396739`
- **当前生产原则**：继续使用 `buy_sell`；未完成离线门禁和目标柜台实测前，不得开启 `quote`
- **证据边界**：结论来自当前源码、CTP 6.3.15 / Esunny V10 SDK 头文件及 `src/WtQuoteProbe` 历史日志。历史日志不能替代目标交易所、品种和柜台的完整实测

---

## 0. 最终决策

| 主题 | 最终决策 |
|---|---|
| 配置 | `orderManager.option.quoting_mode` 与 `orderManager.future.quoting_mode` 均支持 `quote / buy_sell` |
| 期货做市 | 与期权同等支持；期货在 `quote` 模式下也走成对 `stra_quote`，不得再用“非期权”硬编码拒发 |
| 能力判断 | 不增加 `supportsQuote()` 或任何运行时能力探测；配置 `quote` 是操作员已完成目标柜台、交易所、品种实测的声明 |
| 失败语义 | `quote` 模式禁止自动 fallback 到普通买卖单；同步失败、异步拒单、通道未就绪均拒发并告警 |
| 普通减仓 | `QM_CLOSE` 等减险动作走普通订单，不视为 quote fallback；必须显式传递 CloseOnly 意图 |
| 双腿标识 | `WtCore::TraderAdapter::quote` 返回真实 `{bidLocalId, askLocalId}`，两腿使用独立框架 UserTag |
| 公共接口 | 不修改 `IHftStraCtx`、`ITraderApi/ITraderSpi` 虚表，不扩展 `WTSEntrust` 布局，不引入公共 `WTSQuoteInfo` |
| SDK 状态 | CTP/Esunny 的 SysID、OrderId 等留在各自柜台插件私有维护，不上传到策略或公共结构 |
| OQM | 复用现有双腿 `OrderState`，只增加轻量 `pairKey/generation`、替换中状态和 pair 级撤单/拒单协调，不复制第二套完整状态机 |
| CTP | 第一阶段完成完整 vertical slice；QuoteRef/BidOrderRef/AskOrderRef 必须唯一，但不要求连续 |
| Esunny | 设计保留完整边界；生产确认 Reference/OrderId/Match 映射前，配置保持 `buy_sell` |
| CTPOpt | 本期代码零改动，不得配置 `quote` |
| WtUftCore | 本期 WtOptionCore 特性不声明支持 UFT native quote，但也不改变 UFT 现有行为；`WtFutuCore::FutuQuoter` 仍调用 `IUftStraCtx::stra_quote`，不得在本任务中全局禁用或改动其语义 |
| 撤单冻结 | 保留 `m_cancelStuck` 的保守冻结；终态回报自动恢复，不做自动查询对账、不做超时自动解冻 |

---

## 1. 范围与当前缺陷

### 1.1 交付范围

第一阶段交付一条完整、默认不启用原生报价的链路：

```text
配置统一
  → option/future 路由统一
  → WtCore 双 localid + PairRecord
  → CTP 子单/成交归属与 pair 撤单
  → OQM updatePair/cancelPair + CloseOnly
  → Mock / 回放 / 全量构建门禁
```

代码提交可以拆分，但**生产发布不得只发布“框架改造一半、OQM 仍走旧逐边路径”的中间版本**。

Esunny 可复用同一 broker-neutral 接口，但其生产启用是独立门禁；UFT native quote 不属于本期 WtOptionCore 的可用性承诺。

### 1.2 当前源码已确认的阻断项

| 缺陷 | 当前证据 | 后果 |
|---|---|---|
| 路由与品种类型错误绑定 | `HftOptionStrategy.cpp:1486-1501` 以 `isStdChnFutOptCode` 同时选择配置并充当 quote-capable | 期货永远无法进入原生 quote；配置不是唯一真源 |
| OQM 逐边发送 | `OptionQuoteManager.cpp:351-371,459-580,1026-1049` 分别 updateSide，paired 下给另一腿填 0 | 一对目标可能形成两次独立 quote，且存在 0 量腿 |
| 旧配置语义分裂 | `trackOrder`、同价增量、`max_side_orders`、sendSingle 对两个旧开关的使用不一致 | `buy_sell + enable_quote_api=true` 也可能被部分逻辑误认为 native replace |
| 双腿共享 localid/UserTag | `WtCore/TraderAdapter.cpp:1324-1370`；`HftStraBaseCtx.cpp:994-1011` | `_orders` 覆盖、一腿终态误删另一腿、策略 tag 缺失 |
| CTP 子单反查断链 | `TraderCTP::quoteInsert` 未显式填 Bid/AskOrderRef；历史 probe 子单 OrderRef 与 QuoteRef 无关 | `localid=0`，策略收不到正确订单/成交归属 |
| 撤单路径不完整 | 当前 `doCancel` 走普通 orderAction；`cancel/cancelAll` 依赖子单已进入 `_orders` | 首回报前无法撤 quote，pair 撤单可能错用子单 ID |
| CTP 撤单同步结果被吞 | `TraderCTP.cpp:578-584` 即使 ReqQuoteAction 非零仍返回 0 | 上层误判撤单已发送并错误计数 |
| 异步拒单未闭环 | quote 错误主要进入 `onTraderError`，不到 OQM `on_entrust(false)` | 幽灵 pair、重试闩和 UI/Registry 状态不收敛 |
| 拒单分类过宽 | `TraderCTP.cpp:943-951` 将 Canceled 及 `>=InsertRejected` 都视为插入错误 | 主动撤单、替换、CancelRejected 可能误触发 insert retry |
| Esunny 应答/关联不完整 | `OnRspOfferInsert` 空实现；Offer 为合并通知；Match 另有独立回调 | OrderId 撤单、双腿归属、重复记账风险尚未闭环 |

补充事实修正：

- `WOF_NOR` 是字符 `'0'`，当前 `stra_quote` 传入的整数 0 不是 `WOF_NOR`，而是无效枚举值；实施时统一强制 `WOF_QUOTE`。
- 历史 `ag` probe 属于 **SHFE**，不是 CZCE；历史覆盖应写为 SHFE ag、CZCE MA、CFFEX IF，不能据此推断 SHFE cu 期权/期货已经验证。
- 当前 `HftMocker::stra_quote` 只是 `stra_buy + stra_sell`，不具备原生 pair 替换、QuoteRef 或整对撤单语义。

---

## 2. 目标架构与数据所有权

### 2.1 唯一路由链

```text
orderManager.{option,future}.quoting_mode
  → 单一 QuotingMode 枚举
  → OQM
      ├─ buy_sell：现有 updateSide / 普通订单路径
      └─ quote：updatePair（一次完整双边意图）
                    → OrderGateway::submitQuote
                        ├─ Paired：直接 executeQuoteIds → stra_quote，无 capability 二次判断
                        └─ BuySell：仅普通买/卖订单路径
```

合约类别只用于选择 `option` 或 `future` 配置，不再用于判断“是否支持 quote”。`OrderGateway` 删除 `quoteCapable` 这一伪能力判断；`Paired` 不得隐式落入普通拆腿分支。

路由矩阵：

| quoting_mode | 合约类别 | 路由 |
|---|---|---|
| `buy_sell` | 期权 / 期货 | 现有普通买卖单路径 |
| `quote` | 期权 / 期货 | 一次成对 `stra_quote`；失败拒发并告警，绝不 fallback |
| `quote` | `QM_CLOSE` 减仓 | 先处理旧 pair，再走普通减仓订单；属于减险，不属于做市 fallback |

### 2.2 数据所有权

| 层 | 只负责的数据 |
|---|---|
| OQM | desired market、CloseOnly 意图、`pairKey/generation`、双腿 OrderState、pair 级 retry/cancel watchdog、ReplacePending/UnknownLive |
| Strategy / Registry / Journal | localid → pairKey、双腿发行/终态/成交审计、实际撤单请求数汇总 |
| WtCore TraderAdapter | broker-neutral `PairRecord`：`quoteEntrustID`、双 localid、cInfo/code/exchange、双腿剩余量、拒单/撤单去重状态 |
| TraderCTP | QuoteRef、Bid/AskOrderRef、QuoteSysID、子单 SysID、会话世代及以上映射 |
| TraderEsunny | int64 Reference、报价 OrderId、Direct → leg、Offer/Order/Match 关联、AwaitingOrderId 状态 |

**禁止事项：**

- OQM 不接触 QuoteSysID、Esunny OrderId 等 SDK 字段；
- CTP/Esunny 不解析或硬编码 `otp/wtp` 前缀，UserTag 只按不透明字符串透传；
- Adapter 不需要保存 CTP Bid/AskOrderSysID 或 Esunny OrderId 才能发起通用 `quoteAction`；
- 策略传入的 `"OptionMM"` 只写策略侧 `_orders`，不得覆盖框架 `WTSEntrust::UserTag`。

### 2.3 必须始终成立的不变量

1. 原生 quote 请求必须两腿 `price > 0 && qty > 0`，且 OQM 已通过 `bid < ask` 的 STP 检查。
2. 一次本地提交只能返回 `{0,0}` 或两个非零 localid；不允许把混合结果当成完整 pair 成功。
3. Adapter 的 PairRecord 必须在调用 `quoteInsert` 前建立；各柜台的私有引用映射必须在其真正调用 `ReqQuoteInsert/ReqOfferInsertNew` 前建立，保证快速回报和首回报前撤单可处理。
4. 每个 localid 最多收到一次逻辑终态清理；每个 pair 只扣一次拒单重试预算，且必须在双腿逻辑终态和两腿剩余量回滚全部完成后才允许启动重试。
5. 旧 generation 的迟到成交永远照常进入 Registry、持仓、OQM 统计和风控，不得因“已替换”而忽略。
6. 一腿终态不等于整个 pair 终态；另一腿、撤单或 unknown-live 状态未解决时，PairRecord 必须保留。
7. 多个入口对同一在途 `cancelAttempt` 的重复调用最多发送一次物理撤单请求；超时或 CancelRejected 后的主动重试必须创建新的 `cancelAttempt`，允许再次发送并据实计数。AwaitingOrderId 等未发送调用不消耗物理 attempt。
8. 未实际发往柜台的请求不得计入发送计数，也不得伪装成 `cancelPending` 已确认状态。
9. `m_cancelStuck` 只有在所有相关 pair、普通单和 unknown-live 状态解决后才能清除。

---

## 3. 配置设计

### 3.1 Schema 与示例

在 `ComponentSchemas.h::oqmCommon()` 增加 `quoting_mode`，使 option/future 共用同一键定义：

```yaml
orderManager:
    option:
        quoting_mode: buy_sell   # quote | buy_sell
        max_side_orders: 1
    future:
        quoting_mode: buy_sell   # quote | buy_sell
        max_side_orders: 1
```

首版一个 OQM 只管理一个“当前 desired/新发原生 pair”；旧 generation 可在替换期间以 ReplacePending/CancelPending 短暂保留并继续接收回报，但不允许同时建立多个新的报价层。`quote + max_side_orders != 1`（包括 0 所代表的不限层数语义）属于不支持的配置组合，应在启动诊断中报错并禁止该 OQM 启用，**不得静默改成 buy_sell**。普通减仓订单与原生 pair 的共存由单独语义处理，不借此放开多层 pair。

首版不增加 per-contract 模式覆盖矩阵；同一进程若需对不同产品采用不同模式，优先拆策略实例，避免额外配置复杂度。

### 3.2 新旧键迁移真值表

当前旧默认并不统一：loader 空 option 为 `paired+true`，空 future 为 `buy_sell+false`；整个 `orderManager` 段缺失时还可能退回结构体默认。因此必须按“键是否显式出现”迁移，不能只看解析后的有效值。

| 新键 | 旧键 | 最终模式与行为 |
|---|---|---|
| 显式合法 `quoting_mode` | 任意 | 新键优先；与旧键冲突时 WARN 并打印最终有效模式 |
| 显式非法 `quoting_mode` | 任意 | WARN，安全回退 `buy_sell`；strict 配置门禁可按现有错误策略终止启动 |
| 缺失 | 至少一个旧键显式存在 | 先按当前 loader 默认补齐另一个旧值，再按旧有效路由映射：`paired && enable_quote_api=true → quote`，其余 → `buy_sell` |
| 缺失 | `quote_style` 与 `enable_quote_api` 均未显式出现 | option/future 均默认 `buy_sell`；这是对隐式期权旧默认的有意安全收紧，不宣称该场景行为完全不变 |

显式非法值的 `buy_sell` 是**配置解析期安全默认**，不是 quote 已生效后的运行期 fallback；若显式合法配置为 `quote`，后续任何发送/回报失败都不得改走普通双腿。

为保证真值表覆盖整个 `orderManager` 段缺失的情况，启动加载入口必须始终调用统一的 OQM 配置解析函数，不得绕过 parser 直接退回 `OptionQuoteManager::Config` 结构体默认。

当前 `option_strategy_prod_cu.yaml` 的期权已显式 `buy_sell+false`，期货旧有效模式也是 `buy_sell`，因此当前生产可迁移为相同行为；发布前仍须逐环境打印并核对最终有效模式。

Schema unknown key 在当前校验器中不一定终止非 strict 启动，因此不能把“登记 Schema”误写成所有场景下的硬阻断；加载器自身仍必须有安全默认。

### 3.3 模式切换

首版 `quoting_mode` 视为**启动期配置**。运行中不得直接把 `quote` 热切换为 `buy_sell` 或反向切换，否则旧 pair 与新普通双腿可能叠加。

若未来支持热切换，必须单独实现：

```text
停止新报价 → 撤销当前 generation → 等双腿终态 → 清空/交接 pair 状态 → 才允许新模式发单
```

---

## 4. 详细实施设计

### 4.1 OQM：updatePair 与显式意图

在现有 `updateOrders` 入口按统一 `QuotingMode` 分流：

- `buy_sell`：保留现有 `updateSide` 普通订单逻辑；
- `quote`：不再进入旧 `updateSide/sendSingle` 的 0 量腿路径，改为一次 `updatePair`。

OQM 输入必须包含明确意图，至少区分：

```text
MarketMaking：双边做市
CloseOnly：QM_CLOSE / 减险平仓
CancelOnly：只撤不发
```

处理矩阵：

| 意图与目标 | 行为 |
|---|---|
| MarketMaking，双腿均有效 | 按实际发送数量一次 `sendQuote`，登记同一 pairKey 的双腿 |
| MarketMaking，任一腿无效 | 整对抑制；撤销当前旧 pair，不新发单边普通单，也不发 0 量腿 |
| CloseOnly | 撤销所有未解决 pair generation（含旧 ReplacePending/UnknownLive）及相关普通单；默认等全部达到安全终态后，再按最新剩余应平量走普通减仓腿 |
| CancelOnly | 只撤所有未解决 pair generation/普通单，不建立新报价 generation |

`updatePair` 返回成功前必须同时取得两个属于同一 pair 的非零 ID。若底层违反该约定，策略不得把完整 desired 镜像为已接受，应告警并按异常路径处理非零腿。

Esunny 等量约束若需在 OQM 对齐，必须在发送前完成，并以**实际发送量**登记 OQM/Registry；柜台不得私下改量。首版不把读取柜台类型引入 OQM，可由明确的交易所规则输入或统一 pair 约束提供，柜台只做防御校验。

### 4.2 WtCore 提交与 PairRecord

`WtCore::TraderAdapter::quote` 改为返回：

```cpp
std::pair<uint32_t, uint32_t>
```

处理顺序：

1. 校验通道、合约、交易时段、自成交锁、双边价格/数量和策略侧价格上下限；quote 路径不得缺少普通限价单已有的关键安全保护。
2. 依次分配 `bidLocalId < askLocalId`，分别生成框架 UserTag。
3. 两腿强制 `WOF_QUOTE`、`WPT_LIMITPRICE`；本期 `WOT_OPEN`。
4. 创建并登记 PairRecord，保存 quoteEntrustID、双 localid、cInfo/code/exchange 和初始剩余量，并完成未完成量预占；Adapter 不生成或保存 SDK 私有 Bid/AskOrderRef。
5. 调用 `quoteInsert`；各柜台插件在真正调用 `ReqQuoteInsert/ReqOfferInsertNew` 前完成其私有引用分配与映射。
6. 同步失败：按 pair 清理缓存、回滚预占、返回 `{0,0}`；不得留下可被 cancelAll 误判为活单的记录。
7. 同步成功：返回真实双 ID；`HftStraBaseCtx::stra_quote` 按 bid→ask 顺序调用策略侧 `setUserTag` 并返回同一对 ID。

WtCore 开仓 pair 的未完成量口径：

```text
预占：+bidQty，-askQty（等价于一次 updateUndone(bidQty - askQty)）
bid 剩余 B 拒单/撤销：-B
ask 剩余 A 拒单/撤销：+A
成交：沿用现有按方向反向扣减
```

quote 的幂等不得复用 `_undone_qty[code]==0` 作为“是否已处理”的依据；等量 pair 的净额本来就是 0。应按 PairRecord/leg 状态去重，并防止 quote 级拒单与子单 terminal 重复回滚。

### 4.3 CTP 引用与回报映射

#### 引用分配

外层 `makeEntrustID` 已取得唯一 QuoteRef `R` 后，`quoteInsert` 内：

```cpp
const uint32_t base = m_orderRef.fetch_add(2);
const uint32_t bidRef = base + 1;
const uint32_t askRef = base + 2;
```

要求：

- 使用 `fetch_add` 返回的实际 base，不假设 bid/ask 一定是 `R+1/R+2`；
- QuoteRef、BidRef、AskRef 只需唯一，不需要连续，也不需要跨 `makeEntrustID/quoteInsert` 加同一把锁；
- 新代码不得继续使用 `fetch_add(0)` 产生未消费序号的引用；
- 登录/重连不得与发单并发重置 FrontID、SessionID、ready 状态或序号高水位；发单时必须取得一致的会话快照，原子 `m_orderRef` 本身不能代替会话状态同步；
- 在 `ReqQuoteInsert` 前缓存实际引用到对应腿 UserTag 的映射。

#### 回报反查

优先级可收敛为：

1. 对具有有效非零 FrontID/SessionID 的子单，先按完整 EntrustID / `(FrontID, SessionID, OrderRef)` 查现有缓存；
2. `FrontID=0/SessionID=0` 的子单**不得直接命中无世代持久键**，只能查询已与当前或历史明确会话世代绑定的 Quote/Bid/Ask 映射；无法确定世代时不得猜测归属；
3. `OnRtnQuote` 在插件内补充 QuoteRef、QuoteSysID、Bid/AskOrderSysID 的关系；
4. 子单命中后恢复对应 UserTag、设置 `WOF_QUOTE` 并写入 `m_oidCache`；
5. 成交优先按 OrderSysID 反查。CTP Trade 没有 Front/Session，OrderRef 在旧新世代同号时也不能单独作为归属依据；只能结合 OrderSysID、已消歧的 quote 关系或唯一世代映射使用，无法消歧则按未知成交告警，不得错记 localid。

所有 SysID 留在 TraderCTP 私有结构中，不扩展 `WTSEntrust`。

#### 缓存生命周期

不得按旧稿在每次登录/重连时一概清空持久 `m_eidCache/m_oidCache`；同日重启恢复仍依赖这些映射。

- 持久 eid/oid 缓存：同日保留；
- 新增内存 quote map：按会话世代管理，旧世代在终态或安全清理条件满足后再删除；
- 当前会话发单状态：断线立即关闭，与历史回报映射分离；
- OrderRef 数值只视为会话内唯一，旧新世代同数值时不得猜测归属或覆盖旧映射；
- 无法消歧的回报必须告警并按外部/未知归属处理，不得错记到其他 localid。

### 4.4 替换与旧 generation

**首版统一采用保守替换路径，不依赖任何柜台的自动替换假设：**

```text
撤销所有旧 generation → 等旧 pair 双腿及相关普通单达到安全终态 → 才发送新 pair
```

旧 pair 在撤单等待期间进入 `ReplacePending/SupersededPending`，不是确认 Dead：

- 旧 pair 仍保留成交归属、剩余量和可能在场状态；
- 旧腿迟到成交始终正常入账；
- 旧 pair 的预期替换终态不触发非预期零成交拒单重试；
- 所有旧 generation 未解决前不得直接叠加新 pair，也不得回落普通双腿冒充 quote。

只有目标柜台+交易所+品种的 probe 明确证明原生自动替换语义后，才允许后续版本增加“直接发新 pair 替换”的优化路径；该优化不是本期实现范围。CTP 与 Esunny 首版均走上述撤旧确认后重发路径。

若未来启用直接替换后新 pair 异步拒单，旧 pair 不自动恢复为确定 Live，也不直接判 Dead，只能保持 ReplacePending/UnknownLive 并冻结后续报价，等待真实终态或人工处置；不自动查询对账、不自动解冻。

### 4.5 撤单

#### 统一入口与去重

`stra_cancel`、`stra_cancel_quote`、`cancelAll`、OQM `cancelPair` 最终都必须能在 Adapter 找到同一 PairRecord。Adapter 层按 pair/cancelAttempt 去重，OQM 层再做一次业务调度优化，不能只依赖 OQM 防重。

去重只针对多个入口对**同一在途 cancelAttempt** 的重复调用。超时或 CancelRejected 后的主动重试必须创建新的 cancelAttempt，允许再次物理发送并据实计数；AwaitingOrderId 等未发送调用不消耗物理 attempt。

`cancelPair` 只有在撤单请求实际发出后才把双腿置为同一 `CancelPending`；同步未发送时进入通用的 `CancelRetryPending`，不计撤单发送数，由 pair 级看门狗重试，不能出现“返回 false 但本地仍按已发送等待回报”的状态。

PairRecord 在发送前建立，因此：

- `cancel(localid)` 首先能识别 quote pair，不依赖子单已进入 `_orders`；
- `cancelAll` 合并普通订单与**所有非终态的新旧 pair generation**，再按 pair/cancelAttempt 去重；
- 一腿 terminal 不得提前删除仍可撤或仍有成交归属的 pair。

#### CTP

- Adapter 使用保存的 quoteEntrustID 构造 `WTSEntrustAction`；
- TraderCTP 从中解析 `FrontID/SessionID/QuoteRef`；QuoteSysID 有则插件自行补充，无则留空；
- 严禁填入子单 OrderSysID 冒充 QuoteSysID；
- `quoteAction` 返回真实同步结果，失败不得返回成功。

#### Esunny

撤单必须有报价 OrderId，不得使用 0 或子单 OrderId。

首版采用**可计数的延迟重试**，不在回调线程隐式补发：

1. OrderId 未就绪时，Adapter/插件内的 PairRecord 记录撤单意图和 `AwaitingOrderId`，`quoteAction` 明确返回“未发送”；
2. OQM 不感知 OrderId，只按 broker-neutral 语义进入 `CancelRetryPending`（未实际发送，不是 CancelPending），由现有撤单看门狗驱动后续重试；其他同步撤单失败也复用这一通用重试语义；
3. `OnRspOfferInsert/OnRspOffer/OnRtnOffer` 只在插件内缓存真实 OrderId；
4. 下一次撤单调用在 OrderId 已就绪后发送一次 ReqOrderDelete，此时才计实际发送并由 OQM 进入 CancelPending；
5. 等 ID 超时只告警并保持保守冻结，不伪造成功、不自动解冻。

这样不会让插件在后台发出 OQM 无法计数的隐式撤单请求。

#### cancelAll 部分成功与计数

公共 `IHftStraCtx::stra_cancel_all` 保持返回 OrderIDs，但其语义必须收紧为：**只包含本次实际成功发往柜台的本地腿 ID**。quote pair 实际发送成功时包含双腿；AwaitingOrderId、同步失败或被同一在途 attempt 去重的腿不包含。普通单与 quote 混合时允许部分成功，返回值必须逐腿准确。

WtOptionCore 内部使用结构化结果，不再只传 count：

```cpp
struct CancelSweepResult {
    OrderIDs sentLocalIds;   // 本次实际发送的腿
    uint32_t requestCount;   // 实际物理请求数
};
```

- 每次 cancelAll 调用构成一个新的 sweep/cancelAttempt；在途重复调用被去重，后续看门狗主动重试使用新 attempt；
- Strategy 通过 Registry 的 pairKey 汇总：普通 ID 每个计 1，同一 quote pair 合计计 1；
- OQM 接收完整 `CancelSweepResult`，只对 `sentLocalIds` 中的腿/pair 设置 CancelPending/presumedDead 等已发送状态；未出现在集合中的腿一律按 broker-neutral `NotSent` 保持活动并进入后续重试；
- **禁止沿用“requestCount>0 就把本合约全部订单标 presumed-dead”的旧逻辑**。普通单发送成功而 quote 失败/等 ID 时，未发送 quote 必须继续明确跟踪；
- AwaitingOrderId/Failed 的具体原因留在 Adapter/PairRecord 和日志中，OQM 不感知 SDK 细节；
- 若交易所撤单惩罚口径与 API 请求数不同，生产实测后单独校正风控镜像，不能因此重复发物理撤单。

### 4.6 异步拒单与事件分类

#### 事件分类

| 事件 | 处理 |
|---|---|
| OnRspQuoteInsert / OnErrRtnQuoteInsert | insert reject 候选，按 pair/leg 幂等处理 |
| OnRtnQuote，明确 `OrderSubmitStatus==InsertRejected` | insert reject |
| 主动撤单或替换产生的 Canceled | 正常 terminal，不触发 insert retry |
| OnRspQuoteAction / OnErrRtnQuoteAction | cancel reject，走撤单恢复，不走 insert reject |
| Esunny OnRspOfferInsert.ErrCode | insert ack/reject |
| Esunny 撤单期间 Offer.ErrCode | cancel reject；不得清理仍活着的 pair 或触发 insert retry |
| Match / Trade | 成交回报，不参与拒单去重 |

#### 双腿与 pair 的清理语义

- 框架/柜台：每个 localid 最多补发一次 terminal reject，两腿都必须通知；每腿的 `on_entrust(false)` 必须在该腿剩余量回滚完成后才发出；
- Registry/journal：按腿关闭，保证两条审计记录完整；
- 首腿拒单回调只关闭本腿并将 pair 置为 `RejectPending`、冻结新报价，**不得立即启动 pair retry/backoff**；
- 第二腿逻辑终态到达且两腿剩余量均已回滚后，OQM 才以 pairKey 执行一次 `m_numReject`、`m_rejectRetryCount`、pair retry/backoff 和告警；
- 第二腿终态一直不到时，pair 保持 RejectPending/UnknownLive 并告警，不得带着残留活腿或错误预占重发；
- 第二条腿回调仍需被识别为“本 OQM 所有”，不能误报 unowned；
- 子单 terminal 与 quote-level reject 的任意先后顺序都必须幂等，乱序测试必须断言“首腿回调后不得立即重试”。

若复用 `onRspEntrust`，补造的 WTSEntrust 必须带正确 UserTag、direction/offset/qty/price、`WOF_QUOTE` 和有效 ContractInfo；quote 不得被现有 `_undone_qty==0` 早退吞掉。

同步 `_quoteSendBackoff` 与异步 pair reject retry 是两套机制，不得混用。

### 4.7 CloseOnly、backoff 与 stuck

普通减仓统一通过 `OrderGateway::submitLeg`（内部仍走现有 submitOrder 与完整 ID 注册），禁止复用旧 paired `sendSingle`。

默认减仓顺序：

```text
撤销所有未解决的新旧 pair generation 及相关普通单
  → 等全部双腿/普通单达到安全终态
  → 重新读取最新持仓与剩余应平量
  → 发送普通减仓单
```

仅等待当前 pair 不足够：更早 ReplacePending/UnknownLive generation 仍可能迟到成交，也必须纳入撤销和等待集合。

如业务要求立即减仓，必须另有旧单剩余量、平仓冻结量和迟到成交重叠的明确算法；首版不采用无保护的“撤单请求发出即平仓”。

backoff 拆分：

- `_quoteSendBackoff`：只阻挡原生 quote；
- `_forbiddenBackoff`：只阻挡普通订单；
- channel down 是两类共有门禁；
- session/channel recovery 按现有规则同时清理；
- `SendBlockedFn` 改为区分 `Quote / Ordinary`，或分别注入两个回调，防止 OQM 的 400ms send-fail retry 绕过 quote 冷却，也防止 quote 冷却误伤普通减仓。

拆分 backoff 不代表绕过 `m_cancelStuck`。存在 unknown-live 或撤单未决时，首版继续冻结自动新单并告警；一对只有一个 cancel watchdog owner，一腿终态不能解除整个 pair 的 pending/stuck。

### 4.8 Esunny 专项约束

1. **Reference**：按 int64 处理，保留 `-1` 的无引用语义，不得经现有 uint32_t 辅助函数截断。
2. **Offer**：用于 pair 状态、OrderId、撤单结果及累计量核对。
3. **Match/Order**：用于实际成交与子单归属；不得把 Offer 的 BuyMatchQty/SellMatchQty 再次合成为新增 fill，否则可能双重记账。
4. **等量约束**：CZCE/SHFE 买卖报价量必须一致；仅在目标规则适用时校验。任一腿为 0 应先由 pair 规则抑制，不能用 `min()` 生成 0/0。
5. **替换**：首版撤旧确认后重发；`REPLACE_LAST` 后置，且只有“每账户每合约最多一个活 pair”时才可考虑，后续优先研究指定旧 OrderId 顶单。
6. **UDP**：当前 quoteInsert/quoteAction 走 TCP；不得宣称 UDP-only 场景自动兼容，部署要求 UDP 时另行实测。
7. **启用门禁**：Reference/OrderId/Match 关联、撤单及成交归属未实测前，配置保持 `buy_sell`。

### 4.9 WtUftCore 与 ABI 边界

本期期货做市支持指 **WtOptionCore → WtCore** 路径，不自动等于 UFT quote 已可用。

当前 UFT 仍存在：

- 双腿共享 localid/UserTag；
- `doQuoteEntrust` 失败返回 `UINT_MAX`；
- `UftStraContext::stra_quote` 只检查 0，可能把 `UINT_MAX` 注册为成功；
- `_undone_qty` 口径与 WtCore 不同，不能机械套用 `bid-ask` 修复。

因此一期只做 WtOptionCore 时：

- **不改变 UFT native quote 现有行为**，不在 `UftStraContext` 全局返回 `{0,0}`；
- `WtFutuCore::FutuQuoter.cpp` 当前通过 `IUftStraCtx::stra_quote` 发单，本任务不得禁用、修改或提交该既有调用方及其配置；
- 全量编译并做 UFT/WtFutuCore 现有行为回归，确认共享 TraderCTP 改动没有引入新的回归；
- 不在文档或配置上宣称 UFT native quote 已修复或获得本期新能力。

若未来要求 UFT 支持完整双 ID quote，则必须另立任务，同时覆盖真实双 localid、失败归一 `{0,0}`、pair 撤单/拒单、成交归属、FutuQuoter 调用方影响、WtFutuCore 全量回归和发布门禁，不能只修改共享 TraderCTP 后宣称兼容，也不能以全局禁用替代迁移。

`TraderAdapter::quote` 返回类型变化虽不改插件 vtable，仍属于该 C++ 类的二进制调用契约变化，必须同步重编 WtCore 与所有直接调用方。不得笼统写“零 ABI 变化”；准确目标是“**不改变公共策略接口、ITrader 插件 vtable 和 WTS 对象布局**”。

---

## 5. 计数、镜像与可观测性

| 指标 | quote 模式口径 |
|---|---|
| `m_numNewOrders` | 逻辑 pair 请求计 1；普通订单仍按现有口径 |
| `m_numReject` / reject retry | 逻辑 pair 计 1，双腿回调不得双计 |
| `m_numFill` / 持仓 | 按实际成交逐笔、逐腿处理 |
| `m_numCancel` | 实际发往柜台的撤单请求数；AwaitingOrderId 不计数 |
| sent IDs | 仅包含本次实际成功发往柜台的腿；pair 成功含双腿，未发送不含，不等同 requestCount |
| currentMarket | 只反映当前有效 generation；旧 ReplacePending 和迟到成交仍独立保留 |

启动日志至少打印：

- option/future 最终有效 quoting_mode；
- 新旧键冲突及非法值回退；
- quote 配置的前置实测提醒；
- 不支持的配置组合。

运行日志/告警至少包含 pairKey、双 localid、generation、错误类别（insert/cancel/channel）、是否实际发送到柜台。告警需限频，避免多合约、多回调形成告警风暴。

无需为一期新增复杂 UI 状态机；复用现有双腿订单、OQM stuck 和 alert 展示即可。若增加 UI 字段，再执行完整前端门禁。

---

## 6. 验证方案

### 6.1 配置与路由测试

- 新键 option/future 的合法、非法、冲突组合；
- 整个 orderManager 缺失、空段、空 option/future、仅一个旧键、两个旧键的各种组合；
- 完全未配置时安全默认 `buy_sell`；
- 当前生产配置迁移前后有效模式一致；
- option 与 future 在 `quote` 下都路由 `stra_quote`；
- `quote` 失败绝不调用普通 `submitOrder`；
- 不允许 0 量腿、混合 localid 结果或未声明的多 pair 配置；
- 模式热切换首版不被接受。

### 6.2 WtCore / CTP Mock 测试

必须使用能模拟原生 pair 的 fake `ITraderApi`，至少覆盖：

1. 双腿 localid/UserTag 独立，一腿终态不删除另一腿；
2. 普通单与 quote 并发分配大量引用，无重复；不断言 Bid/AskRef 与 QuoteRef 相邻；
3. 子单 `Front=0/Sess=0`、OrderSysID/OrderRef 反查和成交归属；
4. 首个 OnRtnOrder 之前 cancel/cancelAll 能按 QuoteRef 撤；
5. ReqQuoteAction 同步失败返回 false，不计撤单发送数；
6. 主动撤单、替换、InsertRejected、CancelRejected 正确分流；
7. quote 三回调与两个子单 terminal 任意乱序：每腿只清一次，pair retry 只计一次，且首腿回调后、第二腿清理前不得重试；
8. 等量 pair 全成、全撤、全拒、部分成交后拒余量，undone 均正确；
9. 同步 quoteInsert 失败无残留 PairRecord/缓存/预占；
10. 重连后同数值 OrderRef 不串到新 localid，同日持久缓存仍可恢复归属；
11. `Front=0/Session=0 + 重连同号 + Trade` 组合下，不得先命中旧持久键或仅凭 OrderRef 错配，无法消歧时必须 Unknown+告警。

### 6.3 OQM pair 测试

- 一次完整目标只发一次 pair，不再调用旧 0 量 sendSingle；
- 风控单边缺失整对抑制，CloseOnly 走普通减仓；
- CloseOnly 默认等待所有未解决新旧 pair generation 及相关普通单终态，不发生无保护平仓重叠；
- 首版改价/改量统一撤所有旧 generation、等安全终态后再发新，不直接叠加；
- 旧 pair 等待期间迟到成交正常入账；
- pair 拒单首腿后不立即重试，第二腿终态和两腿预占回滚完成后才重试一次；
- 一腿 terminal 不清整个 pair，旧 generation 的预期 terminal 不触发 reject retry；
- cancelPair 同一在途 attempt 只发一次物理请求，超时/CancelRejected 后的新 attempt 允许重发；
- cancelAll 部分成功只更新实际发送的腿/pair，普通成功+quote未发送混合场景不得把未发送腿标 presumed-dead；
- quote/ordinary backoff 分型，OQM 400ms retry 不绕过 60s quote 冷却；
- `m_cancelStuck` 不被单腿终态提前解除，不自动超时解冻。

### 6.4 Esunny Mock 测试

- OrderId 未到时不发 `OrderId=0` 撤单；AwaitingOrderId 不计数；
- OrderId 就绪后的下一次撤单调用最多发送一次；
- 等 ID 前已 terminal 则不再发送；
- Offer cancel error 不触发 insert retry；
- Offer 与 Match 同时出现不重复记成交；
- Reference int64/-1 不截断、不误判；
- CZCE/SHFE 非等量拒发，其他交易所不错误套用；
- 首版撤旧确认后重发，不依赖 REPLACE_LAST。

### 6.5 回放、构建与 ABI 门禁

- `buy_sell`：既有回放 golden 保持不变，用于证明默认路径零回归；
- `quote`：建立独立策略级 golden/不变量，不要求与 buy_sell 成交序列一致；
- 当前 HftMocker 只能证明策略路由和普通撮合并不能证明 native pair 语义，pair 生命周期必须由上述 Mock 测试验收；
- Linux 原生 ext4 全量构建：WtCore、WtUftCore、TraderCTP、TraderEsunny、WtOptionCore、回测及所有相关 test 二进制；
- CTest、回放 golden、`python3 scripts/check_abi_headers.py` 全绿；
- `check_abi_headers.py` 不能替代 WtCore/Trader 插件 ABI 验证，必须结合全量重编和调用方回归；
- 若改 UI，再执行 `npm run check`（`tsc -b` + vitest + 协议同步）。

### 6.6 生产柜台实测门禁

开启任何生产 `quote` 前，对目标柜台+交易所+品种分别留存 probe 日志：

1. 显式 Bid/AskOrderRef 是否原样返回，子单/成交能否稳定归属；
2. 首回报前撤单、QuoteRef 撤单、同步撤单失败、CancelRejected；
3. 同价改量、变价替换、一腿部分成交后替换、新 pair 拒单时旧 pair 的真实状态；
4. 主动撤单/替换是否被错误归类为 insert reject；
5. 期权与期货分别验证，不能用 ag/MA/IF 历史结果替代 SHFE cu 目标品种；
6. Esunny 额外验证 Reference/OrderId/Match/Offer 关联及等 ID 撤单；
7. 做市义务统计和撤单惩罚口径。

probe 使用最小数量、非立即成交价格，避开收盘窗口，预先明确撤单和人工回退步骤。出现 localid=0、Unknown fill、错撤、重复请求或账实不符，应停止灰度；人工在停止新报价并撤单后切回 `buy_sell`，不做运行时自动 fallback。

---

## 7. 分步实施与发布顺序

### 阶段 A：配置与路由

- 增加 `quoting_mode` 和真值表测试；
- 内部收敛单一 QuotingMode；
- 删除 quoteCapable 伪能力路由；
- option/future 均支持显式 quote；
- 默认生产仍为 buy_sell。

### 阶段 B：WtCore + CTP 地基

- 双 localid/UserTag、PairRecord、WOF_QUOTE/WPT_LIMITPRICE；
- CTP 引用唯一分配与订单/成交反查；
- 首回报前 pair 撤单、真实 quoteAction 返回值；
- undone 符号与异步拒单幂等；
- 持久缓存和会话世代处理。

### 阶段 C：OQM vertical slice

- updatePair、pairKey、ReplacePending；
- CloseOnly 显式意图和安全减仓顺序；
- cancelPair、cancelAll sentLocalIds/requestCount 部分成功；
- pair reject 双腿完成后一次性重试、typed backoff、stuck 汇聚。

**A–C 可以作为多个提交开发，但必须在同一 vertical slice 通过离线门禁后才发布，不得将旧 OQM 与新 Adapter 混着上线。**

### 阶段 D：Esunny 与 UFT 边界

- Esunny 按 §4.8 完成 Mock，生产实测前保持 buy_sell；
- UFT 按 §4.9 保持现有行为、不声明支持，并做 WtFutuCore/UFT 回归；
- CTPOpt 代码零改动，不配置 quote。

### 阶段 E：生产灰度

- 完成全量离线门禁与目标品种 probe；
- 备份、预检、原子晋升、使用既有重启 SOP；
- 先在单一到期月/合约灰度，核对订单、成交、持仓、撤单和做市义务；
- 人工回退，不自动 fallback；既有生产风控额度（包括 `maxLossPerDay=500000`）不因本特性改变。

---

## 8. 实施检查清单

### 配置与路由

- [ ] Schema、loader、真值表、有效模式日志完成；
- [ ] option/future 共用单一 QuotingMode；
- [ ] 删除 quoteCapable 伪能力判断；
- [ ] quote 无 fallback，buy_sell 默认路径 golden 不变；
- [ ] 首版模式为启动期配置，非法多 pair 组合被拒绝。

### WtCore / CTP

- [ ] `TraderAdapter::quote` 返回真实双 ID，策略侧 userTag 双腿有序登记；
- [ ] PairRecord 在 API 调用前建立，首回报前可撤；
- [ ] WOF_QUOTE/WPT_LIMITPRICE/WOT_OPEN 与关键 pre-trade guard 完整；
- [ ] undone 使用买正卖负，quote 不依赖聚合零值去重；
- [ ] CTP Bid/AskRef 使用实际原子 base，缓存先于请求建立；
- [ ] 订单/成交反查、会话世代和持久缓存回归通过；
- [ ] quoteAction 返回真实同步结果，拒单/撤单/正常终态严格分流。

### OQM

- [ ] updatePair 完全切断旧 0 量 sendSingle；
- [ ] CloseOnly 意图显式传递，默认等所有未解决新旧 generation 和相关普通单终态后减仓；
- [ ] 首版改价/改量统一撤旧等终态后发新，不依赖自动替换；
- [ ] 旧 generation 不直接 Dead，迟到成交永不忽略；
- [ ] 每腿终态一次；pair 拒单在双腿清理和预占回滚后只重试一次；
- [ ] cancelPair 同一在途 attempt 一次请求，新 attempt 允许重试；
- [ ] cancelAll 使用 sentLocalIds+requestCount，部分成功只更新实际发送腿；
- [ ] typed backoff 与 SendBlockedFn 同步改造；
- [ ] stuck 不被单腿终态提前清除，不自动查询/解冻。

### Esunny / UFT

- [ ] Esunny Reference 为 int64，OrderId 未就绪不计撤单、不发 0；
- [ ] Offer 不合成重复成交，Match 归属经 Mock 与实测；
- [ ] Esunny 未实测前配置保持 buy_sell；
- [ ] UFT 现有行为零改动、不声明新能力，WtFutuCore/FutuQuoter 回归通过；
- [ ] CTPOpt 未改动且未配置 quote。

### 门禁与发布

- [ ] Linux 原生 ext4 全量构建及相关 test 二进制重编；
- [ ] CTest、Mock 时序、回放 golden、ABI/前端适用门禁全绿；
- [ ] 目标柜台、交易所、品种 probe 日志归档；
- [ ] 灰度与人工回退预案确认，默认生产 buy_sell 不变。

---

## 附录 A：历史证据的使用边界

- `src/WtQuoteProbe/log_v2_run1.log` 等历史记录证明：未显式填写 Bid/AskOrderRef 时，子单 OrderRef 与 QuoteRef 无稳定数值关系，现有反查会断链。
- 历史记录没有完整覆盖：替换成功、替换拒单、首回报前撤单、部分成交后替换、旧 pair 迟到成交和重连同号引用，因此这些必须进入新 Mock 与生产 probe。
- CTP/Esunny SDK 头文件用于确认字段和回调契约，不证明目标柜台在所有品种上的实际行为。
- 本文不再沿用早期“所有原生 quote 都自动替换”“三个 Ref 必须连续”“必须扩展公共 QuoteHandle”“Offer 累计量直接拆成交”等表述。
