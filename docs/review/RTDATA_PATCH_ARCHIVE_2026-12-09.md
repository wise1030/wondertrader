# rtdata.json 补丁存档（已回滚，待根因定位后重新评估）

- **日期**: 2026-12-08 提出 / 12-09 回滚
- **回滚原因**: 部署后 12-09 00:15（跨交易日启动）偶发 **bus error**（SIGBUS，trader init 线程崩，进程幸存但通道死）。同一版本 12-08 22:18（同日启动）跑过一夜未崩——**跨日启动 + 补丁版本的时序关联**高度可疑，gdb 45s 窗口未复现（偶发时序），SIGBUS 无法 catch 隔离——**回滚隔离**（回滚后启动正常）。
- **决策反思**: TraderAdapter 是 CTP/Esunny 共用的框架适配层——**新通道接入关键期不应顺手改共享框架层**（GUI 通道视图是增强项非刚需）。本次接入的教训：框架层修改必须与通道验证解耦（等通道稳定运行数日后再做，且先定位偶发崩溃根因）。
- **状态**: 已回滚（git checkout，f5964168 白盘稳定版）。补丁内容如下存档，**根因定位（疑似跨日启动 + mmap/文件写时序）并验证后可重新应用**。

## 补丁内容（重建自实施记录，可 `git apply` 于回滚前基线）

### 1. `src/WtUftCore/TraderAdapter.h`

```cpp
// public 方法区（onRspPosition 声明后）新增:
	// 2026-12-08 GUI 通道视图补齐: rtdata.json (对齐 WtCore TraderAdapter::saveData 契约,
	// 路径 {baseDir}generated/traders/{chnlid}/rtdata.json, WtMonSvr DataMgr.get_channel_* 消费)
	virtual void saveData(WTSArray* ayFunds = NULL);
	virtual void initSaveData();

// 成员区（_order_pattern 与 _trading_day 之间）新增:
	// 2026-12-08 rtdata.json (GUI 通道视图数据源, 对齐 WtCore TraderAdapter)
	std::string			_rt_data_file;
	bool				_save_data = false;
	WTSArray*			_last_funds = NULL;		// 最近一次资金应答缓存(saveData 拼 funds 段)
	uint64_t			_last_rt_write = 0;		// rtdata 写盘节流(秒)
```

### 2. `src/WtUftCore/TraderAdapter.cpp`

