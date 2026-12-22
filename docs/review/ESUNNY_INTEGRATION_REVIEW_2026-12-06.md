# 易盛 V10 接口（ParserEsunny / TraderEsunny）对接一致性分析报告

- **日期**: 2026-12-06（当日依据官方文档二次修订、字段专项三次修订、SDK 落位与配置对齐四次修订）；2026-12-07 五次修订（全部修复项执行完毕，见 §十）
- **对象**: `src/ParserEsunny/`（行情，DstarQuoteApi）、`src/TraderEsunny/`（交易，DstarTradeApi + UdpClient）
- **参照系**: `src/ParserCTP/`、`src/TraderCTP/`（项目内最成熟的柜台封装）+ `Includes/IParserApi.h` / `Includes/ITraderApi.h` 接口契约 + **《易盛启明星V10交易API使用说明.docx》**（官方文档 V1.0.x/2021，位于 `quantbox/thirdparty/esunnyV10/current/`；版本较老但基本功能逻辑正确，已全文解析）
- **方法**: 全部源码逐行审阅（ParserEsunny 619 行 / TraderEsunny 2040 行 / UdpClient 172 行）+ 与 CTP 实现逐点对照 + 官方文档语义核对 + 构建/配置集成核查
- **性质**: 只读分析，未改动任何代码。两目录当前为 **git 未跟踪状态**。

---

## 一、总体结论

**架构骨架与项目对齐良好，功能实现处于"郑商所 AP/PF 演示级"状态，距离 CTP 封装的通用生产级有明显差距。官方文档证实：Esunny 的查询/快照模型与 CTP 根本不同（Init 自动快照 + OnApiReady 就绪 + ReqQry 按需查询），当前代码对该模型的误用是查询链路缺陷的根因。**

- ✅ **对齐良好**: 工厂导出约定、IParserApi/ITraderApi 接口实现、DLL 动态加载模式、WtKVCache 委托/订单标记缓存、entrustID 三段式方案、wrap* 枚举映射层、CMake 构建骨架、配置 schema、**UDP 报单裸协议封装与官方样例逐字段一致**、报价接口选型（ReqOfferInsertNew 适用郑商所/上期所）正确；
- ⚠️ **演示级痕迹重**: CZCE 交易所硬编码、19 个合约白名单硬编码、**快照/查询投递点错位**（快照数据挤在按需查询应答 OnRspQryFund 里投递）、多个查询接口空实现；
- ❌ **不可直接用于 WtFutuCore**: 持仓同步链路（框架 onChannelReady 依赖 queryPositions，而 Esunny 的正确姿势是 OnApiReady 快照投递——当前两者都断）、合约通用性缺失、trading_date 口径错误。

---

## 二、架构对齐度（与 CTP 封装对照）

| 维度 | CTP 封装 | Esunny 实现 | 评价 |
|---|---|---|---|
| 工厂导出 | `createParser/deleteParser`、`createTrader/deleteTrader` (EXPORT_FLAG) | 完全相同 | ✅ 对齐 |
| 接口实现 | IParserApi / ITraderApi 全方法 | 全方法均有签名（部分空实现，见 §三） | ✅ 结构对齐 |
| SDK 加载 | DLLHelper 动态加载 + Creator/Destroyer 符号 | 相同模式（libdstarquoteapi/libdstartradeapi，可配置模块名） | ✅ 对齐 |
| 委托标记缓存 | WtKVCache eid/oid（flowdir/local/broker/ 下 .sc 文件） | 相同模式相同路径约定 | ✅ 对齐 |
| entrustID 方案 | `{frontid}#{sessionid}#{orderref}` 三段式 | `{accountIndex}#{udpAuthCode}#{orderref}` 三段式（厂商语义映射） | ✅ 对齐 |
| 枚举映射层 | wrapPriceType/wrapDirectionType/wrapOffsetType/wrapOrderState 双向 | 同构双向映射表 | ✅ 对齐 |
| 配置 schema | module/active/broker/user/pass/flowdir/quick + 厂商键 | 相同 + 厂商键（frontip/frontport/appid/licenseno/orderchannel/esunnymoudle） | ✅ 对齐（一键名拼写问题见 §五） |
| CMake | SHARED lib + boost_thread/filesystem/dl + visibility hidden + -s | 相同（多了本地 INCS 与注释掉的 find_package 块） | ✅ 基本对齐 |
| 就绪模型 | CTP: 登录→结算确认→ready | Esunny: OnRspUserLogin→OnApiReady(serial)→WS_ALLREADY（厂商模型差异，合理） | ✅ 合理差异 |
| UDP 下单通道 | 无 | UdpClient + UDP 认证（orderchannel=UDP 切换） | ✅ 厂商特有，封装合理 |
| 报价推送 | onPushQuote | OnRspOffer/OnRtnOffer → onPushQuote（含拒单 onTraderError） | ✅ 对齐 |
| 行情认证 | CTP 行情**必须登录**（user/pass/broker） | **无认证直连**（`SetHostAddress`+`Start`，无 OnRspUserLogin 回调，init 不读 user/pass）；`OnApiReady()` 无参（交易版带 serialId） | ✅ 厂商差异（四次修订确认，yaml 中 user/pass 仅为 schema 对齐保留） |

---

## 三、功能对齐度矩阵（ITraderApi 逐项）

| 接口方法 | CTP 实现 | Esunny 实现 | 差距 |
|---|---|---|---|
| init | 读配置+加载DLL | 相同 | ✅ |
| connect | 创建API+注册+连接 | 创建API+DoLogin | ✅ |
| disconnect | 登出+释放 | **空实现** | ❌ |
| isConnected | 真实连接态 | **恒 true** | ❌ |
| login/logout | 发送登录/登出请求 | **桩返回 0**（实际登录在 connect 内自动完成，框架传入的凭据被忽略） | ⚠️ 生命周期偏离 |
| orderInsert | TCP 报单+错误投递 | TCP+UDP 双通道；**RSP 错误不应答投递**（拒单静默，仅日志） | ⚠️ |
| orderAction | 撤单 | TCP+UDP 撤单；`std::stol(orderID)` 无异常保护 | ⚠️ |
| quoteInsert | 报价 | 仅 TCP（ReqOfferInsertNew），无 UDP 路径 | ⚠️ |
| quoteAction | 报价撤销 | **空实现返回 0** | ❌ |
| queryAccount | 查询+投递 | **实际代码被注释，桩返回 0**（文档模型：应直连 ReqQryFund，应答 OnRspQryFund） | ❌ |
| queryPositions | 查询（队列+节流消费线程） | push 到 m_queQuery 但**全文件无 pop/无消费线程** → 请求永远不发（文档模型：应直连 ReqQryPosition + ≥5s 节流，应答 OnRspQryPosition(bLast)） | ❌ **阻断性** |
| queryOrders | 查询+投递 | **桩返回 0**（文档模型：委托由 Init 快照 OnRspOrder 覆盖，无按需接口——空实现可接受但需注释说明） | ⚠️ |
| queryTrades | 查询+投递 | **桩返回 0**（同上，成交由快照 OnRspMatch 覆盖） | ⚠️ |
| querySettlement | 结算单确认 | 桩返回 0（Esunny 无此概念，可接受） | ✅ 合理 |
| 持仓/资金/成交投递 | onRspPosition/onRspAccount/onRspTrades 各自应答点 | **全部挤在 OnRspQryFund 一个应答点投递**（依赖启动时 OnApiReady 的 ReqQryFund 时序，之后不再触发） | ❌ 投递模型错位 |
| 委托/成交回报 | onRspEntrust（仅插入应答）+onPushOrder/onPushTrade | OnRtnOrder 首见 OrderId 时补发 onRspEntrust（近似）+onPushOrder/onPushTrade | ⚠️ 语义近似 |

