/*!
 * \file ParserAdapter.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "ParserAdapter.h"
#include "WtUftEngine.h"
#include "WtHelper.h"

#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/IBaseDataMgr.h"

#include "../Share/StrUtil.hpp"

#include "../WTSTools/WTSLogger.h"

USING_NS_WTP;

//////////////////////////////////////////////////////////////////////////
//ParserAdapter
ParserAdapter::ParserAdapter()
	: _parser_api(NULL)
	, _remover(NULL)
	, _stopped(false)
	, _bd_mgr(NULL)
	, _stub(NULL)
	, _cfg(NULL)
	, _hInst(NULL)
	, _owns_api(false)
	, _released(false)
{
}


ParserAdapter::~ParserAdapter()
{
	release(); // F5: 析构兜底释放 (release 内部 _released 幂等, 防未显式 release 时泄 _cfg/API/模块句柄)
}

bool ParserAdapter::init(const char* id, WTSVariant* cfg, IParserStub* stub, IBaseDataMgr* bgMgr)
{
	if (cfg == NULL)
		return false;

	_stub = stub;
	_bd_mgr = bgMgr;
	_id = id ? id : "";
	_owns_api = true;
	_released = false;

	if (_cfg != NULL)
		return false;

	_cfg = cfg;
	_cfg->retain();

	// F5: init 任何一步失败都经 release() 完整回收 (_parser_api/_remover/_hInst/_cfg), 且如实返回 false (原中间失败 return false 泄 retain, 末尾 init 失败反 return true)
	if (cfg->getString("module").empty())
	{
		release();
		return false;
	}

	std::string module = DLLHelper::wrap_module(cfg->getCString("module"), "lib");
	std::string dllpath = WtHelper::getModulePath(module.c_str(), "parsers", true);
	if (!StdFile::exists(dllpath.c_str()))
		dllpath = WtHelper::getModulePath(module.c_str(), "parsers", false);

	DllHandle hInst = DLLHelper::load_library(dllpath.c_str());
	if (hInst == NULL)
	{
		WTSLogger::log_dyn("parser", _id.c_str(), LL_ERROR, "[{}] Parser module {} loading failed", _id.c_str(), dllpath.c_str());
		release();
		return false;
	}
	_hInst = hInst;
	WTSLogger::log_dyn("parser", _id.c_str(), LL_INFO, "[{}] Parser module {} loaded", _id.c_str(), dllpath.c_str());

	FuncCreateParser pFuncCreateParser = (FuncCreateParser)DLLHelper::get_symbol(hInst, "createParser");
	_remover = (FuncDeleteParser)DLLHelper::get_symbol(hInst, "deleteParser");
	if (pFuncCreateParser == NULL || _remover == NULL)
	{
		WTSLogger::log_dyn("parser", _id.c_str(), LL_FATAL, "[{}] Entrance createParser/deleteParser not found in {}", _id.c_str(), dllpath.c_str());
		release();
		return false;
	}

	_parser_api = pFuncCreateParser();
	if (_parser_api == NULL)
	{
		WTSLogger::log_dyn("parser", _id.c_str(), LL_FATAL, "[{}] Creating parser api failed", _id.c_str());
		release();
		return false;
	}

	const std::string& strFilter = cfg->getString("filter");
	if (!strFilter.empty())
	{
		const StringVector &ayFilter = StrUtil::split(strFilter, ",");
		for (auto it = ayFilter.begin(); it != ayFilter.end(); ++it)
			_exchg_filter.insert(*it);
	}

	std::string strCodes = cfg->getString("code");
	if (!strCodes.empty())
	{
		const StringVector &ayCodes = StrUtil::split(strCodes, ",");
		for (auto it = ayCodes.begin(); it != ayCodes.end(); ++it)
			_code_filter.insert(*it);
	}

	_parser_api->registerSpi(this);
	if (!_parser_api->init(cfg))
	{
		WTSLogger::log_dyn("parser", _id.c_str(), LL_ERROR, "[{}] Parser initializing failed: api initializing failed...", _id.c_str());
		release();
		return false;
	}

	// 订阅过滤合约集合 (判空保护 _bd_mgr 与 ay)
	ContractSet contractSet;
	WTSArray* ay = _bd_mgr ? _bd_mgr->getContracts() : NULL;
	if (ay != NULL)
	{
		for (auto it = ay->begin(); it != ay->end(); it++)
		{
			WTSContractInfo* cInfo = STATIC_CONVERT(*it, WTSContractInfo*);
			if (cInfo == NULL)
				continue;
			if (!_code_filter.empty())
			{
				if (_code_filter.find(cInfo->getFullCode()) != _code_filter.end() ||
					_code_filter.find(cInfo->getFullPid()) != _code_filter.end())
					contractSet.insert(cInfo->getFullCode());
				continue;
			}
			if (!_exchg_filter.empty())
			{
				if (_exchg_filter.find(cInfo->getExchg()) != _exchg_filter.end())
					contractSet.insert(cInfo->getFullCode());
				continue;
			}
			contractSet.insert(cInfo->getFullCode());
		}
		ay->release();
	}

	_parser_api->subscribe(contractSet);
	contractSet.clear();
	return true;
}

bool ParserAdapter::initExt(const char* id, IParserApi* api, IParserStub* stub, IBaseDataMgr* bgMgr)
{
	if (api == NULL)
		return false;

	_parser_api = api;
	_stub = stub;
	_bd_mgr = bgMgr;
	_id = id ? id : "";
	_owns_api = false; // 外部注入实例不由 ParserAdapter delete (支持栈上 mock 测试与外部宿主)
	_released = false;
	_remover = NULL;
	_hInst = NULL;

	_parser_api->registerSpi(this);
	if (!_parser_api->init(NULL))
	{
		WTSLogger::log_dyn("parser", _id.c_str(), LL_ERROR, "[{}] Parser initExt failed: api init failed...", _id.c_str());
		_parser_api->registerSpi(NULL);
		_parser_api = nullptr;
		return false;
	}

	ContractSet contractSet;
	WTSArray* ay = _bd_mgr ? _bd_mgr->getContracts() : NULL;
	if (ay != NULL)
	{
		for (auto it = ay->begin(); it != ay->end(); it++)
		{
			WTSContractInfo* cInfo = STATIC_CONVERT(*it, WTSContractInfo*);
			if (cInfo == NULL)
				continue;
			if (!_code_filter.empty())
			{
				if (_code_filter.find(cInfo->getFullCode()) != _code_filter.end() ||
					_code_filter.find(cInfo->getFullPid()) != _code_filter.end())
					contractSet.insert(cInfo->getFullCode());
				continue;
			}
			if (!_exchg_filter.empty())
			{
				// F5: 修复原 _exchg_filter.find 迭代器与 _code_filter.end() 跨容器比较 UB
				if (_exchg_filter.find(cInfo->getExchg()) != _exchg_filter.end())
					contractSet.insert(cInfo->getFullCode());
				continue;
			}
			contractSet.insert(cInfo->getFullCode());
		}
		ay->release();
	}

	_parser_api->subscribe(contractSet);
	contractSet.clear();
	return true;
}

void ParserAdapter::release()
{
	if (_released)
		return;
	_released = true;
	_stopped = true;

	if (_parser_api)
	{
		// F5 停机顺序: 先注销 SPI 回调 (停回调入 ctx), 再 disconnect (停/join 网关内部线程), 再 release 资源, 最后销毁实例
		_parser_api->registerSpi(NULL);
		_parser_api->disconnect();
		_parser_api->release();
		if (_owns_api)
		{
			if (_remover)
				_remover(_parser_api); // deleteParser 会将引用置 NULL
			else
				delete _parser_api;
		}
		_parser_api = nullptr;
	}

	// 实例销毁之后再卸载模块动态库, 并清空函数指针防悬空
	if (_hInst)
	{
		DLLHelper::free_library(_hInst);
		_hInst = NULL;
	}
	_remover = nullptr;

	if (_cfg)
	{
		_cfg->release(); // 配对 init 中 _cfg->retain() (原从不释放)
		_cfg = nullptr;
	}
}

bool ParserAdapter::run()
{
	if (_parser_api == NULL)
		return false;

	_parser_api->connect();
	return true;
}

void ParserAdapter::handleQuote(WTSTickData *quote, uint32_t procFlag)
{
	if (quote == NULL || _stopped || quote->actiondate() == 0)
		return;

	WTSContractInfo* cInfo = quote->getContractInfo();
	if (cInfo == NULL && _bd_mgr) cInfo = _bd_mgr->getContract(quote->code(), quote->exchg());
	if (cInfo == NULL)
		return;

	quote->setCode(cInfo->getFullCode());

	_stub->handle_push_quote(quote);
}

void ParserAdapter::handleOrderQueue(WTSOrdQueData* ordQueData)
{
	if (_stopped)
		return;

	if (!_exchg_filter.empty() && (_exchg_filter.find(ordQueData->exchg()) == _exchg_filter.end()))
		return;

	if (ordQueData->actiondate() == 0 || ordQueData->tradingdate() == 0)
		return;

	WTSContractInfo* cInfo = _bd_mgr->getContract(ordQueData->code(), ordQueData->exchg());
	if (cInfo == NULL)
		return;

	ordQueData->setCode(cInfo->getFullCode());

	if (_stub)
		_stub->handle_push_order_queue(ordQueData);
}

void ParserAdapter::handleOrderDetail(WTSOrdDtlData* ordDtlData)
{
	if (_stopped)
		return;

	if (!_exchg_filter.empty() && (_exchg_filter.find(ordDtlData->exchg()) == _exchg_filter.end()))
		return;

	if (ordDtlData->actiondate() == 0 || ordDtlData->tradingdate() == 0)
		return;

	WTSContractInfo* cInfo = _bd_mgr->getContract(ordDtlData->code(), ordDtlData->exchg());
	if (cInfo == NULL)
		return;

	ordDtlData->setCode(cInfo->getFullCode());

	if (_stub)
		_stub->handle_push_order_detail(ordDtlData);
}

void ParserAdapter::handleTransaction(WTSTransData* transData)
{
	if (_stopped)
		return;

	if (!_exchg_filter.empty() && (_exchg_filter.find(transData->exchg()) == _exchg_filter.end()))
		return;

	if (transData->actiondate() == 0 || transData->tradingdate() == 0)
		return;

	WTSContractInfo* cInfo = _bd_mgr->getContract(transData->code(), transData->exchg());
	if (cInfo == NULL)
		return;

	transData->setCode(cInfo->getFullCode());

	if (_stub)
		_stub->handle_push_transaction(transData);
}


void ParserAdapter::handleParserLog(WTSLogLevel ll, const char* message)
{
	if (_stopped)
		return;

	WTSLogger::log_dyn_raw("parser", _id.c_str(), ll, message);
}


//////////////////////////////////////////////////////////////////////////
//ParserAdapterMgr
void ParserAdapterMgr::release()
{
	for (auto it = _adapters.begin(); it != _adapters.end(); it++)
	{
		it->second->release();
	}

	_adapters.clear();
}

bool ParserAdapterMgr::addAdapter(const char* id, ParserAdapterPtr& adapter)
{
	if (adapter == NULL || strlen(id) == 0)
		return false;

	auto it = _adapters.find(id);
	if (it != _adapters.end())
	{
		WTSLogger::error(" Same name of parsers: {}", id);
		return false;
	}

	_adapters[id] = adapter;

	return true;
}


ParserAdapterPtr ParserAdapterMgr::getAdapter(const char* id)
{
	auto it = _adapters.find(id);
	if (it != _adapters.end())
	{
		return it->second;
	}

	return ParserAdapterPtr();
}

void ParserAdapterMgr::run()
{
	for (auto it = _adapters.begin(); it != _adapters.end(); it++)
	{
		it->second->run();
	}

	WTSLogger::info("{} parsers started", _adapters.size());
}