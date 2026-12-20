# WonderTrader 文档索引

`WonderTrader` 的官方文档地址：<https://wondertrader.github.io/#/>

## 框架通用文档

- [`ARCHITECTURE.md`](ARCHITECTURE.md)：WonderTrader 整体架构与模块划分
- [`DEPLOY.md`](DEPLOY.md)：通用编译、安装与部署指南

## WtOptionCore 期权做市引擎（当前生产版本：2026-12-13）

- [`../src/WtOptionCore/README.md`](../src/WtOptionCore/README.md)：引擎详细说明（架构、核心模块、IV 定价链路、线程模型、性能模型、回放验证、构建测试）
- [`OPTION_CONFIG_GUIDE.md`](OPTION_CONFIG_GUIDE.md)：**策略配置说明文档**（加载链路、校验门禁、全键参考、死键黑名单、热参覆盖规则、三类场景示例、Batch A/B 灰度开关）
- [`OPTION_OPS_MANUAL.md`](OPTION_OPS_MANUAL.md)：**项目运维手册**（生产拓扑、crontab、日常巡检、标准发布 SOP、回滚 SOP、常见故障处置、线上状态备忘）
- [`../src/WtOptionCore/ui/optiontrader-ui/docs/USER-MANUAL.md`](../src/WtOptionCore/ui/optiontrader-ui/docs/USER-MANUAL.md)：监控 UI 操作手册
- [`../src/WtOptionCore/ui/optiontrader-ui/README.md`](../src/WtOptionCore/ui/optiontrader-ui/README.md)：UI 中间件与前端开发说明
- `../src/WtOptionCore/analysis/`：源码审计、专项复核、回放归因与生产上线验收记录
