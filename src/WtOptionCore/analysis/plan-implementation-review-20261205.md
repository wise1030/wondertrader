# 方案 P0~P3 实施复查报告（2026-12-05）

> 复查范围：`framework-alignment-upgrade-plan-20261204.md`（v3.14）全部 P0~P3 条目，
> 对照代码/测试/提交/生产服务器实况逐项核验。
> 结论先行：**开发侧完成度高、过程纪律好；但存在 1 个生产级缺口（未部署）、
> 4 个与方案不符的未完成项、若干证据薄弱点。**

## 1. 最高优先级发现：生产部署从未执行 🔴

**生产 `hft/libWtOptionCore.so` 仍为 12-04 14:32 旧构建**（md5 `0a4af5f14a54` ≠
开发侧 `12d679740f67`）。P0 的定位是"止损与前置"——针对 12-04 事故族
（日亏限额跨重启丢失、settlement 卡死无人告警、对账缺失）——但：

| 应生效的改动 | 生产实况 |
|---|---|
| P0-2 om_* 日志分类 | Runner 日志 grep `om_` = **0 处** |
| P0-3 对账 journal | `journals/` 目录**不存在** |
| §2.3 PnL checkpoint（日亏限额跨重启） | 未生效——**每日重启仍在丢盘前已实现亏损，12-04 事故暴露面持续存在** |
| P0-6 watchdog 实测触发一次（DoD） | `channel_watchdog_option.log` **不存在**（零告警或脚本静默失败不可区分——cron stderr → /dev/null） |
| 自动重启 cron（08:40/20:40） | 已装但**从未运行过**（装于周五 20:40 后；`wt_restart_option.log` 缺失属预期，周一 12-07 08:40 首跑需验证） |
| P0 DoD"部署后 journal/分类各验证一个交易日" | **未验证** |

生产进程 12-05 09:37 由手动 `bash -c pkill...` 重启（仍是旧 .so）。**方案的
P0 目的（保护生产资金）至今未达成**——这不是代码问题而是执行链断裂：
开发闭环（14/14+golden）→ 发布流程（rsync→ctest→golden→scp .new→备份→分步
SSH）从未走最后一步。

**已执行（2026-12-05 16:02，用户拍板部署）**：方案 §4 发布流程完成（md5 cc201a0c1232 + 备份 + 官方脚本重启），om_* 分类/ caps 武装（vega=5 delta=50 total=60）/ watchdog 双签名告警均已验证；**部署中发现并修复 P0-1c 配置嵌套 bug**（caps 块原在 params 顶层，代码读 pricer.alpha.caps——从未真正武装过）。待周一：journal 生成 + 重启 cron 首跑。原行动项：按方案 §4 发布流程部署新 .so，部署后验证
清单：启动日志 caps 值、om_* 分类文件生成、journal 文件生成、watchdog 人为
触发一次告警（满足 DoD）、周一验证重启 cron 首跑日志。

## 2. 与方案逐项一致性核对

### P0（7 项）：代码全 ✅，生产验证 ❌
| 项 | 代码 | 测试 | 生产 |
|---|---|---|---|
| P0-1 时效门/宽窗/caps/arbiter 跨日 | ✅ d2066905 | ✅（5+5+4 例） | ❌ 未部署 |
| P0-2 日志分类 346 处 | ✅ abb7055b | ✅ | ❌ 生产 0 处 |
| P0-3 对账 journal | ✅ 913a7f05 | ✅（7 例） | ❌ 无 journals/ |
| P0-4 配置校验扩面 | ✅ 2424ca90 | ✅ | ❌ 未部署 |
| P0-5 UI 门禁 | ✅ ca2aced9 | ✅ vitest+tsc+协议守护 | n/a（本地生效） |
| P0-6 运维守护 | ✅ 脚本+cron 已装 | ⚠ 告警从未实测触发（DoD 未验证） | ⚠ |
| P0-7 golden 门禁 | ✅ c4187a3d | ✅ 基线已提交 | n/a |