**行情侧（IParserApi）**: init/connect/subscribe/unsubscribe/isConnected 签名齐全；**无认证直连模型**（`SetHostAddress`+`Start` 即连，`OnApiReady()` 触发订阅，无登录回调、不读 user/pass——与 CTP 行情必须登录是根本差异）；subscribe 实际仅支持 **CZCE + 配置 commodity 白名单**（`if(strExchange != "CZCE") continue;`），unsubscribe 空实现。

---

## 四、关键缺陷清单（按严重度）

### P0 — 阻断性（接入任何策略前必须修复）

0. ~~**SDK 头文件缺失，模块当前无法编译**~~（**2026-12-06 四次修订：已完全修复**）: 原发现 `src/API/` 下无 `API_V1.0.1.19`。**已对齐 CTP 布局落位**（`src/API/API_V1.0.1.19/`：交易头文件 4 个（V1.0.1.19）+ 行情头文件 4 个（V1.0.0.7-20240410，Linux 包版）于根目录 + `linux/`（标准交易库+行情库）+ `linux_auth/`（看穿式测试密钥库交易库）+ `x64/`+`x86/`（Win 库）+ README）；**ParserEsunny 与 TraderEsunny 均已挂接 `src/CMakeLists.txt` 并编译通过**（libParserEsunny.so 167KB 零 warning / libTraderEsunny.so 257KB 仅存量 warning）。
1. **快照/查询投递模型错位（文档证实根因）**（TraderEsunny.cpp:1075-1088/1667-1689）: 官方文档明确 Esunny 为**快照模型**——`Init()` 自动查询并推送 OnRspFund/OnRspPrePosition/OnRspPosition/OnRspOrder/OnRspOffer/OnRspMatch 快照，**OnApiReady(nSerialId) 标志快照就绪**（文档 §5.3：用户收到此回调说明初始化完成）；`ReqQryFund/ReqQryPosition` 是**运行时按需查询**（应答走 OnRspQryFund/OnRspQryPosition，新版 SDK）。当前代码：① 快照数据累积在 m_ayXxx 却**挤在 OnRspQryFund（按需查询应答）里投递**——投递点错位，依赖启动时序偶然正确；② `queryPositions` push 进 `m_queQuery` 但**全文件无消费者**（对照 TraderCTP.cpp:205-225 有节流消费循环），按需查询永不发出；③ queryAccount/queryOrders/queryTrades 桩返回 0。**正确改法（文档姿势）**: 快照在 OnApiReady 统一投递 onRspPosition/onRspAccount/onRspOrders/onRspTrades（恰为框架 channel-ready 同步时点，比 CTP 查询驱动更简洁）；queryAccount/queryPositions → ReqQryFund/ReqQryPosition（建议 ≥5s 节流，文档对 ReqLastClientReqId 明确此限频）；OnRspQryFund/OnRspQryPosition 投递按需查询应答。
2. **合约索引硬编码白名单**（:1165-1174）: `OnRspContract` 只对 19 个写死的 AP/PF 合约建立 `m_contractIndex`；`getContractIdx` 对未知合约经 `operator[]` 静默返回 0 → **白名单外合约下单 ContractIndex=0（错误索引）**。文档证实 ContractIndex 是报单必填字段（UDP 样例 `req->ContractIndex = contractindex`）。
3. **CZCE 交易所硬编码**: `makeEntrust`(:226)、`makePositionItem`(:372)、`OnRspQryPosition`(:1120)、ParserEsunny `DoSubscribeMD`(:434) 均写死 "CZCE"；`makeOrderInfo/makeTradeInfo/OnRspOffer` 用 `getContract(code, "")` 空交易所——口径不一。仅郑商所 AP/PF 可用。

### P1 — 严重功能缺陷

4. **FAK 单映射为 FOK，语义改变**（:822/:879，2026-12-06 字段复核新发现）: SDK ValidType 有四档（FOK='1' 即时全部 / **IOC='2' 即时部分=FAK 语义** / GFD='3' / GIS='4'），代码 `entrust->getOrderFlag() == WOF_NOR ? GFD : FOK` 把 **WOF_FAK 与 WOF_FOK 一并映射为 FOK**——对照 CTP（TraderCTP.cpp:409-417：FAK→IOC+VC_AV 允许部分成交，FOK→IOC+VC_CV）。**WtFutuCore CloseoutExecutor 默认 use_fak=true——走强平通道时 FAK 变 FOK，流动性差合约强平要么全成要么不成，实质改变强平语义**。修复：WOF_FAK→DSTAR_API_VALID_IOC。
5. **OnRspQryPosition 泄漏且不投递**（:1115-1163）: 创建的 `pInfo` 从未 append 也从未 release（`if(bLast)` 投递块整段注释），函数实际只做无效计算+内存泄漏；`preNet/newNet` 计算后弃用。
6. **报单/撤单 RSP 错误不投递**（:1422-1474）: 文档明确 `OnRspOrderInsert/OnRspOrderDelete` 为**报单/撤单应答（含 ErrCode）**——代码仅打日志，错误投递代码整段注释——**拒单对策略不可见**（futu 的 on_entrust 错误计数/熔断依赖此通道）。UDP 模式下应答经 API 回传，同样是唯一错误通道。
7. **quoteAction 空实现**（:1070-1073）: 做市报价无法经报价通道撤销。
8. **trading_date 用日历日**（ParserEsunny.cpp:345 `getCurDate()`）: 夜盘 21:00-24:00 归属错误（对照 ParserCTP.cpp:193 取 API 的 GetTradingDay）。
9. **资源释放链断裂**: ParserEsunny::disconnect 置空不 Free（:397-406，Free 调用被注释）→ API 对象泄漏；TraderEsunny::release 同样置空不 Free（:433-440）、disconnect 空实现。

### P2 — 正确性/健壮性

