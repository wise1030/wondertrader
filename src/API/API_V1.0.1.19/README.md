# 易盛启明星 V10 API

| 组件 | 版本 | 来源 |
|---|---|---|
| 交易 API（DstarTradeApi*） | 1.0.1.19-20240118（适用柜台 38.1+） | `quantbox/thirdparty/esunnyV10/1.0.1.19-20240118/` |
| 行情 API（DstarQuoteApi*） | V1.0.0.7-20240410 | `quantbox/thirdparty/esunnyV10/启明星V10API/易盛启明星V10行情API_V1.0.0.7-20240410/` |

> 行情与交易为**独立版本号**；头文件分属两套 API，共处本目录以匹配代码 `../API/API_V1.0.1.19/Dstar*.h` 引用路径。行情头文件采用 Linux 包内版本（LF 行尾；与 Windows 包内容仅行尾差异，已核）。

## 内容

| 文件 | 说明 |
|---|---|
| `DstarTradeApi.h` / `DstarTradeApiStruct.h` / `DstarTradeApiDataType.h` / `DstarTradeApiError.h` | 交易 API 头文件（TraderEsunny） |
| `DstarQuoteApi.h` / `DstarQuoteApiStruct.h` / `DstarQuoteApiDataType.h` / `DstarQuoteApiError.h` | 行情 API 头文件（ParserEsunny） |
| `linux/libdstartradeapi.so` | 交易库 Linux x86-64 **标准版**（md5 `1aec96b3...`） |
| `linux/libdstarquoteapi.so` | 行情库 Linux x86-64（md5 `13e990f5...`） |
| `linux_auth/libdstartradeapi.so` | 交易库 Linux x86-64 **看穿式测试密钥库版**（md5 `09293152...`）——连易盛仿真/穿透式监管测试环境使用（AuthCode/APPID=`Demo_TestCollect`） |
| `x64/libdstarquoteapi.dll` / `.lib` | 行情库 Windows 64 位 |
| `x86/libdstarquoteapi.dll` / `.lib` / `libdstartradeapi.dll` / `.lib` | 交易/行情库 Windows 32 位 |

## 测试环境（来源：V10测试环境.txt）

- IP：`61.163.243.173` 或 `123.161.206.213`
- UDP 下单端口：`6666`；TCP 查询通知端口：`6668`
- 穿透式监管仿真测试：AuthCode/APPID = `Demo_TestCollect`
- 模拟账户注册：https://wj.qq.com/s2/13410982/19c8/

## 运行时部署

两模块经 `getBinDir() + wrap_module()` 动态加载：部署时将 `libdstartradeapi.so`（仿真用 `linux_auth/` 版）与 `libdstarquoteapi.so` 拷至运行 bin 目录（同 CTP `thosttraderapi_se.so` 惯例）。
