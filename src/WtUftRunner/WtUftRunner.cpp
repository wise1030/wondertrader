/*!
 * /file WtUftRunner.cpp
 * /project	WonderTrader
 *
 * /author Wesley
 * /date 2020/03/30
 * 
 * /brief 
 */
#include "WtUftRunner.h"
#include "../WtUftCore/ShareManager.h"

#include "../WtUftCore/WtHelper.h"
#include "../WtUftCore/UftStraContext.h"

#include "../Includes/WTSVariant.hpp"
#include "../WTSTools/WTSLogger.h"
#include "../WTSUtils/WTSCfgLoader.h"
#include "../WTSUtils/SignalHook.hpp"
#include "../Share/StrUtil.hpp"

const char* getBinDir()
{
	static std::string basePath;
	if (basePath.empty())
	{
		basePath = boost::filesystem::initial_path<boost::filesystem::path>().string();

		basePath = StrUtil::standardisePath(basePath);
	}

	return basePath.c_str();
}



WtUftRunner::WtUftRunner()
	: _config(NULL)
{
	install_signal_hooks([](const char* message) {
		WTSLogger::error(message);
	}, [this](bool bStopped) {
		_to_exit.store(bStopped, std::memory_order_release);
	});
}


WtUftRunner::~WtUftRunner()
{
	cleanup();
}

void WtUftRunner::init(const std::string& filename)
{
	WTSLogger::init(filename.c_str());

	WtHelper::setInstDir(getBinDir());
}

bool WtUftRunner::config(const std::string& filename)
{
	_config = WTSCfgLoader::load_from_file(filename.c_str());
	if(_config == NULL)
	{
		WTSLogger::error("Loading config file {} failed", filename);
		return false;
	}

	//基础数据文件 (判空防配置缺 basefiles 时直接解引用崩溃)
	WTSVariant* cfgBF = _config->get("basefiles");
	if (cfgBF == NULL || cfgBF->type() != WTSVariant::VT_Object)
	{
		WTSLogger::error("Config {} missing valid basefiles object", filename);
		return false;
	}
	if (cfgBF->get("session"))
		_bd_mgr.loadSessions(cfgBF->getCString("session"));

	WTSVariant* cfgItem = cfgBF->get("commodity");
	if (cfgItem)
	{
		if (cfgItem->type() == WTSVariant::VT_String)
			_bd_mgr.loadCommodities(cfgItem->asCString());
		else if (cfgItem->type() == WTSVariant::VT_Array)
			for (uint32_t i = 0; i < cfgItem->size(); i++) _bd_mgr.loadCommodities(cfgItem->get(i)->asCString());
	}

	cfgItem = cfgBF->get("contract");
	if (cfgItem)
	{
		if (cfgItem->type() == WTSVariant::VT_String)
			_bd_mgr.loadContracts(cfgItem->asCString());
		else if (cfgItem->type() == WTSVariant::VT_Array)
			for (uint32_t i = 0; i < cfgItem->size(); i++) _bd_mgr.loadContracts(cfgItem->get(i)->asCString());
	}

	if (cfgBF->get("holiday"))
		_bd_mgr.loadHolidays(cfgBF->getCString("holiday"));

	// F5: 核心初始化返回值显式检查 —— 任何关键子系统/通道/策略初始化失败都中止 config 返回 false, 不再带病空跑
	if (!initEngine())
	{
		WTSLogger::error("initEngine failed (missing env section or engine init error)");
		return false;
	}

	if (!initDataMgr())
	{
		WTSLogger::warn("initDataMgr skipped or failed (no data section); bar data service may be unavailable");
	}

	if (_config->has("share_domain"))
	{
		WTSVariant* cfg = _config->get("share_domain");
		ShareManager::self().set_engine(&_uft_engine);
		ShareManager::self().initialize(cfg->getCString("module"));
		ShareManager::self().init_domain(cfg->getCString("name"));
	}

	if(!_act_policy.init(_config->getCString("bspolicy")))
	{
		// 原仅打错误日志继续运行, 但缺 policy 时 buy/sell 无规则可交易; 保持不中断但显式告警 (与既有语义一致, buy/sell 已加空组防崩)
		WTSLogger::error("ActionPolicyMgr init failed, please check config (buy/sell will use empty policy rule group until configured)");
	}

	auto loadChannelCfg = [this](const char* section, bool isParser) -> bool {
		WTSVariant* cfgSec = _config->get(section);
		if (!cfgSec)
			return true; // 未配置该类通道
		if (cfgSec->type() == WTSVariant::VT_String)
		{
			const char* fn = cfgSec->asCString();
			if (!StdFile::exists(fn))
			{
				WTSLogger::error("{} configuration {} not exists", section, fn);
				return false;
			}
			WTSLogger::info("Reading {} config from {}...", section, fn);
			WTSVariant* var = WTSCfgLoader::load_from_file(fn);
			if (!var)
			{
				WTSLogger::error("Loading {} config {} failed", section, fn);
				return false;
			}
			bool ok = isParser ? initParsers(var->get("parsers")) : initTraders(var->get("traders"));
			var->release();
			return ok;
		}
		else if (cfgSec->type() == WTSVariant::VT_Array)
		{
			return isParser ? initParsers(cfgSec) : initTraders(cfgSec);
		}
		WTSLogger::error("Config section {} must be a file path string or array", section);
		return false;
	};

	if (!loadChannelCfg("parsers", true) || !loadChannelCfg("traders", false))
		return false;

	if (!initUftStrategies())
	{
		WTSLogger::error("initUftStrategies failed (invalid active strategy id/name/trader/init failure); aborting startup");
		return false;
	}

	initEvtNotifier(); // notifier 可选, active=false 时内部直接返回 false 属正常

	return true;
}

