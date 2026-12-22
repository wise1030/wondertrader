# 项目编码风格审阅与统一优化建议报告

- **日期**：2026-12-19
- **范围**：`src/WtCore`、`src/WtBtCore`、`src/Includes`、`src/Share`、`src/TraderCTP`、`src/TraderEsunny`、`src/WtOptionCore`、`src/WtFutuCore` 及相关 CMake、测试与脚本
- **性质**：只读审阅与复核报告（不含任何代码修改）

---

## 〇、复核记录（2026-12-19，两轮复核）

### 第一轮复核修正
1. **重复 `#include` 数量修正为 8 个文件**：初稿统计的 9 个文件中，`PnlCheckpoint.h:38,41` 的 `<fcntl.h>` 分属 `#ifdef _WIN32` / `#else` 条件编译分支，属误判，已剔除；其余 8 个文件均确认为无条件重复包含。
2. **`NULL` 唯一残留精确定位**：`src/WtOptionCore/tools/run_config_validator.cpp:39`（`if (root == NULL)`）。
3. **`WtCore` K&R 复核**：非 lambda、非控制语句、非类型定义的随行 `{` 为 **0**；K&R 均来自 lambda、`} else {` 及注释掉的 `//{`。
4. **CMake 小写命令确认**：`WtRunner/CMakeLists.txt` 的小写命令为 `file(...)` 与 `add_custom_command(...)`。

### 第二轮复核（对照源码逐项核查）
1. **成员前缀按头文件成员声明精确统计**：非测试代码中声明 `_member` 的头文件共 **7 个**；`HftOptionStrategy.h` 实际约 **211 个** `_member` 声明（原 201 偏少），`.cpp` 中对应成员引用约 **2,009 处**（原 2,213 混入了 `_hot`/`_marginCfg`/`_channelDown` 等局部变量）。
2. **include guard 统计修正**：`WtOptionCore` 共 **124 个头文件**（不含 `tests/tools`）：**119 个 `#pragma once`**、**4 个 `#ifndef`**（`OptionList.h`、`OptionExpiryGreeks.h`、`OptionRisk.h`、`OptionRiskData.h`）、**1 个完全无保护（`TradingStateArbiter.h`）**（原 113/4 不准且漏报无保护文件）。
3. **`WtRunner/CMakeLists.txt` 拷贝逻辑修正**：第 52–54 行是 `file(MAKE_DIRECTORY ...)`；第 56 行起 `add_custom_command(TARGET WtRunner POST_BUILD` 使用 **`cmake -E copy`**（不是 `copy_if_different`），共拷贝 **12 个**兄弟模块。
4. **`UiBridge.cpp` 括号说明修正**：控制语句/普通函数全 Allman（0 K&R 控制语句），但存在 K&R lambda（`:80,86,93,99,362`）。
5. **文件口径说明**：`WtOptionCore` 226 个 `.h/.cpp` = 根目录 157 + `Scanners/` 23 + `Signals/` 15 + `tests/` 30 + `tools/` 1；`WtFutuCore` 128 个（统一排除 `analysis/replay/3rd/third_party/build*`）。
6. **`WtOptionCore` Tab 缩进来源**：非测试代码 26 行 Tab（其中 4 行注释），全部位于独立工具 `tools/run_config_validator.cpp`。
7. **测试集成现状修正**：`WtOptionCore/tests` 共 **30 个可执行测试**，全部为裸 `main()`（0 个 GoogleTest）；CMake 已 `enable_testing()` 并注册 **28 个 `add_test`**，`test_ema_slope_calibration` 与 `test_replay_benchmark` 已构建但未注册进 CTest。
8. **注释掉的代码复核**：初稿“68 行注释死代码”属正则把英文说明/公式注释误判为代码，已撤销；真实注释代码较少，逐项复核分类见 §3.6 与 §六（区分“可安全删除 / 应保留的公式文档 / 暂留待确认”）。
9. **补充此前遗漏的维度**：BOM/CRLF 编码与行尾（§3.9）、超大文件与文件命名（§3.10）、插件日志通道混用（§3.11）、CMake 编译选项/LTO/警告治理（§3.7）、UI/Python/Shell 范围边界（§3.12）。

---

## 一、总体结论

仓库目前**没有根级统一编码规范配置**（无 `.clang-format`、`.editorconfig`、`.clang-tidy`、`.gitattributes` 或 CI 配置），仅 `src/WtFutuCore/.clang-format` 存在一份子模块配置。多轮迭代后形成了 **3 套并存的风格体系**：