9. orderInsert 重复嵌套相同条件（:824-842，死分支）+ `m_orderRef.fetch_add(0)` 不自增（依赖 makeEntrustID 先行调用的隐式契约，脆弱）；
10. `std::stol(action->getOrderID())`（:958/:977）无 try/catch——空/非数字 orderID 直接抛异常崩溃；
11. `strncpy(buffer, strr, sizeof(buffer))` 不保证 null 终止（:331，buffer[20] 未清零）→ 后续 std::string 构造越界读 UB；
12. `sprintf(strID, "%ld", long long)`（:323/:355）——Windows 下 long=32 位截断 OrderId/MatchId（应 %lld 或 fmt）；
13. `m_orderInfo`（OnRtnOrder 去重 map）无界增长，无清理；
14. `makePositionItem` 的 `availNew = TodayBuy + PreBuy − TodaySellQty`（:388-390）与 `setMargin(BuyAvgPrice×TodayBuyQty)`（无乘数/保证金率，:384）语义可疑，与 CTP 的保证金/可用口径不一致；
15. OnRspQryFund 投递后 clear 四个数组但 `m_ayPositions` 等在 OnRspPosition 中持续累积——时序错位时投递空/旧数据。

### P3 — 风格/可维护性

16. **日志**: 调用密度 65 vs CTP 28；正常流程打 ERROR（:914 "Order inserting"）、热路径每事件 INFO 全字段 dump（OnRtnOrder/OnRtnMatch/OnRtnOffer 各 20+ 字段）；中英文混杂（"发送持仓响应数据"）；
17. **硬编码**: `SetCpuId(0,1)`/`SetCpuId(2)` 绑核、日志路径 `/home/esunny/logpath/`、`SeatIndex=1`；
18. ParserEsunny: `static bool m_bReady`（跨实例共享）、`subscribe()` 起线程后立即 join（失去异步意义）、大段 std::cout 调试注释（:237-301 约 65 行）；
19. 配置键拼写 ~~`esunnymoudle`~~（**四次修订：已统一修复**）: 实际为 **Trader 侧 code+yaml 一致地错（`esunnymoudle`）、Parser 侧 code 正确（`esunnymodule`）**——两模块键名不一致。已将 TraderEsunny.cpp 与双 yaml 统一为 `esunnymodule`，重编译验证通过；
20. 大量注释掉的代码块（TraderEsunny :204-218/:695-700/:1000-1007/:1436-1454 等）与 `OnRspPosition_bak` 备份函数残留。

### 安全 — 入库前必须处理

21. **`tdtraders.yaml` 含真实账号密码**（`user: Q1071972620 / pass: Hyzb@1234`）——当前目录未跟踪是幸运的；**任何 git add 之前必须替换为占位符**（参照 ParserEsunny/mdparsers.yaml 的 `yoursimnowaccount` 写法）。预编译 .so（parsers/、traders/ 子目录）亦不应入库（dist/ 才是产物归属地）。

---

## 五、代码风格对比

| 项 | CTP 封装 | Esunny | 评价 |
|---|---|---|---|
| 成员命名 | m_ 前缀统一 | m_ 前缀为主，混入 `mtx/cv/client_Ptr/client_reqid` | ⚠️ 不统一 |
| 注释 | 英文/中文规范注释 | 大量注释代码块+备份函数 | ⚠️ 需清理 |
| 日志 | write_log 模板 + 级别克制 | 同模板但级别滥用、密度 2.3× | ⚠️ |
| 错误处理 | WTSError 投递完整 | 多处静默/仅日志 | ❌ |
| 线程模型 | 查询消费线程+节流 | 声明了队列/锁但无消费者 | ❌ 半成品 |

---

## 六、整改建议（分阶段）

**阶段 1 — 可用性修复（接入任何策略的前提）**:
1. 补查询消费线程（照搬 TraderCTP.cpp:200-230 的节流循环模式），接通 queryAccount/queryOrders/queryTrades；
2. 删除 OnRspContract 白名单，全量建立 contractIndex；getContractIdx 未命中时告警而非静默 0；
3. 交易所从合约信息推导（`contract->getExchg()`），删除全部 "CZCE" 硬编码；
4. 修复 OnRspQryPosition（投递或删除）、OnRspOrderInsert/Delete 错误投递、quoteAction；
5. trading_date 改用登录应答的 TradeDate（Trader 侧已有 m_lDate，Parser 侧需从 Trader 传递或用交易日推算）；
6. 修复 disconnect/release 释放链 + isConnected 真实语义。

**阶段 2 — 健壮性**: stol 保护、strncpy 终止、%lld、orderRef 语义梳理、m_orderInfo 清理、持仓口径对齐 CTP。

**阶段 3 — 风格与入库**: 日志级别治理、删注释代码/备份函数、~~配置键改名 esunnymodule~~（已统一）、**yaml 凭据占位符化**（当前按用户要求为真实凭据，见 §九）、.so 移出 src、~~挂接构建体系~~（**TraderEsunny 已挂接** `src/CMakeLists.txt:93`；ParserEsunny 待行情 SDK 到位后挂接；两模块 CMake 的 `SET(INCS "../../deps/...")` 覆盖全局 INCS 缺陷已修复——改为继承顶层 `${INCS}`，对齐 CTP 模块写法）。

**阶段 4 — 与 WtFutuCore 适配验证**: 阶段 1 完成后，按 WtFutuCore 的接入清单验证（onChannelReady 持仓同步/合约订阅/下单撤单/回报链/closeout），并注意 futu 侧 `stdCodeToFullCode` 等 CTP 特有约定的适配点。

---

## 七、官方文档依据与改造提升方案（2026-12-06 二次修订新增）

依据《易盛启明星V10交易API使用说明.docx》（V1.0.x/2021，全文已解析）核对。**文档版本虽老（无 OnRspQryFund/OnRspQryPosition 等新版回调），但快照模型/UDP 协议/应答语义等基础逻辑与当前 SDK（API_V1.0.1.19）一致。**

### 7.1 Esunny 与 CTP 的模型差异（文档证实，改造的方案基础）

| 维度 | CTP 模型 | Esunny V10 模型（文档 §4/§5） | 改造含义 |
|---|---|---|---|
| 初始数据 | 登录后**逐项主动查询**（持仓/资金/结算单确认） | **Init() 自动快照**：OnRspFund/OnRspPrePosition/OnRspPosition/OnRspOrder/OnRspOffer/OnRspMatch 全量推送，**OnApiReady(nSerialId) 标志就绪** | 快照累积 → **OnApiReady 统一投递**（框架 channel-ready 时点），无需查询队列 |
| 运行时查询 | 查询即应答（ReqQryXxx→OnRspQryXxx） | `ReqQryFund()/ReqQryPosition()` 无参按需查询 → OnRspQryFund/OnRspQryPosition(bLast)（新版 SDK） | queryAccount/queryPositions 直连 ReqQryXxx + ≥5s 节流（文档对 ReqLastClientReqId 明确限频，ReqQry 类同此保守） |
| 报单通道 | TCP（ReqOrderInsert） | **TCP（API 内）+ UDP 裸协议双通道**；UDP 认证码动态、绑定 IP/端口、**断线失效需重新认证**；请求号模式三档（不检测/增大/强制自增） | 现有 FillHead+sendbuf 封装与文档样例逐字段一致 ✓；重连后 OnApiReady→UdpAuth 已处理 ✓；可评估 FORCE 模式防重 |
| 报价接口 | 单接口 | **按交易所分接口**：ReqOfferInsert（中金/大商/广期）、**ReqOfferInsertNew（郑商/上期，买卖数量必须一致）** | 当前用 ReqOfferInsertNew 对 CZCE 正确 ✓；通用化时按交易所路由 |
| 丢包检测 | 无 | `ReqLastClientReqId` + OnRspLastReqId（查询间隔 ≥5s） | 未实现——UDP 模式建议补（对账增强） |
| 初始化裁剪 | 无 | `SetInitQryInfo` 裁剪初始化查询项加速就绪 | 未用——可选增强 |
| 实时数据过滤 | 无 | `SetRealTimeDataFilter(-1)` 过滤 OnApiReady 后全部实时数据 | 未用——特定场景（纯快照）可用 |
| 昨持仓 | 持仓查询含昨今拆分 | **OnRspPrePosition 昨持仓快照（当日不变）** | 未用——**与 WtFutuCore U3.1 日亏锚定的 pos_bod（BOD 快照）天然契合**，接入时可直接作为 BOD 权威源 |

