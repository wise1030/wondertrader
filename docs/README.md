# WonderTrader 文档索引

`WonderTrader` 的官方文档地址：<https://wondertrader.github.io/#/>

## 框架通用文档

- [`ARCHITECTURE.md`](ARCHITECTURE.md)：WonderTrader 整体架构与模块划分
- [`DEPLOY.md`](DEPLOY.md)：通用编译、安装与部署指南

## WtOptionCore 期权做市引擎（生产基线见运维手册 §7；文档含原生报价 / RFQ v6.3 代码口径，2026-12-23 更新）

> 原生报价与 RFQ 相关代码已合并 `master`，**默认关闭（`buy_sell` + `enable_rfq_response=false` + `md_rfq_enabled=false`）**；线上实际运行版本以发布记录与线上配置为准，不要把文档更新等同于已上线开启。

- [`../src/WtOptionCore/README.md`](../src/WtOptionCore/README.md)：**引擎项目详细说明**（架构、核心模块、IV 定价链路、线程模型与 AEP 队列配额/RFQ 独立队列、原生报价与 RFQ 链路与参数要点、性能模型、回放验证、构建测试）
- [`OPTION_CONFIG_GUIDE.md`](OPTION_CONFIG_GUIDE.md)：**策略与网关参数说明文档**（加载链路、校验门禁与校验范围盲区、全键参考与默认值、`orderManager` 报价真值表、**§5.3 RFQ 参数量纲/作用域真源/边界收敛、§5.4 CTP/Esunny 网关 RFQ 参数与自检脚本**、死键黑名单、热参覆盖规则、三类场景示例、Batch A/B 灰度开关）
- [`OPTION_OPS_MANUAL.md`](OPTION_OPS_MANUAL.md)：**项目部署运维手册**（生产拓扑、crontab、日常巡检含 RFQ 指标、标准发布 SOP 含插件同批与 SDK `.so` 目录核对、回滚 SOP、常见故障处置含 RFQ 专项、人工 `RFQRESPOND/RFQIGNORE` 命令、**§8 RFQ 灰度启用与回退 SOP**、历史线上状态备忘）
- [`../src/WtOptionCore/analysis/native-quote-and-rfq-fullchain-design-2026-12-21.md`](../src/WtOptionCore/analysis/native-quote-and-rfq-fullchain-design-2026-12-21.md)：原生报价与 RFQ 全链路设计文档（最新权威口径见 **v6.3 §0.7**：CTP 按交易所 TD/MD 分流、`ForQuoteSysID` 分交易所填写、CFFEX 窗口认定、Esunny `OnRtnEnquiry` 机制）
- [`../src/WtOptionCore/analysis/rfq-response-comprehensive-review-final-2026-12-22.md`](../src/WtOptionCore/analysis/rfq-response-comprehensive-review-final-2026-12-22.md)：RFQ 最终复核报告及历次修复落实记录（§8 P4.1、§9 v6.3、§10 终审二次复核 AEP 防饿死/双源表重置修复）
- [`../src/WtOptionCore/ui/optiontrader-ui/docs/USER-MANUAL.md`](../src/WtOptionCore/ui/optiontrader-ui/docs/USER-MANUAL.md)：监控 UI 操作手册
- [`../src/WtOptionCore/ui/optiontrader-ui/README.md`](../src/WtOptionCore/ui/optiontrader-ui/README.md)：UI 中间件与前端开发说明
- `../src/WtOptionCore/analysis/`：源码审计、专项复核、回放归因与生产上线验收记录

## WtFutuCore 期货做市引擎（当前生产：MA701/MA705 + ec2612/ec2701，运行于 WtUftRunner）

- [`../src/WtFutuCore/README.md`](../src/WtFutuCore/README.md)：**项目详细说明文档**（五层架构、模块职责、线程模型、单 tick 流水线、报价/订单/风控/收盘语义、构建与回测）
- [`../src/WtFutuCore/CONFIG.md`](../src/WtFutuCore/CONFIG.md)：**参数说明文档**（逐键类型/缺省/校验区间/生效方式、固定与 per-合约热参优先级、单位别名、`baseParamsFile` 合并、配置审计规则、死键清单）
- [`FUTU_OPS_MANUAL.md`](FUTU_OPS_MANUAL.md)（含 §9 Web 监控 UI 运维）：**期货部署运维手册**（自包含生产拓扑、crontab、1 分钟巡检、原生构建与基线钉死 SOP、发布/回滚 SOP、UI/CLI 热参与 per-合约覆盖操作、账实背离应急清场流程）
- [`FUTU_UI_REVISION_2026-12-22.md`](../src/WtFutuCore/docs/design/FUTU_UI_REVISION_2026-12-22.md)：FutuConsole Web UI 现状审计、方案对比与修订落地说明；[`../src/WtFutuCore/ui/futu-ui/README.md`](../src/WtFutuCore/ui/futu-ui/README.md)：FutuConsole P1-Lite 只读实时 UI 使用与部署说明（线上入口 `:8003`）
- [`../scripts/deployment/`](../scripts/deployment/)：**运维脚本仓库托管目录**（`wt_restart.sh`、`channel_watchdog.sh`、`wt_runner_start.sh`、`read_position_membin.py`、`sync_ops_scripts.sh`）
- [`../scripts/deployment/esunny_cleanup/`](../scripts/deployment/esunny_cleanup/)：易盛应急撤全部挂单与平仓对账工具（含基线隔离构建脚本与安全编排包装）
- [`ESUNNY_INTEGRATION_STATUS_2026-12-20.md`](ESUNNY_INTEGRATION_STATUS_2026-12-20.md)：易盛通道接入与联调状态记录
- [`CANCEL_REJECT_CONTRACT_PLAN_2026-12-20.md`](CANCEL_REJECT_CONTRACT_PLAN_2026-12-20.md)：撤单被拒框架契约与 EsunnyOrderTracker 方案
- `../src/WtFutuCore/AGENTS.md`：历史设计裁决、上线与复盘档案（流水检索用）