| 风格体系 | 代表模块 | 缩进 | 大括号 | 成员变量 | 空指针 / 别名 |
|---|---|---|---|---|---|
| **A. 框架核心风格** | `WtCore`、`WtBtCore`、`Includes` | **Tab**（`WtCore` 11,882 行 Tab vs 25 行空格） | **全 Allman**（仅 lambda 随行） | `_member`（62 个文件中 61 个） | `NULL`（332 处）、`typedef`（138 处） |
| **B. 早期柜台插件风格** | `TraderCTP`、`TraderEsunny` | **Tab 为主**，但 `TraderEsunny.h` 用 4 空格（209 行），其 `.cpp` 为 1,320 行 Tab | **全 Allman** | `m_` + 匈牙利前缀混用（`m_strUser`、`m_bQuickStart`、`m_pUserAPI`、`m_frontID`） | `NULL`（`TraderCTP` 94 处 vs `nullptr` 0） |
| **C. 策略模块新风格** | `WtOptionCore`、`WtFutuCore` | **4 空格**（`WtOptionCore` 34,391 行） | **K&R 与 Allman 混用**（3,505 vs 1,110） | 以 `m_member` 为主，7 个头文件仍用 `_member` | `nullptr`（422 处）、`using`（196 处） |

**核心建议**：采取 **“框架层保持原样、策略层以主流新风格为基准收敛、增量代码工具强制、存量代码按模块灰度治理”**，不搞全仓一次性重排。

---

## 二、现状量化对比

统计口径：`src/` 下对应模块的 `.h/.hpp/.cpp/.cc`，排除 `analysis/`、`replay/`、`3rd/`、`third_party/`、`build*`，含模块内 `tests/` 与 `tools/`。

| 模块 | 文件数 | Tab 缩进行 | 4 空格缩进行 | Allman `{` | K&R `{` | `#pragma once` / `#ifndef` / 无保护 | `NULL` / `nullptr` | `typedef` / `using` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `src/WtCore` | 62 | 11,882 | 25 | 1,953 | 73* | 32 / 0 / 0 | 332 / 11 | 138 / 0 |
| `src/WtBtCore` | 20 | 8,879 | 4 | 1,340 | 45 | 10 / 0 / 0 | 144 / 0 | 93 / 0 |
| `src/Includes` | 41 | 4,440 | 40 | 563 | 1 | 41 / 1 / 0 | 139 / 10 | 118 / 0 |
| `src/Share` | 33 | 2,314 | 1,506 | 672 | 59 | 20 / 14 / 0 | 28 / 18 | 55 / 6 |
| `src/TraderCTP` | 2 | 1,562 | 0 | 229 | 31 | 1 / 0 / 0 | 94 / 0 | 4 / 0 |
| `src/TraderEsunny` | 7 | 1,982 | 204 | 249 | 22 | 2 / 1** / 0 | 54 / 20 | 5 / 0 |
| `src/WtOptionCore` | 226*** | 26 | 34,391 | 1,110 | 3,505 | 119 / 4 / 1 | 1 / 422 | 17 / 196 |
| `src/WtFutuCore` | 128 | 0 | 20,605 | 1,464 | 1,644 | 77 / 0 / 0 | 4 / 185 | 0 / 15 |

> 注：
> - `*` `WtCore` 非 lambda/非控制语句/非类型定义的 K&R 为 0。
> - `**` `TraderEsunny/UdpClient.h` 使用 `#ifndef TUDPCLIENT_H`；`WtOptionCore` 使用 `#ifndef` 的 4 个头文件为 `OptionList.h`、`OptionExpiryGreeks.h`、`OptionRisk.h`、`OptionRiskData.h`；**`TradingStateArbiter.h` 完全缺少 include guard**。
> - `***` `WtOptionCore` 226 个文件组成：根目录 157 + `Scanners/` 23 + `Signals/` 15 + `tests/` 30 + `tools/` 1；124 个头文件的 guard 统计不含 `tests/tools`。
> - `WtOptionCore` Tab 缩进 26 行全部位于 `tools/run_config_validator.cpp`（22 行代码 + 4 行注释）。
> - `WtOptionCore` 大括号细分：控制语句 K&R 1,806 vs Allman 123；类/结构体 K&R 262 vs Allman 76；`.cpp` 函数定义以 Allman 为主，头文件内联函数以 K&R 为主。

### 2.1 编码 / BOM / 行尾现状