```cpp
// init() 内, "_cfg = params; _cfg->retain();" 之后:
	// 2026-12-08 GUI 通道视图: 接入 savedata 配置 (原为死配置) + rtdata.json 落盘
	_save_data = params->getBoolean("savedata");
	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] savedata={} (params={} type={})",
		_id.c_str(), _save_data ? "true" : "false",
		params != NULL ? "nonnull" : "null",
		params != NULL ? params->type() : -1);
	if (_save_data)
		initSaveData();

// 新增两个方法（onPushOrder 之前）:
void TraderAdapter::initSaveData()
{
	// 路径契约 = WtMonSvr DataMgr.get_channel_* 读 {deploy}/generated/traders/{chnlid}/rtdata.json
	std::stringstream ss;
	ss << WtHelper::getBaseDir() << "traders/" << _id << "/";
	std::string folder = ss.str();
	BoostFile::create_directories(folder.c_str());
	_rt_data_file = folder + "rtdata.json";
	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] rtdata file: {}", _id.c_str(), _rt_data_file);
}

void TraderAdapter::saveData(WTSArray* ayFunds /* = NULL */)
{
	if (_rt_data_file.empty())
		return;

	uint64_t now = TimeUtils::getLocalTimeNow();
	if (now - _last_rt_write < 5000)
		return;
	_last_rt_write = now;

	rj::Document root(rj::kObjectType);
	rj::Document::AllocatorType &allocator = root.GetAllocator();

	{//持仓数据保存 (锁内快照, 锁外序列化 —— 对齐 enumPosition 纪律)
		rj::Value jPos(rj::kArrayType);
		std::vector<std::pair<std::string, PosItem>> snapshot;
		{
			SpinLock lock(_mtx_pos);
			snapshot.reserve(_positions.size());
			for (auto it = _positions.begin(); it != _positions.end(); it++)
				snapshot.emplace_back(it->first, it->second);
		}
		for (auto& [stdCode, pInfo] : snapshot)
		{
			rj::Value pItem(rj::kObjectType);
			pItem.AddMember("code", rj::Value(stdCode.c_str(), allocator), allocator);
			rj::Value longItem(rj::kObjectType);
			longItem.AddMember("newvol", pInfo.l_newvol, allocator);
			longItem.AddMember("newavail", pInfo.l_newavail, allocator);
			longItem.AddMember("prevol", pInfo.l_prevol, allocator);
			longItem.AddMember("preavail", pInfo.l_preavail, allocator);
			pItem.AddMember("long", longItem, allocator);
			rj::Value shortItem(rj::kObjectType);
			shortItem.AddMember("newvol", pInfo.s_newvol, allocator);
			shortItem.AddMember("newavail", pInfo.s_newavail, allocator);
			shortItem.AddMember("prevol", pInfo.s_prevol, allocator);
			shortItem.AddMember("preavail", pInfo.s_preavail, allocator);
			pItem.AddMember("short", shortItem, allocator);
			jPos.PushBack(pItem, allocator);
		}
		root.AddMember("positions", jPos, allocator);
	}

	{//资金保存
		rj::Value jFunds(rj::kObjectType);
		WTSArray* ayF = ayFunds ? ayFunds : _last_funds;
		if (ayF && ayF->size() > 0)
		{
			for (auto it = ayF->begin(); it != ayF->end(); it++)
			{
				WTSAccountInfo* fundInfo = (WTSAccountInfo*)(*it);
				rj::Value fItem(rj::kObjectType);
				fItem.AddMember("prebalance", fundInfo->getPreBalance(), allocator);
				fItem.AddMember("balance", fundInfo->getBalance(), allocator);
				fItem.AddMember("closeprofit", fundInfo->getCloseProfit(), allocator);
				fItem.AddMember("dynprofit", fundInfo->getDynProfit(), allocator);
				fItem.AddMember("margin", fundInfo->getMargin(), allocator);
				fItem.AddMember("fee", fundInfo->getCommission(), allocator);
				fItem.AddMember("available", fundInfo->getAvailable(), allocator);
				fItem.AddMember("deposit", fundInfo->getDeposit(), allocator);
				fItem.AddMember("withdraw", fundInfo->getWithdraw(), allocator);
				jFunds.AddMember(rj::Value(fundInfo->getCurrency(), allocator), fItem, allocator);
			}
		}
		root.AddMember("funds", jFunds, allocator);
	}

	rj::StringBuffer sb;
	rj::PrettyWriter<rj::StringBuffer> writer(sb);
	root.Accept(writer);

	BoostFile bf;
	if (bf.create_new_file(_rt_data_file.c_str()))
	{
		bf.write_file(sb.GetString());
		bf.close_file();
	}
}

// 触发点（三处）:
//   onRspAccount 开头:
	if (_save_data && ayAccounts)
	{
		if (_last_funds) _last_funds->release();
		_last_funds = ayAccounts;
		_last_funds->retain();
		saveData(ayAccounts);
	}
//   onRspPosition 的持仓簿更新循环之后:
		if (_save_data)
			saveData(NULL);
//   release():
	if (_last_funds)
	{
		_last_funds->release();
		_last_funds = NULL;
	}
```

## 根因排查线索（重新启用前必做）

1. **跨日启动专项复现**：git stash 存补丁 → 应用 → **在交易日切换窗口**（如 20:40 夜盘启动、08:40 日盘启动——`_pos_blk._date != _tradingday` 跨日重载分支活跃）跑 gdb 长窗口；
2. **_pos_blk mmap 关联排查**：saveData 的触发点之一在 `onRspPosition` 尾（该回调链路亦触发 `_pos_blk`（position.membin）跨日重载——**两个 mmap/文件写在同一回调时序内的交互**待排查）；
3. **偶发频率统计**：跨日启动 N 次的复现率（1/2 崩 → 50%）；
4. **替代设计**（若根因难定位）：rtdata 落盘移出 TraderAdapter（框架层），改由 **MonitorBridge 或独立 Python 拉取进程**生成通道视图文件（策略进程外聚合，零框架侵入）。