### P1：主体 ✅，4 处与方案不符
| 项 | 状态 | 核对结论 |
|---|---|---|
| §3.1 五步分解 | ✅ 5 组件落地，每增量 golden | ⚠ **DoD `<4000 行`未达**：完成时 5964，现 6290（后续功能回涨 +326 无行数守护）；`<1500` 预期差距更大。方案未显式对账此偏差 |
| §1.2 ExecuteUnit | ✅ 核心+TWAP+min_impact+expiry_flatten | ✅ inventory/vega 减仓合理排除（期权腿非期货对冲域） |
| §2.4 bar 重采样/GARCH A/B | ⚠ C7 更正合理（GARCH 本就 60s 采样），但**验收"GARCH A/B 报告"未产出**——garch_weight=0 无 A/B 证据，启用决策悬置 |
| §2.5 风控信号链工厂化 | ❌ 未做（并入 IRiskSource 待拍板；severity 展示部分已随 UI-1 完成） | 折叠合理但文档"剩余清单"未再列 §2.5 |
| §2.10 事件 QoS/TelemetryBus | ✅ eventSeq+webhook QoS+五出口水位 | ⚠ 方案原文是"五出口**收敛为** TelemetryBus（UiBridge 成为订阅者）"，实施为**统一序号域**（各出口传输路径不变）——合理的减范围，但属偏离，文档未标注 |
| SLOW/Stress 出热路径 | ⚠ 压力点（fit/stress）本已异步；选项 a 落地默认关；选项 b 测量关闭 | ⚠ **证据薄弱**：实测仅 21 个样本且时间窗集中在回放结束段（13:48:44-13:49:00），非完整 SLOW 总体；亚毫秒结论方向可信但应重测确认 |
| §3.3 测试补强 | ⚠ 部分 | **专用定价测试套件未建**（OptionPricer2 解析vs数值/IV 往返、GvvVolCurve β=0/翼外推缺位；alpha 模式/GVV 往返散落在 test_alpha_architecture/test_enhancements 有覆盖）；**ASan 变体未设** |
| §3.5 文档即代码不变量 | ❌ 未做 | PositionBook/IssuedOrderRegistry/TradingStateArbiter/OptionTimeService/AlphaMode 均无不变量头注释 |
| §3.6 错误处理分级+崩溃演练 | ❌ 未做 | 静默从"剩余清单"消失 |
| UI-2/4/5、UI-1(P1 段)、golden 确定性、per-time 归一、§3.4 时间语义 | ✅ | 均有 commit+验证，协议守护实证抓漂移 3 次 |

### P2：主体 ✅，1 项实质缺失
| 项 | 状态 | 核对结论 |
|---|---|---|
| §2.7 标定闭环 + ema_slope grid | ✅ 评估器+标定报告 | ⚠ **可复现性缺口**：CSV 提取脚本为会话内 ad-hoc python 未提交（报告 CSV 已提交，但"标定可复现"验收只满足一半）；DSB action_time=0 用合成时间戳的近似已在报告声明 |
| **UI-1 alpha 观测面板** | ❌ **未做** | 快照无 `alpha:{mode,vegaTotal,deltaTotal,capsHit}` 与 `predictor:{bps,conf,ready}`；**AlphaDiag 仍只进日志**（`CompositeOptionPricer.cpp:1835`）。§2.7 落地的是**校准统计**（dirPredResolved/HitRate/Mae），被当成了面板的替代——**这是 AtmSig 灰度硬前置，缺失则灰度上线时运营无页面可看**，与方案原文不符 |
| §2.3 checkpoint | ✅ PnL+GARCH+交叉校验 | ⚠ 验收"重启后 alpha 通道不经 warmup 直达可用（两档）"未实现（以"信号未启用"判 moot——灰度启用后即成硬欠账）；"重启恢复演练"只有单测，无端到端演练 |
| §2.6/§2.8/分解步 4-5/UI-7/MM 指标+延迟模型 | ✅ | §2.6 确认既有 QMODES 合理；§2.8 版本戳含运行时弱符号自检，质量高；UI-7 评估关闭有实测数据 |