| 模块 | 文件数 | UTF-8 BOM | CRLF | LF-only |
|---|---:|---:|---:|---:|
| `src/WtCore` | 62 | **62** | 59 | 3 |
| `src/WtBtCore` | 20 | 18 | 14 | 6 |
| `src/Includes` | 41 | 40 | 18 | 23 |
| `src/Share` | 33 | 18 | 12 | 21 |
| `src/TraderCTP` | 2 | 2 | 0 | 2 |
| `src/TraderEsunny` | 7 | 0 | 4 | 3 |
| `src/WtOptionCore` | 226 | 0 | 3* | 223 |
| `src/WtFutuCore` | 128 | 0 | 0 | 128 |

> `*` `WtOptionCore` 的 3 个 CRLF 文件：`BaseOrder.h`、`OptionOrder.h`、`Scanners/IScanModule.cpp`。

---

## 三、分项问题清单与代码证据

### 3.1 大括号风格：模块内三分裂
`WtCore` 高度统一（函数、类、控制语句全部 Allman，仅 lambda 随行）；`WtOptionCore` 内部存在三种写法：
- **控制语句/函数全 Allman（仅 lambda 随行）**：`UiBridge.cpp`（控制语句 106 处 Allman / 0 处 K&R，lambda `:80,86,93,99,362`）、`HftOptionStraFact.cpp`（7 / 0）。
- **函数/类 Allman + 控制语句 K&R**：`OptionTradingGrid.cpp`、`OptionQuoteManager.cpp` 等多数 `.cpp` 文件（与 `src/WtFutuCore/.clang-format` 的 `AfterFunction: true, AfterControlStatement: false` 一致）。
- **全 K&R（含类定义与头文件内联函数）**：`AnalysisRecorder.h`、`OrderGateway.h`、`ChannelRecoveryController.h`、`QuoteStatistics.h`。

### 3.2 成员命名：同一模块甚至同一个类内混用
非测试头文件中声明 `_member` 成员的共 **7 个头文件**：

| 头文件 | `_member` 声明数（约） | `m_member` 声明数 | 示例 |
|---|---:|---:|---|
| `HftOptionStrategy.h` | 211 | 0 | `_otg`、`_risk`、`_ctx`（`.cpp` 对应引用约 2,009 处） |
| `UiBridge.h` | 24 | 0 | `_ackMtx`、`_acks`、`_auxJson` |
| `QuoteStatistics.h` | 24 | 4 | **同类混用**：`_ordersSent`、`_rejects`、`_cfg` 与 `m_stats`、`m_currentDate`、`m_lastPersistSec` 并存 |
| `OptionAsyncEventProcessor.h` | 12 | 0 | `_cbs`、`_inline`、`_inline_mtx` |
| `OrderJournal.h` | 4 | 0 | `_failures`、`_out`、`_path`、`_tdate` |
| `ComponentCatalog.h` | 2 | 0 | `_pricers`、`_scanners` |
| `Signals/TradingIntensity.h` | 2 | 0 | `_cfg`、`_window` |

其余模块对照：
- `WtCore` / `WtBtCore` / `WtFutuCore`：统一使用 `_member`。
- `TraderCTP.h`：使用 `m_` 前缀，但混有匈牙利命名（`m_strUser`、`m_bQuickStart`、`m_pUserAPI`）与普通驼峰（`m_frontID`、`m_sink`、`m_mtxQuote`）。

### 3.3 缩进、指针对齐与访问修饰符
- **跨文件缩进割裂**：`TraderEsunny.h` 使用 4 空格（209 行），`TraderEsunny.cpp` 使用 Tab（1,320 行）；`EsunnyQuoteState.h/.cpp` 使用 Tab + Allman。
- **Tab 残留来源**：`WtOptionCore` 非测试代码 26 行 Tab 全部在 `tools/run_config_validator.cpp`（独立工具，同时含唯一 `NULL`）。
- **指针对齐**：`WtOptionCore` 中 `Type* name`（782 处）占主流，少量 `Type *name`（16 处）；`TraderCTP.h` 使用 Tab 列对齐（`ITraderSpi*		m_sink;`）。
- **访问修饰符**：`WtOptionCore` 中 `public:`/`private:`/`protected:` 顶格写 307 处，缩进写 9 处（`CompositeOptionPricer.h:734,764,773`、`IOptionPricer.h:105`、`IVolCurve.h:69`、`OptionPricer2.h:212`、`OptionValues.h:280`、`PeriodicCurveFitter.h:79`、`UnderlyingTradingData.h:84`）。
- **超长行**：`WtOptionCore` 非测试代码中有 **94 行超过 120 列**。