### 7.2 UDP 报单协议核对（文档 §10 vs 代码）

- 报文结构（协议头 ProtocolCode+DataLen + 协议主体，1 字节对齐，**单报文 ≤1024 字节**）：代码 `sendbuf[1024]` + FillHead **逐字段一致** ✓；
- 认证样例（AccountIndex+UdpAuthCode+ReqIdMode）：代码 UdpAuth() 一致 ✓（用 NOCHECK 模式）；
- 报单样例（Direct/Offset/Hedge/OrderType/ValidType/SeatIndex/AccountIndex/UdpAuthCode/ClientReqId/ContractIndex/ContractNo/OrderQty/OrderPrice/Reference）：代码字段覆盖完整 ✓；
- **文档明确 ClientReqId 按认证时的请求号模式填写**——NOCHECK 下自增即可 ✓；
- 文档支持**单报文多协议消息（批量报单）**——代码未用（增强项，对做市批量挂撤有价值）；
- 撤单必填 OrderId（文档 §11：撤单请求变更委托号为整型+添加系统号）——代码 `std::stol(orderID)` 语义正确但需异常保护（P2-10）。

### 7.3 协议变更佐证（文档 §11）

- **委托号/成交号类型变更为整型**（V1.0.1.0）——代码 `sprintf("%ld", long long)` 在 Windows（long=32 位）**截断**（P2-12 升级为有据缺陷，应 %lld/fmt）；
- 报单引用（Reference）类型变更——代码 uint32_t 与当前 SDK 一致 ✓；
- UDP 请求 1 字节对齐——代码 FillHead 直接结构体覆写 sendbuf，依赖编译器对齐设置，**建议补 `#pragma pack(1)` 或 static_assert 对齐断言**（文档明确 1 字节对齐，代码依赖默认对齐恰为 1 的偶然性未锁定）。

### 7.4 改造提升方案（文档姿势版，替代/细化 §六 阶段 1）

1. **快照投递重构（替代查询队列方案）**: 删除 m_queQuery 死队列；OnRspFund/OnRspPrePosition/OnRspPosition/OnRspOrder/OnRspOffer/OnRspMatch 累积 → **OnApiReady 统一投递**（onRspAccount/onRspPosition/onRspOrders/onRspTrades + 清数组）——与框架 channel-ready 同步时点精确对齐；
2. **按需查询直连**: queryAccount→ReqQryFund、queryPositions→ReqQryPosition（≥5s 节流戳），OnRspQryFund/OnRspQryPosition(bLast) 投递应答；queryOrders/queryTrades 文档无对应按需接口（快照模型已覆盖）→ 保持空实现并注释说明；
3. **错误通道补全**: OnRspOrderInsert/OnRspOrderDelete 按 ErrCode 投递 onRspEntrust(err)/onTraderError（文档明确其为报单/撤单应答）；
4. **UDP 增强（可选）**: ReqLastClientReqId 周期对账（≥5s）、FORCE 请求号模式评估、批量报单；
5. **对齐断言**: UDP 结构体补 pack(1)/static_assert；
6. **BOD 协同**: OnRspPrePosition 昨持仓快照接入 FutuPortfolio pos_bod（U3.1 口径的天然数据源）；
7. 其余（白名单/交易所硬编码/释放链/trading_date/日志/凭据）同 §六 阶段 1-3。

### 7.5 文档与当前 SDK 的版本差（记录在案）

文档 V1.0.1.x（2021）无 OnRspQryFund/OnRspQryPosition/OnRspUdpAuth 之后的部分新回调；当前 SDK API_V1.0.1.19 已含（代码 override 齐全）。**以头文件 API_V1.0.1.19/DstarTradeApi.h 为最终契约，文档仅作语义参考**——二者冲突处以头文件为准。

---

## 八、报单字段与订单 ID 专项复核（2026-12-06 三次修订，SDK 头文件+文档样例+CTP 三方对照）

### 8.1 报单结构字段对照（DstarApiReqOrderInsertField 15 字段）

| SDK 字段 | 代码填充 | 对照结论 |
|---|---|---|
| Direct/Offset | wrapDirectionType/wrapOffsetType 双向映射 | ✅ 与 CTP 同构 |
| Hedge | 硬编码 DSTAR_API_HEDGE_SPECULATE | ⚠️ CTP 从 entrust 取套保标志；futu 全投机可接受，通用化需接线 |
| OrderType | WPT_ANYPRICE→MARKET / WPT_LIMITPRICE→LIMIT / **其余→NONE** | ⚠️ WPT_BESTPRICE/WPT_LASTPRICE 及 CTP 扩展价型（WTSTypes.h:143-155）不支持——futu 纯限价无影响 |
| **ValidType** | **非 NOR 一律 FOK** | ❌ **FAK→FOK 语义改变（P1-4）**；SDK 有 IOC 可用 |
| SeatIndex | 硬编码 1（指定席位） | ⚠️ 文档：0=轮询席位；建议可配置（文档样例亦用 1） |
| AccountIndex/UdpAuthCode | 登录应答缓存 | ✅ |
| ClientReqId | client_reqid++（NOCHECK 模式） | ✅ 文档：NOCHECK 无要求 |
| ContractIndex | getContractIdx（白名单外静默 0） | ❌ P0-2 |
| ContractNo | strncpy(..., sizeof-1) | ✅ |
| OrderQty/MinQty/OrderPrice | entrust 直填 / MinQty=0 | ✅ |
| Reference | fetch_add(0) 不自增 + 重复嵌套条件 | ⚠️ P2-9（依赖 makeEntrustID 先行的隐式契约） |

**结论**: 15 字段全部填充、UDP 路径与文档 §10.2 样例逐字段一致；缺陷集中在 ValidType（FAK）与 ContractIndex（白名单）。

### 8.2 订单 ID 字段复核（用户关注点）