bool WtUftRunner::initUftStrategies()
{
	WTSVariant* cfgRoot = _config->get("strategies");
	if (cfgRoot == NULL || cfgRoot->type() != WTSVariant::VT_Object)
		return false;

	WTSVariant* cfg = cfgRoot->get("uft");
	if (cfg == NULL || cfg->type() != WTSVariant::VT_Array)
		return false;

	std::string path = WtHelper::getCWD() + "uft/";
	_uft_stra_mgr.loadFactories(path.c_str());

	// F5 预检 Pass 1: 在创建任何策略/上下文之前, 一次性检查所有 active 策略的 id 非空且不重复、name 非空、绑定 trader 存在
	// 任何一项不合格直接返回 false (零半成品 ctx/策略实例残留), 与脚本预检口径一致形成纵深防御。
	std::unordered_set<std::string> seenIds;
	for (uint32_t idx = 0; idx < cfg->size(); idx++)
	{
		WTSVariant* cfgItem = cfg->get(idx);
		if (cfgItem == NULL || cfgItem->type() != WTSVariant::VT_Object)
		{
			WTSLogger::error("strategies.uft[{}] is not an object", idx);
			return false;
		}
		if (!cfgItem->getBoolean("active"))
			continue;

		const char* id = cfgItem->getCString("id");
		const char* name = cfgItem->getCString("name");
		const char* traderid = cfgItem->getCString("trader");
		if (id == NULL || std::string(id).find_first_not_of(" \t\r\n") == std::string::npos)
		{
			WTSLogger::error("Active UFT strategy at index {} has empty id", idx);
			return false;
		}
		if (seenIds.find(id) != seenIds.end())
		{
			WTSLogger::error("Duplicate active UFT strategy id [{}] at index {} refused", id, idx);
			return false;
		}
		seenIds.insert(id);

		if (name == NULL || std::string(name).find_first_not_of(" \t\r\n") == std::string::npos)
		{
			WTSLogger::error("Active UFT strategy [{}] has empty name", id);
			return false;
		}
		if (traderid == NULL || *traderid == '\0' || !_traders.getAdapter(traderid))
		{
			WTSLogger::error("Active UFT strategy [{}] bound trader [{}] does not exist in initialized traders", id, traderid ? traderid : "");
			return false;
		}
	}

	// Pass 2: 逐项创建/初始化/绑定, 任一步失败立即清理已登记项并返回 false
	for (uint32_t idx = 0; idx < cfg->size(); idx++)
	{
		WTSVariant* cfgItem = cfg->get(idx);
		if(!cfgItem->getBoolean("active"))
			continue;

		const char* id = cfgItem->getCString("id");
		const char* name = cfgItem->getCString("name");
		UftStrategyPtr stra = _uft_stra_mgr.createStrategy(name, id);
		if (!stra || stra->self() == NULL)
		{
			WTSLogger::error("UFT Strategy {}({}) create failed (duplicate/null/factory missing)", name, id);
			return false;
		}

		// F5: UftStrategy::init 返回 bool (UftStrategyDefs.h:49), 失败必须回滚策略实例并中止加载 (原忽略返回值带错启动)
		if (!stra->self()->init(cfgItem->get("params")))
		{
			WTSLogger::error("UFT Strategy {}({}) init(params) returned false; refusing to start it", name, id);
			_uft_stra_mgr.removeStrategy(id); // 触发 wrapper 析构 deleteStrategy (此时 ctx 尚未创建)
			return false;
		}
		WTSLogger::info("UFT Strategy {}({}) created and initialized", name, id);

		const char* traderid = cfgItem->getCString("trader");
		TraderAdapterPtr trader = _traders.getAdapter(traderid);
		if (!trader)
		{
			_uft_stra_mgr.removeStrategy(id);
			return false;
		}

		UftStraContext* rawCtx = new UftStraContext(&_uft_engine, id);
		UftContextPtr ctx(rawCtx); // shared_ptr<IUftStraCtx>
		rawCtx->set_strategy(stra->self());
		rawCtx->setEventNotifier(&_notifier);
		rawCtx->setTrader(trader.get());
		trader->addSink(rawCtx);
		_uft_engine.addContext(ctx);
	}

	return true;
}