### 3.4 现代 C++ 与头文件规范
- **空指针**：框架层大量使用 `NULL`（`WtCore` 332 处、`TraderCTP` 94 处）；`WtOptionCore` 已转向 `nullptr`（422 处），唯一 1 处 `NULL` 位于 `src/WtOptionCore/tools/run_config_validator.cpp:39`。
- **类型别名**：`WtOptionCore` 以 `using`（196 处）为主，残留 **17 处 `typedef`**，分布于：
  - `OptionTradingGrid.h:197,199,202`
  - `IOptionPricer.h:45,46`、`OptionPricer2.h:207,208`、`PeriodicCurveFitter.h:45,46`
  - `IVolCurve.h:35,36`、`optioncoretypes.h:16`、`OptionRisk.h:73`
  - `GvvVolCurve.cpp:377`、`LinearVolCurve.cpp:24`、`PeriodicCurveFitter.cpp:158,159`
- **头文件保护**：`WtOptionCore` 124 个头文件中，119 个 `#pragma once`、4 个 `#ifndef`（`OptionList.h`、`OptionExpiryGreeks.h`、`OptionRisk.h`、`OptionRiskData.h`）、**1 个完全缺失（`TradingStateArbiter.h`）**；`TraderEsunny/UdpClient.h` 使用 `#ifndef TUDPCLIENT_H`。
- **锁的模板参数冗余**：仍有 10 处显式写 `std::lock_guard<std::mutex> lk(m_mtx)` / `std::unique_lock<std::mutex>`，未使用 C++17 CTAD（`std::lock_guard lk(m_mtx)`）。

### 3.5 `#include` 重复与顺序隐患（重点避坑）
经排除条件编译分支后，确认以下 **8 个文件**存在无条件重复 `#include`：

| 文件 | 重复头文件及行号 |
|---|---|
| `ControllableTradingGrid.cpp` | `<cmath>` [7, 29]、`<algorithm>` [8, 30]、`<chrono>` [9, 31]、`"OptionTradingData.h"` [17, 20] |
| `HftOptionStrategy.cpp` | `"OptionGrid.h"` [32, 39]、`<fstream>` [17, 59]、`<algorithm>` [14, 69] |
| `UiSnapshotView.h` | `<string>` [14, 18]、`<vector>` [15, 20] |
| `OptionTradingGrid.cpp` | `<fstream>` [13, 26] |
| `OptionPricer2.cpp` | `<algorithm>` [41, 43] |
| `ExpiryData.cpp` | `<cmath>` [7, 15] |
| `QuotePipelineHost.h` | `"IOptionPricer.h"` [18, 24] |
| `tests/test_enhancements.cpp` | `"../OptionQuoteManager.h"` [16, 35]、`"../TradingState.h"` [21, 54] |

**特殊 include 顺序约束**：
- `ControllableTradingGrid.cpp:5-12` 明确注释：`// Standard headers FIRST to avoid WT namespace pollution`、`// WT logger before any wt_option headers (WTSLogger pulls spdlog which needs clean namespace)`；`HftOptionStrategy.cpp:8` 亦注明 `// Standard headers FIRST`。
- **风险**：直接开启 `clang-format` 的 `SortIncludes: true` 或自动 IWYU 排序可能因 WT 宏/命名空间污染导致编译失败。`WtFutuCore/.clang-format` 因此保持 `SortIncludes: false`。

### 3.6 注释考古层与注释掉的代码
- **历史补丁注释堆积**（`WtOptionCore` 非测试代码）：
  - `// 2026-..` 日期标记注释：**153 处**；
  - 批次/审计标签注释（`P0-`、`S0-`、`B24`、`FIX (`、`live-pressure-test` 等）：**380 处**。
- **注释掉的代码复核结论**（详见 §六）：
  - 此前“68 行注释死代码”属正则把英文说明/公式注释误判，实际为 0；
  - 真正形态像代码的注释行在 `WtOptionCore`/`TraderCTP`/`TraderEsunny` 约有 30 余处，绝大多数是**已被同位置新代码直接替代的过时残留（可安全删除）**；
  - `OptionPricer2.cpp:1202-1203`、`BlackCalc.cpp:18,25`、`GvvVolCurve.cpp:167` 等是公式/说明文档，**不应删除**；
  - `TraderCTP.cpp:155/421/2030`、`WtDiffExecuter.cpp:205,574,620,643` 等涉及释放期安全、柜台字段或并发模型，**暂留待确认**。
  - 结论：这些注释代码均无配套 `#ifdef`/配置开关或活跃代码路径引用，不构成“方便后期切换的替代实现”；若确需切换方案，应实现显式开关，否则可清理。