- **字段选择**: Esunny 用 `OrderId`（**unsigned long long**，DstarApiOrderIdType，交易所系统委托号，文档称"委托号"）写入 `WTSOrderInfo::setOrderID`——**语义等价于 CTP 的 OrderSysID**（CTP 为字符串直存），选型正确 ✓；撤单链路自洽：`orderAction` 从 `action->getOrderID()` 经 `std::stol` 回填 `req.OrderId` ✓（CTP 同模式：OrderSysID 直传）。
- **格式缺陷（两处）**: ① `sprintf(strID, "%ld", val)`（:323/:355，OrderId 与 MatchId 同病）——Linux long=64 位碰巧正确，**Windows long=32 位截断**；文档 §11"委托号/成交号变更为整型"佐证其为 64 位整型，应 `%llu`/`unsigned long long` 或 fmt。② `std::stol`（:958/:977）——**有符号 long 解析 unsigned long long**：OrderId 超 2^63 或 Windows 超 2^31 时抛异常/截断，且无 try/catch——应 `std::stoull` + 异常保护。
- **TradeID**: `setTradeID(MatchId)` 同 %ld 问题；`setRefOrder(OrderId)` ✓ 与 CTP setRefOrder(OrderSysID) 同语义。
- **去重键**: `m_orderInfo[OrderId]`（OnRtnOrder 首见补发 onRspEntrust）——键类型 long long ✓，但无界增长（P2-13）。

### 8.3 报价结构字段对照（DstarApiReqOfferInsertNewField 13 字段）

代码填充 BuyOffset/SellOffset/AccountIndex/ClientReqId/ContractIndex/ContractNo/BuyPrice/SellPrice/SeatIndex/BuyOrderQty/SellOrderQty/Reference 共 12 字段 ✓；**ReplaceId 未显式赋值**——依赖 memset 零值恰等于 `DSTAR_API_REPLACE_NORMAL(=0)`（普通报价）**偶然正确**，应显式赋值+注释（文档 §5.2：REPLACE_NORMAL=普通报价，REPLACE_LAST=顶单）；EnquiryNo（询价号）未填——普通报价可空 ✓。

### 8.4 OrderState 映射覆盖（SDK 13 状态 vs wrapOrderState 8 分支）

已覆盖 ACCEPT/QUEUE/PARTFILL/FILL/FAIL/DELETE/LEFTDELETE/SYSDELETE ✓；未覆盖 APPLY('3' 行权)/SUSPENDED('4' 挂起)/TRIGGERED('5')/TRIGGERING('E') 等落入 default=WOS_Submitting——**SUSPENDED（挂起）映射为"提交中"语义偏差**（P3，期货普通委托不触及，行权/策略单场景需补）。

### 8.5 代码格式对照（用户关注点）

| 项 | CTP | Esunny | 结论 |
|---|---|---|---|
| 缩进 | tab 为主（TraderCTP 1234 tab 行/0 空格行） | tab 为主（1148/2）；ParserEsunny 混 17 空格行 | ✅ 基本一致，ParserEsunny 小瑕疵 |
| 空指针 | 纯 NULL（58/0） | **NULL/nullptr 混用（42/12）** | ⚠️ 与项目旧代码（NULL 主导）不统一 |
| 成员命名 | m_ 前缀统一 | m_ 为主，混入 mtx/cv/client_Ptr/client_reqid | ⚠️ |
| write_log 模板 | 各模块自带同款 | 同款（fmtlib） | ✅ 项目惯例 |
| 注释语言 | 英文为主 | 中英混杂+大段注释代码 | ⚠️ |

### 8.6 复核结论

报单/报价字段填充**完整度良好**（15/15、12/13），UDP 封装与文档样例一致；**三处实质缺陷**：FAK→FOK（P1-4，影响 futu 强平语义）、OrderId 格式化/解析（%ld+stol，跨平台截断+异常风险）、ReplaceId 零值依赖。订单 ID 字段选型（OrderId≈OrderSysID）正确，链路自洽。

---

## 九、SDK 落位与配置对齐执行记录（2026-12-06 四次修订）

按"对齐 CTP 项目使用方式"执行，全部完成并编译实证。

### 9.1 SDK 落位（对齐 CTP 布局）

`src/API/API_V1.0.1.19/`（交易来源 `quantbox/thirdparty/esunnyV10/1.0.1.19-20240118/`，适用柜台 38.1+；行情来源 `quantbox/thirdparty/esunnyV10/启明星V10API/易盛启明星V10行情API_V1.0.0.7-20240410/`，**行情/交易独立版本号**）:

```
API_V1.0.1.19/
  DstarTradeApi*.h ×4              # 交易 API 头文件 (V1.0.1.19)
  DstarQuoteApi*.h ×4              # 行情 API 头文件 (V1.0.0.7-20240410, Linux包版/LF; 与Win包仅行尾差异已核)
  linux/libdstartradeapi.so        # 交易 标准版 (md5 1aec96b3...)
  linux/libdstarquoteapi.so        # 行情 (md5 13e990f5..., ELF 64-bit x86-64)
  linux_auth/libdstartradeapi.so   # 交易 看穿式测试密钥库版 (md5 09293152...) —— 连仿真/穿透式测试环境用
  x64/libdstarquoteapi.dll/.lib    # 行情 Win64
  x86/libdstartradeapi.dll/.lib    # 交易 Win32 (PE32 80386 实证)
  x86/libdstarquoteapi.dll/.lib    # 行情 Win32
  README.md                        # 内容清单 + 双版本来源 + 测试环境参数
```

布局与 `API/CTP6.3.15/`（头文件根目录 + linux/ + x64/ + x86/）一致；两版 linux 交易库并存参照 CTP `_se` 后缀惯例以目录区分。

### 9.2 构建挂接与修复

- `src/CMakeLists.txt` 挂接 `ADD_SUBDIRECTORY(ParserEsunny)`（:70）与 `ADD_SUBDIRECTORY(TraderEsunny)`（:96）；**两模块均编译通过**：`libParserEsunny.so`（167KB，零 warning）、`libTraderEsunny.so`（257KB，仅存量 warning：CZCE 字符串常量转 char* 等）；
- **修复 CMake INCS 覆盖缺陷**（新发现）: 两模块 `SET(INCS "../../deps/spdlog-1.9.2/include")` 覆盖顶层全局 `${INCS}` 且相对路径在非原始布局下失效（rsync 构建即断）——已删除，继承顶层 `${INCS}`（对齐 TraderCTP 写法）。

### 9.3 配置文件（真实凭据，与官方测试环境核对一致）

- `TraderEsunny/tdtraders.yaml`: frontip `61.163.243.173` / frontport `6668`（TCP查询通知）/ port `6666`（UDP下单）/ appid+licenseno+authcode `Demo_TestCollect` / user `Q1071972620` / orderchannel `TCP`（可切 UDP）——与《V10测试环境.txt》逐项一致 ✓；schema 对齐 CTP tdtraders（active/id/module/savedata/riskmon + 厂商键）✓；
- `ParserEsunny/mdparsers.yaml`: host `61.163.243.173` / port `6161` / commodity `AP|PF` / user/pass 真实凭据——**注意：行情 API 为无认证直连模型，代码不读 user/pass**（仅为 schema 对齐保留）；行情端口 6161 未见于官方测试环境文档（文档仅列交易 6666/6668），沿用原配置；
- **键名统一**: `esunnymoudle`→`esunnymodule`（TraderEsunny.cpp:140 + 双 yaml），重编译通过。