bool WtUftRunner::initEngine()
{
	WTSVariant* cfg = _config->get("env");
	if (cfg == NULL)
		return false;

	WTSLogger::info("Trading enviroment initialzied with engine: UFT");
	_uft_engine.init(cfg, &_bd_mgr, &_data_mgr, &_notifier);

	_uft_engine.set_adapter_mgr(&_traders);

	return true;
}


bool WtUftRunner::initDataMgr()
{
	WTSVariant*cfg = _config->get("data");
	if (cfg == NULL)
		return false;

	_data_mgr.init(cfg, &_uft_engine);
	WTSLogger::info("Data manager initialized");

	return true;
}

bool WtUftRunner::initParsers(WTSVariant* cfgParser)
{
	if (cfgParser == NULL || cfgParser->type() != WTSVariant::VT_Array)
		return false;

	// F5 Pass 1: 预查重复 parser id (显式 id 非空不重复; 空 id 稍后生成自动 id), 再统一 init
	std::unordered_set<std::string> seenIds;
	for (uint32_t idx = 0; idx < cfgParser->size(); idx++)
	{
		WTSVariant* cfgItem = cfgParser->get(idx);
		if (!cfgItem || cfgItem->type() != WTSVariant::VT_Object)
			return false;
		if (!cfgItem->getBoolean("active"))
			continue;
		const char* id = cfgItem->getCString("id");
		std::string key = (id && *id) ? std::string(id) : ("__auto_idx_" + std::to_string(idx));
		if (seenIds.find(key) != seenIds.end())
		{
			WTSLogger::error("Duplicate active parser id [{}] refused before init", key);
			return false;
		}
		seenIds.insert(key);
	}

	uint32_t count = 0;
	for (uint32_t idx = 0; idx < cfgParser->size(); idx++)
	{
		WTSVariant* cfgItem = cfgParser->get(idx);
		if(!cfgItem->getBoolean("active"))
			continue;

		const char* id = cfgItem->getCString("id");
		std::string realid = id;
		if (realid.empty())
		{
			static uint32_t auto_parserid = 1000;
			realid = StrUtil::printf("auto_parser_%u", auto_parserid++);
			while (_parsers.getAdapter(realid.c_str()))
				realid = StrUtil::printf("auto_parser_%u", ++auto_parserid);
		}

		ParserAdapterPtr adapter(new ParserAdapter);
		if (!adapter->init(realid.c_str(), cfgItem, &_uft_engine, &_bd_mgr))
		{
			WTSLogger::error("Parser [{}] init failed, aborting parser config", realid);
			adapter->release();
			return false;
		}
		if (!_parsers.addAdapter(realid.c_str(), adapter))
		{
			adapter->release();
			return false;
		}
		count++;
	}

	WTSLogger::info("{} parsers loaded", count);
	return true;
}