### 3.7 CMake 构建脚本风格与单目标构建缺陷
- **命令大小写割裂**：`WtRunner/CMakeLists.txt`（17 个大写命令 vs 6 个小写 `file()`/`add_custom_command()`）、`TraderEsunny/CMakeLists.txt`（16 个大写）vs `WtOptionCore/CMakeLists.txt`（162 个小写、基于 target 的现代写法）。
- **`file(GLOB ...)`**：`WtRunner`、`WtCore` 使用 `file(GLOB)` 未加 `CONFIGURE_DEPENDS`。
- **POST_BUILD 强依赖兄弟插件产物**：`WtRunner/CMakeLists.txt:56+` 在 `add_custom_command(TARGET WtRunner POST_BUILD)` 中用 `cmake -E copy` 无条件拷贝 `ParserUDP`、`TraderCTP`、`TraderXTP`、`TraderMocker`、`TraderCTPMini`、`TraderCTPOpt`、`TraderFemas`、`WtExeFact`、`WtDataStorage`、`WtDataStorageAD`、`WtRiskMonFact`、`WtMsgQue` 共 **12 个**兄弟模块，单独构建 `WtRunner` 时若未先构建全部插件会直接报错（2026-12-18 部署时已实际遇到）。
- **编译选项与警告治理（此前遗漏）**：`WtOptionCore/CMakeLists.txt:7-8` 强制 `C++17`；`:288` 启用 `-Wall -Wextra -Wno-unused-parameter`；`:301-315` 启用 `-flto`；`:339-342` 固定链接 `OpenMP::OpenMP_CXX`（已替换 TBB）。当前构建仍存在既有警告（如 `Signals/SignalFactory.h:7` 的 `-Wcomment` 警告、`test_enhancements.cpp` 多处 `-Wunused-result`），尚无 `-Werror`/基线清零策略。

### 3.8 测试框架与 CTest 集成
- `src/TestUnits` 使用标准 **GoogleTest**。
- `src/WtOptionCore/tests` 共 **30 个测试 `.cpp`**，全部为裸 `main()` + 自定义 `#define ASSERT_TRUE` / `ASSERT_EQ`（**0 个 GoogleTest**）：
  - 断言失败只打印宏参数字符串，**不打印期望值与实际值**；
  - 遇错即 `std::exit(1)`，无法一次运行暴露全部失败用例。
- CMake 已通过 `enable_testing()` + `add_test(...)` 注册 **28 个**测试，另 2 个已构建但未注册：`test_ema_slope_calibration`、`test_replay_benchmark`（`CMakeLists.txt:488-502`）。
- `src/TraderEsunny/tests/test_quote_state.cpp` 同样为裸 `main()`。

### 3.9 编码、BOM 与行尾混用（此前遗漏）
见 §2.1：`WtCore` 100% 带 UTF-8 BOM 且 59 CRLF + 3 LF 混用；`WtBtCore`/`Includes`/`Share`/`TraderCTP` 大量 BOM；`TraderEsunny` 4 CRLF + 3 LF；`WtOptionCore` 3 个 CRLF 文件；仓库无 `.gitattributes`。这不影响功能但会在格式化/工具链检查时产生大量噪声 diff。

### 3.10 超大文件与文件命名（此前遗漏）
- **超大文件**（`WtOptionCore`）：
  - `HftOptionStrategy.cpp` **7,176 行**
  - `tests/test_enhancements.cpp` **5,005 行**
  - `CompositeOptionPricer.cpp` 2,593 行
  - `OptionQuoteManager.cpp` 1,660 行
  - `OptionPricer2.cpp` 1,272 行
  - `HftOptionStrategy.h` 934 行、`UiBridge.cpp` 874 行
- **文件命名不一致**：主流 PascalCase，但存在 `optioncoretypes.h`（全小写）、`check_markets.cpp/.h`（snake_case）、`tools/run_config_validator.cpp`（snake_case）。