### 9.4 行情 vs 交易 API 模型差异（四次修订新确认）

| 维度 | 交易 API（TraderEsunny） | 行情 API（ParserEsunny） |
|---|---|---|
| 认证 | SetLoginInfo（user/pass/appid/authcode）+ OnRspUserLogin | **无认证**（SetHostAddress+Start，无登录回调） |
| 就绪 | OnApiReady(**serialId**) → 快照结束 | OnApiReady() **无参** → 触发订阅 |
| 订阅 | — | Subscribe 按合约，CZCE 硬编码 |

### 9.5 运行时部署提醒

代码经 `getBinDir() + wrap_module("libdstartradeapi")` 动态加载——部署时须将对应版本 `libdstartradeapi.so`（标准或 linux_auth 看穿式版）拷至运行 bin 目录（同 CTP `thosttraderapi_se.so` 惯例）；连仿真穿透式环境应使用 `linux_auth/` 版。

---

## 十、修复执行记录（2026-12-07，全部修复项落地）

报告所列 P0/P1/P2/P3 修复项已全部执行（仅"凭据占位符化"按用户要求保留真实凭据、UDP 批量报单等标注可选的增强项未做），双模块编译通过 + 全量构建无回归。

### 10.1 TraderEsunny（交易）

| 项 | 修复内容 |
|---|---|
| P0-1 快照/查询模型 | **OnApiReady 统一投递快照**（onRspAccount/onRspPosition/onRspOrders/onRspTrades + 清空，替代原 OnRspQryFund 错位时序，删除启动时自动 ReqQryFund）；**queryAccount→ReqQryFund、queryPositions→ReqQryPosition 直连 + 5s 节流**（m_lastQryFundMs/m_lastQryPosMs）；**OnRspQryFund 改为按需资金应答**（单元素数组投递即释放，不动快照数组）；**OnRspQryPosition 重写为按需持仓应答**（独立 m_ayQryPositions 累积、bLast 投递 onRspPosition——与框架 onLoginResult→queryPositions→onRspPosition 同步链路精确对接）；删除 m_queQuery 死队列及 m_mtxQuery/m_bInQuery |
| P0-2 白名单 | OnRspContract **全量建立** contractIndex + 新增 m_mapContractExchg（ExchangeId 单字符→CTP 风格代码：Z/S/I/C/D/F/G→CZCE/SHFE/INE/CFFEX/DCE/GFEX/SGE）；getContractIdx 改 find 语义，**未命中返回 -1 并 ERROR 告警**；orderInsert/quoteInsert 前置校验 contractIdx<0 直接拒绝下单 |
| P0-3 CZCE 硬编码 | 新增 getExchangeOf()（映射未命中回退 CZCE）；makeEntrust/makeOrderInfo/makeTradeInfo/makePositionItem/OnRspOffer/OnRtnOffer 全部改用合约快照推导交易所，**全文件 getContract(code,"") 已清零** |
| P1-4 FAK→FOK | orderInsert 两路 ValidType：**WOF_FAK→DSTAR_API_VALID_IOC**（对齐 CTP IOC+VC_AV）、WOF_FOK→FOK、其余 GFD |
| P1-5 QryPosition 泄漏 | 随 P0-1 重写消除（makePositionItem 双向构造+bLast 投递，无泄漏） |
| P1-6 RSP 错误投递 | OnRspOrderInsert/OnRspOrderDelete：ErrCode≠0 时构造 WTSError（WEC_ORDERINSERT/WEC_ORDERCANCEL）**投递 onTraderError**（UDP 模式唯一拒单通道打通） |
| P1-7 quoteAction | 实现：stoull(OrderID)+try/catch → ReqOrderDelete（Esunny 无独立撤报价接口，报价撤销同走 OrderDelete） |
| P1-9 释放链 | release/disconnect 均 m_funcDestroyer 释放 API + UDP Close + 状态复位；isConnected 改 m_bReady && WS_ALLREADY 真实语义 |
| P2-9 Reference | 三路（orderInsert UDP/TCP、quoteInsert）统一为 extractEntrustID(entrustID) 提取，失败回退 fetch_add(1) 自增；删除重复嵌套死分支与 fetch_add(0) 隐式契约 |
| P2-10 stol | orderAction/quoteAction 统一 stoull+try/catch，非法 OrderID 拒绝并 ERROR |
| P2-11 strncpy | makeTradeInfo buffer 显式清零 + sizeof-1 边界；orderInsert TCP 路 reqOrder 补 memset |
| P2-12 %ld | makeTradeInfo MatchId/OrderId 两处 → %lld（64 位无截断） |
| P2-13 m_orderInfo 无界 | OnRtnOrder 终态（FILL/FAIL/DELETE/LEFTDELETE/SYSDELETE）erase，非终态计数 |
| P2-14 持仓口径 | makePositionItem：margin/PositionCost **×合约乘数 volScale**（对齐 CTP PositionCost 含乘数口径）；可用=总买/卖持仓（删除错误的 TodaySellQty 扣减） |
| P3 日志 | OnRtnOrder 26 字段 dump→DEBUG、OnRspPosition 热路径→DEBUG、userTag→DEBUG、"Order inserting" ERROR→INFO；热路径日志密度大幅收敛 |
| P3 SeatIndex | 硬编码 1 → 配置 seatindex（缺省回退 1），orderInsert/orderAction/quoteInsert/quoteAction 四处统一 m_seatIndex |
| §7.4-5 对齐断言 | `static_assert(sizeof(DstarApiHead)==4)` 锁定 1 字节对齐（两 u16 恰好无填充，防未来字段变更） |
| §7.4-6 BOD 协同 | OnRspPrePosition 缓存 m_mapPrePos（昨持仓快照，U3.1 日亏锚定权威源） |
| §8.3 ReplaceId | quoteInsert 显式 `DSTAR_API_REPLACE_NORMAL`（消除 memset 零值依赖） |
| §8.4 SUSPENDED | wrapOrderState default 补注释（行权/挂起/触发单场景需补映射） |
| 其他 | OnRspPosition_bak 死函数删除（3438 字节）；queryOrders/queryTrades 空实现补快照模型注释；m_ayQryPositions 构造/析构管理 |

### 10.2 ParserEsunny（行情）

| 项 | 修复内容 |
|---|---|
| P1-8 trading_date | 夜盘（>=20:00）启动归属下一自然日（原日历日直取）；周五夜盘偏差注释说明（权威交易日以交易通道 TradeDate 为准） |
| P1-9 释放链 | disconnect 恢复 m_funcDestroyer 释放（原置空不 Free 泄漏）；isConnected 改 m_pUserAPI && m_bReady 真实语义 |
| P0-3 订阅硬编码 | 新增 mapExchgForQuote()（CZCE→ZCE 已验证，其余交易所跳过+WARN 不臆造格式）；unsubscribe 实现（UnSubscribe，同格式转换） |
| P3-18 static 共享 | m_bReady static→实例成员（多行情通道干扰消除），lambda 捕获修正 |
| P3-18 订阅异步 | subscribe 移除 join 改 detach（恢复异步语义）；DoSubscribeMD cv.wait→wait_for 60s 超时防护 |
| P3-17 绑核 | SetCpuId(2) 硬编码 → cpuid 配置（未配置不绑核） |
| P3-20 清理 | OnRtnQuote 开头 5909 字节 std::cout 调试注释块删除 |