bool WtUftRunner::initTraders(WTSVariant* cfgTrader)
{
	if (cfgTrader == NULL || cfgTrader->type() != WTSVariant::VT_Array)
		return false;

	// F5 Pass 1: 预查重复/空 trader id 再 init (原 id 重复靠 addAdapter 拒入 map, 但 adapter->init 已执行且返回值被忽略 -> 泄漏底层连接)
	std::unordered_set<std::string> seenIds;
	for (uint32_t idx = 0; idx < cfgTrader->size(); idx++)
	{
		WTSVariant* cfgItem = cfgTrader->get(idx);
		if (!cfgItem || cfgItem->type() != WTSVariant::VT_Object)
			return false;
		if (!cfgItem->getBoolean("active"))
			continue;

		const char* id = cfgItem->getCString("id");
		std::string key = (id && *id) ? std::string(id) : "";
		if (key.find_first_not_of(" \t\r\n") == std::string::npos)
		{
			WTSLogger::error("Active trader at index {} has empty id", idx);
			return false;
		}
		if (seenIds.find(key) != seenIds.end())
		{
			WTSLogger::error("Duplicate active trader id [{}] refused before init", key);
			return false;
		}
		seenIds.insert(key);
	}

	uint32_t count = 0;
	for (uint32_t idx = 0; idx < cfgTrader->size(); idx++)
	{
		WTSVariant* cfgItem = cfgTrader->get(idx);
		if (!cfgItem->getBoolean("active"))
			continue;

		const char* id = cfgItem->getCString("id");
		TraderAdapterPtr adapter(new TraderAdapter());
		if (!adapter->init(id, cfgItem, &_bd_mgr, &_act_policy))
		{
			WTSLogger::error("Trader [{}] init failed, aborting trader config", id ? id : "");
			adapter->release();
			return false;
		}
		if (!_traders.addAdapter(id, adapter))
		{
			adapter->release();
			return false;
		}

		count++;
	}

	WTSLogger::info("{} traders loaded", count);
	return true;
}

bool WtUftRunner::initEvtNotifier()
{
	WTSVariant* cfg = _config->get("notifier");
	if (cfg == NULL || cfg->type() != WTSVariant::VT_Object)
		return false;

	_notifier.init(cfg);

	return true;
}

void WtUftRunner::run(bool bAsync /* = false */)
{
	try
	{
		_uft_engine.run();

		_parsers.run();
		_traders.run();

		if (_config && _config->has("share_domain"))
			ShareManager::self().start_watching(2);

		while(!_to_exit.load(std::memory_order_acquire))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
	catch (...)
	{
		print_stack_trace([](const char* message) {
			WTSLogger::error(message);
		});
	}
}

void WtUftRunner::cleanup()
{
	// F5 + 复核加固: 幂等且严格消除「ctx 先毁/策略 timer 后停」UAF 窗口与跨线程 _strategy 读写竞争的安全停机顺序
	if (_cleaned)
		return;
	_cleaned = true;
	_to_exit.store(true, std::memory_order_release);

	// 1) 停并 join 引擎分钟 ticker, 切断引擎定时/session 回调进入 ctx 的来源
	_uft_engine.stop();

	// 2) 释放全部行情网关 (内部 disconnect join 线程后 delete parser 卸模块), 切断行情推入引擎/ctx 的来源
	_parsers.release();

	// 3) 逐个调用各 TraderAdapter::release() 停并 join 交易网关线程, 但保留 _traders._adapters 中 TraderAdapter 对象暂不销毁:
	//    本步返回后所有外部回调线程 (引擎/行情/交易) 均已 join, 不再执行任何 ctx 方法; 同时 TraderAdapter 仍存活供下一步 removeSink
	for (const auto& kv : _traders.getAdapters())
	{
		if (kv.second)
			kv.second->release();
	}

	// 4) 在无任何外部线程再调 ctx 的单线程环境下, detach 所有 ctx 的 sink/_trader/_strategy 裸引用但保留 ctx 对象存活:
	//    此后 ctx->_strategy 为 null 不再回调策略; ctx->_trader 为 null 且 stra_* 已加判空兜底
	_uft_engine.detachContextsOnly();

	// 5) 销毁所有策略实例: 策略析构置 _shutting_down 并 join 其内部 closeout timer / async arb 后台线程;
	//    此间 _ctx_map 尚未清空 (ctx 对象内存仍存活), 即使 timer 在 join 前最后一次醒来读 _timer_ctx 也绝不指向已释放内存
	_uft_stra_mgr.clearStrategies();

	// 6) 策略线程与外部线程均已退出后, 清 _ctx_map 释放全部 ctx 对象 (ctx->_trader 已为 null, 析构不会触碰已释放对象)
	_uft_engine.clearContexts();

	// 7) 清空 _traders._adapters 释放 TraderAdapter C++ 对象 (其 release() 幂等已在第 3 步执行过, 此处仅幂等早退并释放 _stat_map)
	_traders.release();

	// 8) 释放 runner 配置树引用计数
	if (_config)
	{
		_config->release();
		_config = nullptr;
	}
}

const char* LOG_TAGS[] = {
	"all",
	"debug",
	"info",
	"warn",
	"error",
	"fatal",
	"none"
};

void WtUftRunner::handleLogAppend(WTSLogLevel ll, const char* msg)
{
}