### 3.11 日志通道现状与混用（此前遗漏）
- `WtOptionCore` 业务日志已统一走 `WTSLogger::log_by_cat` 的 7 个 `om_*` 分类：`om_recovery`(141)、`om_quote`(110)、`om_fit`(86)、`om_cmd`(54)、`om_signal`(49)、`om_risk`(37)、`om_hedge`(5)；除 `log_by_cat` 外仅调用 `WTSLogger::init` / `m_logLevel` / `stop`，属现有做得好的规范。
- 柜台插件日志通道不一致：`TraderCTP.cpp` / `TraderEsunny.cpp` 主要走 `m_sink->handleTraderLog` / `write_log(m_Sink, ...)`；`WtCore/TraderAdapter.cpp:2751` 用 `WTSLogger::log_dyn("trader", ...)` 输出 “Error of trading channel occured”；而 `TraderCTP.cpp:1945` 新增报价代码混用了 1 处 `WTSLogger::log_by_cat("om_quote", LL_WARN, ...)`。

### 3.12 范围边界：UI / Python / Shell 未量化
本报告量化扫描聚焦 C++ 与 CMake；`ui/optiontrader-ui/`（TypeScript + Python middleware）、`src/WtOptionCore/scripts/reconcile_oqm_counters.py`、`replay/*.sh` 尚未纳入统一扫描，后续应单独补充对应检查（ESLint/Prettier、`tsc -b`、`ruff`/`black`、`shellcheck`）。

---

## 四、统一编码规范建议（目标规范）

### 4.1 分层治理原则
- **框架核心（`WtCore` / `WtBtCore` / `Includes` / `Share`）**：**不强制重排**。存量保持 Tab + Allman + `_member`，修改旧文件时遵循所在文件局部风格，避免污染 `git blame` 和引入 ABI 风险。
- **策略与新增模块（`WtOptionCore`、`TraderEsunny` 新代码、`WtFutuCore`）**：以 **`WtFutuCore/.clang-format` 为蓝本** 统一为现代 4 空格风格（`WtOptionCore` 的 `.cpp` 已天然接近该风格）。

### 4.2 推荐规范细则（策略层）

| 维度 | 推荐标准 | 说明 |
|---|---|---|
| 缩进 | **4 空格**，禁用 Tab（`UseTab: Never`） | 与 `WtOptionCore` / `WtFutuCore` 一致 |
| 列宽 | **120 列**（`ColumnLimit: 120`） | 仅格式化超长行，日志格式串不强制断行 |
| 大括号 | **函数/类/命名空间 Allman，控制语句 K&R** | `AfterFunction/Class/Namespace: true`，`AfterControlStatement: false` |
| 成员变量 | **统一 `m_camelCase`** | 禁止匈牙利前缀（`m_str*`/`m_b*`/`m_p*`） |
| 类型 / 函数 / 变量 | 类型 `PascalCase`；函数与变量 `camelCase`；宏与常量 `UPPER_SNAKE_CASE`；源文件名 `PascalCase`（测试 `test_*.cpp` 例外） | 命名空间保持 `wt_option` / `wtp` |
| 指针 / 引用 | **左对齐 `Type* p`、`Type& r`** | `PointerAlignment: Left` |
| 访问修饰符 | `AccessModifierOffset: -4` | 消除顶格/缩进混用 |
| 头文件保护 | **统一 `#pragma once`**（补上 `TradingStateArbiter.h` 等缺失项） | 头文件必须自包含 |
| 现代 C++17 | 禁用新增 `NULL`、`typedef`；统一 `nullptr`、`using`；锁使用 CTAD `std::lock_guard lk(m_mtx)` | 可用 `clang-tidy` 自动检查 |
| `#include` | **保持 `SortIncludes: false`**；分组为：自身头文件 → 标准库 → WT 框架 → 第三方 → 模块内；清理重复包含 | 头文件污染解决前禁止自动重排 |
| 文件规模 | 建议单文件 ≤ 1,000–1,500 行、单函数 ≤ 80–100 行 | 优先拆分 `HftOptionStrategy`、`test_enhancements`、`CompositeOptionPricer` |
| 编码与行尾 | **UTF-8 无 BOM + LF**，新增 `.gitattributes` 统一 | 先规范化新文件，存量按模块灰度 |

### 4.3 注释、死代码、日志与 CMake 规范
- **注释减负**：只描述当前不变量、业务约束和柜台行为；历史修复过程交由 `git log` 与 `analysis/` 设计文档；清理过时批次标签注释。
- **注释死代码处置**：
  - 可安全删除：已被同位置活跃代码直接替代、原符号/API 已不存在（见 §六 A 类）；
  - 必须保留：公式/算法说明与文档性注释（§六 B 类）；
  - 暂留待确认：涉及释放安全、柜台字段语义、并发锁模型者（§六 C 类），优先改为一行说明或补显式开关/实现，禁止盲删。