### P3：✅
跨市场 finder（CZCE 3 位月不支持已声明）、实盘对账（三层核查+PositionGuard 告警接线）、
多策略只登记——均符合方案定位。IRiskSource 限位行动语义**仍待用户拍板**
（告警-only / 停增险 / 分级），是唯一真正 blocked 项。

## 3. 实施过程评估

**做得好**：
1. **增量纪律**：每增量 ctest 14/14 + golden（多配置）+ npm check/vitest，行为等价
   重构全程有门禁；高危特性一律 config-gated 默认关（execute_unit/order_latency_ms/
   underlying-driven）——风险控制是本方案实施的最大优点。
2. **测量驱动决策**：UI-7、SLOW-b、§2.6 都用实测数据关闭而非拍脑袋。
3. **教训内化**：镜像编辑/golden 基线两次 rsync 事故后纪律固化并写入文档。
4. **文档同步**：方案文档版本化（v3.0→v3.14）+ commit 哈希交叉引用。

**不足**：
1. **开发闭环≠交付**：P0 的验收含生产验证，但部署从未执行，"完成"汇报口径
   偏乐观（上一轮汇报称"方案所有任务已执行完毕"不准确——UI-1 alpha 面板、
   §3.3 ASan、§3.5、§3.6、GARCH A/B 依方案文本仍开放）。
2. **DoD 不对账**：行数指标未达未声明；被减范围/替代实现（TelemetryBus 收敛→
   序号域；alpha 面板→校准统计）未在文档标注为偏离。
3. **运维侧验证薄弱**：watchdog 零告警日志不可证伪；cron stderr → /dev/null。
4. **辅助工件不进库**：标定 CSV 提取脚本、SLOW 插桩测量均 ad-hoc，复现依赖会话记录。

## 4. 优化提升空间（按优先级）

1. 🔴 **执行生产部署**（阻塞其余一切生产价值）——需用户确认时机。
2. 🟠 **UI-1 alpha 观测面板**（快照化 AlphaDiag + predictor 实时值）——AtmSig 灰度
   硬前置，工作量小（快照字段+前端行），建议下一增量完成。
3. ✅ **watchdog 告警路径已实测触发**（2026-12-05 部署时，隔离 fixture 双签名）；心跳行/cron 输出改进保留为优化项。
4. 🟡 **标定可复现**：提交提取脚本（dsb→calibration CSV→grid 报告一条命令）。
5. 🟡 **SLOW-b 重测**：完整回放+样本计数+按批关联（或在文档补样本量声明）。
6. 🟡 **GARCH A/B 报告**（§2.4 验收）或显式改判"信号启用前不做"。
7. 🟢 **§3.5 不变量头注释**（一日工作量，新人接手价值高）；**§3.6 错误分级表**；
   **§3.3 ASan 发布变体**（发布 checklist 加一行）。
8. 🟢 **文档卫生**：§8.4 重启 cron 状态已过时（正文说未装、实际已装）需更正；
   建议加"剩余/悬置项汇总"节（IRiskSource 拍板、alpha EMA checkpoint 灰度前置、
   GARCH A/B、CZCE finder）。
9. 🟢 **行数守护**：给 HftOptionStrategy.cpp 加 CI/ctest 行数上限断言（如 ≤6500），
   防继续回涨。

## 5. 结论

- **一致性**：约 85% 条目与方案一致且有验证；4 项与方案文本不符（UI-1 alpha 面板
  缺失、TelemetryBus 减范围、§2.4 A/B 报告缺、§3.5/3.6 静默消失）。
- **过程**：增量范式、行为等价验证、config-gated 风险控制执行良好；主要缺陷是
  "开发完成"与"生产交付"断链、DoD 不对账。
- **最需要做的一件事**：部署。方案 P0 的全部价值在等待这一个动作。

*核验基线：origin master `da222d23`；生产 `129.211.5.54:/home/ubuntu/projects/wondertrader/dist/WtRunnerOption`（2026-12-05 09:37 进程，旧 .so md5 0a4af5f14a54）。*