### 10.3 验证

- `cmake --build ~/build/u2rel --target ParserEsunny TraderEsunny`：双模块编译通过（libParserEsunny.so / libTraderEsunny.so）；
- **全量构建无回归**（cmake --build ~/build/u2rel -j 18 全部 target built，零 error）；
- 运行时行为验证（连易盛仿真环境实测登录/快照/订阅/报单链路）待部署窗口执行——建议按 §7.4 顺序：先 TCP 通道验证快照投递与持仓同步，再切 UDP 验证报单/撤单与错误投递。

### 10.4 未执行项（记录在案）

- yaml 凭据占位符化：按用户要求保留真实凭据（目录维持 git 未跟踪）；
- UDP 增强（ReqLastClientReqId 周期对账 / FORCE 请求号模式 / 单报文批量报单）：报告标注可选，待实盘需要时立项；
- 行情订阅 SHFE/DCE/CFFEX 等交易所格式映射：未经实盘验证不臆造，接入对应交易所时补 mapExchgForQuote；
- WPT_BESTPRICE 等 CTP 扩展价型：futu 纯限价无影响，通用化时补 wrapPriceType；
- Hedge 套保标志接线：futu 全投机，通用化时从 entrust 接线。

---

### 10.5 远程部署与联调实测（2026-12-07 下午）

部署 `libParserEsunny.so`/`libTraderEsunny.so` + SDK 库（`libdstarquoteapi.so`→parsers/、`libdstartradeapi.so`→traders/）至 129.211.5.54 生产 dist，配合 WtFutuCore 做市策略（futu_mm_ec_live，INE.ec2701/ec2612）实测，发现并修复三个部署期问题：

| # | 问题 | 根因 | 处置 |
|---|---|---|---|
| D1 | 模块加载失败 | 框架从 `parsers/`、`traders/` 子目录加载（非 dist 根） | 库就位子目录 |
| D2 | 启动即段错误 | `getBinDir()` 用 dladdr 解析返回**模块所在目录**（非 runner 目录）→ SDK 库必须放模块同目录；且 init 缺判空，dlopen 失败→空函数指针调用 | SDK 库 cp 至 parsers//traders/；init 补 load_library/get_symbol/creator 三处判空+stderr 追踪 |
| D3 | GetSystemInfo 返回 -7 | **-7=获取BIOS序列号失败**；SDK 头文件注明非 root 需开 `/sys/class/dmi/id/product_serial` 读权限；runner 以 ubuntu 用户运行，文件为 root 400 | `sudo chmod o+r` 两个 product_serial 文件（重启失效，长期方案需 udev 规则） |

**链路验证结果**：
- ✅ 行情：ParserEsunny 无认证直连 61.163.243.173:6161 成功（V1.0.0.7-20240410），OnApiReady→订阅→tick（probe 实测 AP701=5723/CF701=15475/EC2701=3277）；
- ✅ 交易协议：TCP 6668 连接成功、穿透式采集/提交成功、登录协议跑通（官方 demo 交叉验证）；
- ❌ **交易登录 ErrCode=20060（唯一阻断）**：官方 demo 用 SDK 自带账号 Q597682125 登录成功（error:0 + authcode 下发 + 10458 合约快照，含 EC2612/EC2701/AP701 等）；同环境同代码换 Q1071972620 → 20060（SDK 错误码表外，柜台扩展码，指向**账号未注册/过期/未授权**）。20060 与代码无关，需用户确认/重新注册仿真账号（https://wj.qq.com/s2/13410982/19c8/）；
- ✅ 品种适配（实测新增修复）：行情服务 `61.163.243.173:6161` **品种范围有限**——SHF/DCE/CFE 全系无行情（-13=UNKNOWN_CONTRACT），**ZCE 与 INE 部分品种有**（AP701/CF701/EC2701 实测有实时价）；修复合约代码大小写（易盛全大写 AO2701 ↔ 框架 SHFE/DCE/INE 小写 ao2701、CZCE 大写 AP610）与月份解析（split("|") 替代郑商所 3 位月硬编码）；
- ✅ futu 策略联调：futu_mm_ec_live 全组件启动（SpreadArbitrage/ThetaGrid/热参系统），行情订阅成功（INE|F|EC|2701/2703），因 15:00 收盘未验到 tick→策略行为，夜盘窗口（21:00 后）续验；交易通道 20060 阻塞下单，账号修复后走通全链路。

**待办**：①用户确认/重注册易盛仿真账号（20060）；②夜盘 tick→策略→下单全链路验证；③SDK 库落位约定（模块同目录）写入部署手册；④DMI 权限长期化（udev 规则）。

---
### 10.6 Fallback 三点审计修复实施（2026-12-07 晚，§10.5 同日）

对 §十 前置的 fallback 三点审计（134 处标记、核心路径精读）识别的 3 高危 + 6 中危完成复核与修复实施。审计结论与复核修正记录于对话（含 H2 可达性修正：arb tick 流经策略层 :854 直喂绕过 Coordinator :956 门控；0.2 缺省为已实证事故模式残留——assembler:491 注释"EC 实际 0.5 → 偏差 2.5 倍"；H1 最优方案修正为对齐既有 cost_basis_stale 降级模式）。

| 项 | 修复内容 | 位置 |
|---|---|---|
| H1a | warn 条件缺口补全：`anchor_valid=true && preclose≡0`（通道未填 PreClose 字段）分支纳入告警（原仅覆盖 pos_bod 未快照分支，该场景永不告警静默退化） | FutuPortfolio.cpp updateDailyPnL |
| H1b | `markToMarket` 补 `lastPrice>0` 门（与 onTick 写入口径一致），消除"last_price 被上游 0 值打回 → 静默镜像"第三条路径 | FutuPortfolio.cpp |
| H1c | 新增 `FutuPortfolio::hasInvalidCloseBasis()`（pos_bod 已快照但 preclose 缺失且 last 有效）；`determineActionWithCategory` 并入 `close_basis_invalid` 参数——日亏 CRITICAL 且昨收锚缺失 → 降级 REVERSIBLE HALT + WARN（对齐 :395 cost_basis_stale 既有先例，退化口径读数不得驱动不可逆平仓） | FutuPortfolio.h/.cpp、FutuRiskMonitor.h/.cpp、RiskCoordinator.cpp |
| H2 | Executor 腿 tick_size 缺省 **0.2 删除** → 未注册时**拒绝执行信号**（onArbSignalDropped 释放 in_flight 防 pair 卡死）+ 60s 限频 ERROR；数据缺陷不自愈，defer 无意义 | AsyncArbitrageExecutor.cpp/h（新增 _last_ticksize_drop_ms） |
| M4 | ThetaGrid OPEN 信号 touch 缺失不再回退 leg_price 开仓 → confidence=0 交置信度闸丢弃（复用 onArbSignalDropped 释放链）+ 60s 限频 WARN——无盘口时刻不激进入场 | ThetaGridStrategy.cpp/h（新增 _last_touch_warn_ms） |