- **日志规范**：策略层统一 `WTSLogger::log_by_cat("om_<域>", ...)`；插件层明确使用 `m_sink->handleTraderLog` / `write_log`，不在插件中混用 `log_by_cat`（或反向统一）；“预期重试/慢确认”用 WARN，状态机冻结/风控动作才用 ERROR。
- **CMake 规范**：新增/修改一律小写命令与 target 方式；`WtRunner` 插件拷贝改为基于 `$<TARGET_FILE:...>` 的可选依赖或独立打包脚本；明确警告基线与新警告零容忍策略。
- **测试规范**：新增测试优先 GoogleTest；存量裸 `main()` 可抽取公共 `test_assert.h`（打印 actual/expected、累计失败数）；补注册 `test_ema_slope_calibration` 与 `test_replay_benchmark` 到 CTest（或明确说明不注册原因）。

---

## 五、分阶段落地路线图（低风险）

### 阶段 0：规范与工具先行（0 业务风险）
1. 在仓库根目录新增 `.clang-format`（基于 `WtFutuCore/.clang-format`，保持 `SortIncludes: false`）、`.editorconfig`、`.gitattributes`。
2. 在 `AGENTS.md` / `docs/CODING_STYLE.md` 写明分层规范与“修改即净化”原则。
3. CI 仅对变更行运行 `git clang-format --diff` 与 `clang-tidy`（先开 `modernize-use-nullptr`、`modernize-use-using`、`bugprone-*`）。

### 阶段 1：零行为变化的小清理（独立提交）
- 清理 §3.5 的 8 个文件无条件重复 `#include`；`OptionList.h` 等统一 `#pragma once`；为 `TradingStateArbiter.h` 补 include guard。
- 按 §六 清理 A 类过时注释代码（不改逻辑），保留 B 类公式文档，暂不动 C 类。
- 修复 `WtRunner/CMakeLists.txt:56+` 单目标构建强拷 12 个兄弟模块的问题。
- 统一 `WtOptionCore` 3 个 CRLF 文件行尾。

### 阶段 2：`WtOptionCore` 专项收敛（纯格式化独立提交，禁止夹带逻辑修改）
1. **命名统一**：将 7 个 `_member` 头文件（`HftOptionStrategy`、`UiBridge`、`OptionAsyncEventProcessor`、`OrderJournal`、`QuoteStatistics`、`ComponentCatalog`、`TradingIntensity`）重命名为 `m_member`（用 IDE 符号重命名 / clang-tidy，禁止文本替换以免误伤宏）。
2. **格式统一**：按 `.clang-format` 逐目录运行 `clang-format -i`，配置 `.git-blame-ignore-revs`。
3. **文件拆分**：优先拆分 `HftOptionStrategy.cpp`（7,176 行）与 `test_enhancements.cpp`（5,005 行）。

### 阶段 3：验证与防回归（每次格式化后必做）
- 在 **Linux 原生 ext4** 全量重建（头文件变更后同步重编所有 `test_*` 二进制）。
- 跑通 8 个已注册测试二进制（`test_oqm_config_loader`、`test_order_gateway`、`test_quote_pair_lifecycle`、`test_enhancements`、`test_live_pressure_fixes`、`test_ctg_retry_closure`、`test_config_schema`、`test_uibridge`）+ `scripts/check_abi_headers.py` + 四日期权回放（比对 `default.golden` diff 为空，HARD errors=0，AEP `dropsDelta=0`）。
- 补齐 Python（`ruff`/`black`）、Shell（`shellcheck`）与 UI（ESLint/Prettier，类型检查固定 `npx tsc -b`）配置。

---

## 六、附录：注释掉代码逐项复核分类

