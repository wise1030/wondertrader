# WonderTrader 部署与安装指南

本文档详细说明 WonderTrader 的通用编译、安装、部署流程。

> **本仓库生产系统运维指引（优先阅读）**：
> - **期货做市（WtFutuCore / WtUftRunner）**生产部署、基线钉死构建、发布/回滚 SOP 与应急清场见 [`FUTU_OPS_MANUAL.md`](FUTU_OPS_MANUAL.md)；
> - **期权做市（WtOptionCore / WtRunnerOption）**生产发布与运维见 [`OPTION_OPS_MANUAL.md`](OPTION_OPS_MANUAL.md)。
> 下文为上游通用构建说明（其中 `scripts/deployment` 的部分 bat 脚本在本仓库并不存在或面向旧布局，生产发布请勿照搬）。

## 1. 环境准备 (Prerequisites)

### Windows 环境
*   **操作系统**: Windows 10 / Server 2016 及以上
*   **编译器**: Visual Studio 2017 或更高版本 (支持 C++17)
*   **依赖库**:
    *   Boost 1.72+
    *   RapidJSON 1.0.2
    *   spdlog 1.9.2
    *   nanomsg 1.1.5
*   **工具**: CMake 3.17+, Git, Python 3.8+ (用于脚本和 wtpy)

### Linux 环境
*   **操作系统**: CentOS 7+ / Ubuntu 18.04+
*   **编译器**: GCC 8.4.0+
*   **工具**: CMake 3.17+, Git, Python 3.8+

---

## 2. 编译指南 (Build Instructions)

### Windows 编译

1.  打开 `src/` 目录。
2.  使用 Visual Studio 打开 `all.sln` 解决方案文件。
3.  选择构建配置 (通常为 `Release` / `x64`)。
4.  右键点击解决方案 -> **生成解决方案 (Build Solution)**。
5.  编译产出位于 `src/x64/Release/` (或对应配置目录)。

**命令行编译脚本 (参考):**
```bat
:: 使用提供的自动化编译脚本
cd scripts/deployment
build_win.bat
```

### Linux 编译

1.  进入项目根目录。
2.  执行构建脚本（**脚本会自动检查并尝试安装缺失的依赖，如 CMake, Boost 等**）：
    ```bash
    cd scripts/deployment
    chmod +x build_linux.sh
    ./build_linux.sh
    ```
3.  编译产出将生成在 `src/build_all/` 目录下。

---

## 3. 部署流程 (Deployment)

### 使用部署脚本 (推荐)
已提供自动化部署脚本，位于 `scripts/deployment/`：

**Windows**:
```bat
cd scripts/deployment
deploy_win.bat
```

**Linux**:
```bash
cd scripts/deployment
chmod +x deploy_linux.sh
./deploy_linux.sh
```

脚本将自动执行以下操作：
1.  创建 `dist/` 部署目录。
2.  复制可执行文件和核心库。
3.  复制插件和依赖。
4.  复制启动脚本。

### 手动部署结构规划
如果手动部署，建议的运行目录结构：
```
deploy/
├── bin/                # 可执行文件 (WtRunner.exe / WtRunner)
├── config/             # 配置文件 (config.yaml, logcfg.yaml, strategies.json)
├── dll/                # 动态库/插件 (CTP.dll, WtPorter.dll 等)
├── data/               # 行情数据存储
├── logs/               # 运行日志
└── scripts/            # 运维脚本 (start.bat, stop.bat)
```

### 部署步骤
1.  **创建目录**: 按照上述结构创建文件夹。
2.  **复制二进制**:
    *   将 `WtRunner.exe` (或 Linux 可执行文件) 复制到 `bin/`。
    *   将编译生成的模块 DLL/SO (`ParserCTP`, `TraderCTP`, `WtCtaStraFact` 等) 复制到 `bin/` 或 `dll/` (需配置加载路径)。
    *   将依赖库 (`nanomsg.dll`, `boost_*.dll`) 复制到 `bin/`。
3.  **配置环境**:
    *   复制 `config.yaml` 到 `config/` 并根据实盘环境修改账户、行情源信息。
    *   配置 `logcfg.yaml` 设置日志级别和输出路径。

### 期权原生报价 / RFQ 模块部署补充（WtOptionCore，2026-12-23 核对）

> 详细参数表与灰度/回滚流程见 [`OPTION_CONFIG_GUIDE.md` §5.3–5.4](OPTION_CONFIG_GUIDE.md) 与 [`OPTION_OPS_MANUAL.md` §3、§8](OPTION_OPS_MANUAL.md)。以下仅列部署文件、动态库命名与 ABI 边界要点。