**验证**：WtUftCore + TestUnits 全量构建零 error；TestUnits 257 测 253 过——4 失败均为既有环境项（test_session/test_shm + theta_grid 两例 CSV 数据缺失，失败发生于数据加载断言，与本次改动无关）；libWtUftCore.so（md5 f5964168...）已部署远程并重启生效。

**遗留验证（夜盘窗口）**：①Esunny 行情 preclose 实际值（决定 H1a 告警是否触发/主路径是否生效）；②20:09 观察到仿真服务交易时段外行情/交易均断开（-1/-5，自动重连正常），21:00 开盘后确认自愈；③夜盘 tick→策略→（账号修复后）下单全链路。

### 10.7 中危项处理实施（2026-12-07 晚，M 系五项）

§10.6 高危修复后，剩余中危项复核（三处判定修正：M2 降级为死代码、M5 确认不可达、M6 生产已配）并实施：

| 项 | 修复内容 | 位置 |
|---|---|---|
| M1 读侧 | seedBilateralStatsFromFile 三类分支显式日志：文件缺失 INFO（fresh accumulate）、逐合约 parse 失败 WARN、聚合结果 INFO（seeded/missing/parse_failed）——"续算 vs 从零累计"基线切换从此可观测 | StrategyCoordinator.cpp |
| M1 写侧（复核新增） | appendBilateralLine open 失败/短写 WARN（60s 限频）——防"写失败→次日无 seed→静默 fresh"潜伏 | StrategyCoordinator.cpp |
| M2 | **死分支删除（用户裁定 A）**：TradeFlowSignalSource 的 onTrade() 全库无调用者（设计后未接线，_trade_count 恒 0），"SSOT 优先双路径"实为单路径；删除 onTrade/TradeSample/_trade_history RingBuffer/6 成员（188→104 行），update() 直走 MarketDataContext::TradeFlowTracker 唯一路径 + 注释说明权威实现位置。测试 TradeFlowFallbackInvalidWithoutSamples 不受影响（走保留的回退路径+显著性门） | signals/TradeFlowSignalSource.h |
| M3 | vpinWeight 补加载期边界校验 + WARN + fallback 0.5 —— 对齐同段 adverseThreshold/vpinThreshold 既有先例（原漏网参数，越界值静默生效至运行时防御）；运行时防御保留为第二层 | ToxicFlowDetector.h |
| M5 | fallback_spread 硬编码 2.0 → **quoter 配置值链**（spread_opt → tc.quoter->config().base_spread → 2.0 末级）：quoter._cfg.base_spread 接收热参/配置装配，是 spread_opt 外最贴近主路径的量纲一致来源；末级 2.0 仅双缺失（做市关闭、报价链路不跑）时可达 | StrategyCoordinator.cpp:1346 |
| M6 | windowSize=0 加载期 WARN + 回退 100（对齐 fromVariant 模式）+ 消费侧注释澄清 SpreadCalculator 缺省 200 不在本链路 | CorrelationManager.h/.cpp |

**验证**：WtUftCore + TestUnits 全量构建零 error；253/257 与基线一致（4 失败均为既有环境项）；已部署远程（md5 同 §10.6 f5964168...）并重启——20:41 行情恢复（EC2701/2703 订阅成功，仿真服务夜盘前恢复开放），BILATERAL_STATS init 2/2，交易登录仍 20060（账号问题待用户处理）。

**夜盘观察点更新**：H1a preclose 告警窗口开启（首个 tick 到达后 grep `close-basis` 判断主路径/退化）；M1 日志（`[BILATERAL] seed`）观察重启续算状态。

## 附录 — 证据索引

| 发现 | 位置 |
|---|---|
| 查询队列无消费者 | TraderEsunny.cpp:1075-1088（push）vs TraderCTP.cpp:205-225（pop+节流） |
| 合约白名单 | TraderEsunny.cpp:1169（19 个写死合约） |
| CZCE 硬编码 | TraderEsunny.cpp:226/372/1120/1279; ParserEsunny.cpp:434 |
| OnRspQryPosition 泄漏 | TraderEsunny.cpp:1115-1163 |
| RSP 错误不投递 | TraderEsunny.cpp:1422-1474（注释块 :1436-1454） |
| 投递挤在 OnRspQryFund | TraderEsunny.cpp:1667-1689 |
| trading_date 日历日 | ParserEsunny.cpp:345 vs ParserCTP.cpp:193 |
| 凭据明文 | TraderEsunny/tdtraders.yaml（user/pass） |
| 工厂导出对齐 | 四模块 EXPORT_FLAG createParser/createTrader 一致 |
| 快照模型（文档） | 说明.docx §5.3: OnRspFund/OnRspPosition/OnRspOrder/OnRspMatch="Api初始化过程中查询"；OnApiReady="Api完成初始化工作" |
| UDP 协议（文档） | 说明.docx §10: 协议头+主体 1 字节对齐、单报文 ≤1024、认证码动态绑定 IP/端口、请求号三模式 |
| 整型委托号（文档） | 说明.docx §11 表2: "变更委托号、成交号类型为整型"（V1.0.1.0）——佐证 %ld 截断缺陷 |
| 报价接口选型（文档） | 说明.docx §5.2: ReqOfferInsertNew 适用郑商所/上期所（买卖数量一致）——代码选型正确 |
| ValidType 四档（SDK） | DstarTradeApiDataType.h:244-247: FOK/IOC/GFD/GIS——IOC 即 FAK 语义，代码未用（P1-4） |
| OrderId 类型（SDK） | DstarTradeApiDataType.h:206: `typedef unsigned long long DstarApiOrderIdType` |
| REPLACE_NORMAL=0（SDK） | DstarTradeApiDataType.h:211——quoteInsert 依赖 memset 零值偶然正确 |
| SDK 头文件缺失 | ~~src/API/ 无 API_V1.0.1.19 目录~~ **已落位**（§九 9.1，含行情 V1.0.0.7-20240410）；行情源 `quantbox/.../启明星V10API/易盛启明星V10行情API_V1.0.0.7-20240410/`（Linux 库 ELF 64-bit 实证） |
| 编译验证（四次修订） | `cmake --build ~/build/u2rel --target ParserEsunny TraderEsunny` 双双通过：libParserEsunny.so 167KB 零 warning / libTraderEsunny.so 257KB |
| 测试环境参数 | V10测试环境.txt: IP 61.163.243.173/123.161.206.213、UDP 6666、TCP 6668、AuthCode/APPID=Demo_TestCollect——与 tdtraders.yaml 一致 |
| 行情无认证 | ParserEsunny.cpp 全文无 user/pass/Login 读取；init=SetHostAddress+Start（:84-121）、OnApiReady() 无参（:194） |