### A 类：可安全删除（已被当前代码直接替代 / 原符号已不存在 / 无切换开关）
| 模块 | 位置 | 内容与替代关系 |
|---|---|---|
| `WtOptionCore` | `BlackCalc.cpp:58` | `//QL_REQUIRE(stdDev_>=0.0, ...)`，QuantLib 迁移遗留（活跃代码现无 `stdDev_` 校验，删注释不改行为） |
| `WtOptionCore` | `OptionValues.h:234,247,302,326` | `m_stkfwd` 初始化/getter/setter/成员，已由 `m_fwd`/`getForward`/`setForward` 替代，全仓无引用 |
| `WtOptionCore` | `OptionPricer2.cpp:51` | `// #include <tbb/parallel_for.h> // Replaced by OpenMP`，CMake 已固定 OpenMP、无 TBB 链接 |
| `TraderCTP` | `TraderCTP.cpp:2038-2067` 及 `672,695,718,743,767,881,1069,1102,1250,1269,1299,1993` | 旧 `/* triggerQuery() */` 与 12 处 `//triggerQuery();`，已由 `run()` 中 `m_thrdWorker` 轮询队列替代；`m_strandIO` 已无声明 |
| `TraderCTP` | `942,1908` | `//g_orderMgr.onRspEntrust(entrust, err);`，下一行已用 `m_sink->onRspEntrust(...)` |
| `TraderCTP` | `1774` | 旧 string 返回版 `generateEntrustID`，下一行已改为 `generateEntrustID(pRet->getEntrustID(), ...)` |
| `TraderCTP` | `1340` | `//ReqQryTradingAccount();`，已由查询队列机制取代 |
| `TraderCTP` | `2005` | `//sleep_for(1000ms)`，历史 workaround |
| `TraderEsunny` | `TraderEsunny.cpp:114,380,381,392,780,1399,1450` | 旧 flowdir 硬编码、旧 EntrustID/`setOrderID(int)`、旧 2 参 `generateEntrustID`、旧 `log_path`、旧 `handleTraderLog`、不可编译的 `pFund->F`（结构体无 `F` 字段） |
| `TraderEsunny` | `TraderEsunny.h:233,235,247,249,250,258,272,282` | 旧 CTP 风格方法声明，已有活跃 Esunny 版本（4 参 `generateEntrustID`/`extractEntrustID`、`UdpAuth`、`GetUdpAuthCode`） |
| `TraderEsunny` | `UdpClient.cpp:39,41` | 硬编码 `127.0.0.1:27015`，活跃行已使用参数 `toip`/`toport` |
| `WtCore` | `HftStraBaseCtx.cpp:361-376,392-407,657-676`、`WtEngine.cpp:800-819`、`WtSelEngine.cpp:428-438` | `isStdFutHotCode`/`isStdFut2ndCode` 旧块，相关函数定义已从 `CodeHelper.hpp` 移除，活跃路径改为 `extractStdCode(..., get_hot_mgr())` + `_ruletag` |
| `WtCore` | `TraderAdapter.cpp:815-963`、`SelStraBaseCtx.cpp:856,881,895` | `//if (maxQty > 0)` / `//if (leftQty == 0)` 旧浮点比较，下方已用 `decimal::gt`/`decimal::eq` |
| `WtCore` | `HftStraBaseCtx.h:333-334` | 旧 `OrderMap`/`_orders`，下方已改为 `boost::circular_buffer<OrderTag>` |
| `WtCore` | `WtLocalExecuter.cpp:398-535`、`WtArbiExecuter.cpp:398-535` | 旧同步 `on_tick/on_trade/...` 调用，已改为 `_pool->schedule(...)`（保留 `else` 同步分支） |
| `WtCore` | `WtCtaEngine.cpp:191-204` | 旧 `target_pos` 初始化打印/缩放块，已由 `commit_cached_targets(...)` 接管 |

### B 类：应保留（文档/公式注释，非死代码）
| 位置 | 原因 |
|---|---|
| `OptionPricer2.cpp:1202-1203` | `updateAtmVolSprd` 移植 quantbox 的公式说明，下方有活跃实现，不是被替代代码 |
| `BlackCalc.cpp:18,25`、`GvvVolCurve.cpp:167` | 数学公式注释 |

### C 类：暂留 / 需维护者确认后再处理
| 位置 | 关注点 |
|---|---|
| `TraderCTP.cpp:155` | `//m_pUserAPI->RegisterSpi(NULL);`：释放期 SPI 解绑安全选项，需确认 `Release()` 回调竞态 |
| `TraderCTP.cpp:421` | `//req.MinVolume = 1;`：FOK 报单字段，需确认柜台字段规范 |
| `TraderCTP.cpp:2030` | `//strcpy(req.UserProductInfo, m_strProdInfo.c_str());`：`login()` 仍在用 `m_strProdInfo`；需确认认证字段要求，若恢复须用 `wt_strcpy` |
| `WtDiffExecuter.cpp:205,574,620,643` | `//SpinLock lock(_mtx_units);`：`_mtx_units` 成员仍在，可能有意改为无锁/单线程；建议确认线程模型后改写为说明或恢复锁 |
| `WtCore` 涉及资金/费用零散注释（`CtaStraBaseCtx.cpp:1443,1467`、`SelStraBaseCtx.cpp:813,838,903,924`、`HftStraBaseCtx.cpp:896` 等） | 涉及 `ASSERT`/费用扣减/`mutate_fund` 是否被新路径接管，需逐处确认 |