1. **ABI 同批部署（红线）**：询价与原生报价改动涉及 `ITraderApi.h`（`quoteInsertRfq`）、`IHftStraCtx.h`（`stra_quote_rfq`）、`HftStrategyDefs.h`（`on_rfq`）尾置虚函数与 `OptionQuoteManager.h`/`OptionRfqLedger.h` 等头布局。必须在 **Linux ext4 原生文件系统全量重编**，并**同批替换**：
   - `WtRunner`（内嵌静态链接 `WtCore` 的 `TraderAdapter` 等）与启用的 `hft/libWtOptionCore.so`；
   - 活动交易插件 `traders/libTraderCTP.so`（或对应目录）、`traders/libTraderEsunny.so` 等；
   - 禁止只替换 `libWtOptionCore.so` 而沿用旧 `WtRunner` 或旧 `libTraderCTP.so`（vtable/类布局错位会导致崩溃或假阴性）。改动公共头后还须重编全部 `test_*` 再跑测试，且发布构建前 `test_esunny_*` 等非默认测试目标需显式指定构建。
2. **柜台 SDK 动态库文件名与存放目录（`dlopen` 路径硬规则）**：`TraderCTP`/`TraderEsunny` 均按 `getBinDir()`（**`libTrader*.so` 自身所在目录**，不是进程 CWD）+ 库基名 + `.so` 加载（Linux `wrap_module(..., "")` **不加 `lib` 前缀**）：
   - CTP TD：`thosttraderapi_se.so`（默认 `ctpmodule="thosttraderapi_se"`）；
   - CTP MD 询价会话（仅 `md_rfq_enabled: true` 时）：**`thostmduserapi_se.so`**（无前缀 `lib`！默认 `md_rfq_module="thostmduserapi_se"`）——必须与 **`libTraderCTP.so` 放在同一目录**（例如都在 `dist/WtRunnerOption/traders/`，而不是只放在运行根目录）；
   - Esunny TD：默认 **`libdstartradeapi.so`**（默认 `esunnymodule="libdstartradeapi"`）——必须与 `libTraderEsunny.so` 同目录；
   - 所有 `.so` 部署后跑 `ldd <so> | grep 'not found'` 确认为空；库基名参数（`ctpmodule`/`md_rfq_module`/`esunnymodule`）**只填基名**，不要写目录路径或 `.so` 后缀。
3. **配置与参数校验范围**：
   - 策略 `params`（含 `orderManager.{option,future}.rfq_*`）用同批构建的 `run_config_validator`（目标在 `src/WtOptionCore/CMakeLists.txt`）+ 同批 `libWtOptionCore.so` 校验，要求 `errors=0 warnings=0 unknown=0 deprecated=0`；
   - 网关 `tdtraders.yaml` 中的 `md_rfq_*` **不在** `run_config_validator` 范围内，用 `OPTION_CONFIG_GUIDE.md` §5.4 自检脚本核对键名，YAML 重复键另用 `check_yaml_dupkeys.py` 检查；
   - **安全默认**：`enable_rfq_response` 默认 `false` 且仅 `quoting_mode: "quote"` 下有效；`md_rfq_enabled` 默认 `false`；未获做市报价权限与授权灰度前生产保持 `buy_sell`。
4. **监控 UI 发布**：前端在 `src/WtOptionCore/ui/optiontrader-ui/frontend` 执行 `npm ci --offline && npm run check && npm run build`（`npm run check` 内含 `tsc -b` + vitest + `check_protocol_sync.py` 协议同步校验；根 `tsconfig.json` 是 project references 壳，**裸 `npx tsc --noEmit` 不会检查任何文件**，必须 `tsc -b`）。UiBridge 默认仅监听回环 `127.0.0.1:8710`，middleware 对外 `:8002`（token 鉴权），只重启 middleware 不影响交易进程。

---

## 4. 运维指南 (Operations)

### 启动 (Start)
建议使用生成的启动脚本，它会自动配置环境变量和路径。

**Windows**:
```bat
cd dist
start_runner.bat
```

**Linux**:
```bash
cd dist
./start_runner.sh
```

### 停止 (Stop)
WonderTrader 捕获系统信号进行安全退出。
*   **Windows**: 在控制台按 `Ctrl+C` 或关闭窗口。
*   **Linux**: `kill -15 <pid>` (不要使用 kill -9，会导致数据未落盘)。

### 监控 (Monitor)
*   **日志监控**: 查看 `logs/` 目录下的日志文件 (`WtRunner.log`, `Error.log`).
*   **远程监控**: 使用 `wtpy` 提供的 `WtMonSvr` 搭建 Web 监控台，通过 UDP 接收 WtRunner 的推送状态。
