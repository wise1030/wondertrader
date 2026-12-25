/*!
 * \file UftStrategyMgr.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "UftStrategyMgr.h"

#include <boost/filesystem.hpp>

#include "../Share/StrUtil.hpp"
#include "../Share/StdUtils.hpp"

#include "../WTSTools/WTSLogger.h"


UftStrategyMgr::UftStrategyMgr()
{
}


UftStrategyMgr::~UftStrategyMgr()
{
	// 析构体先显式销毁策略实例 (此时成员 _factories 尚未析构, 工厂对象有效)
	clearStrategies();
}

bool UftStrategyMgr::loadFactories(const char* path)
{
	if (path == NULL || !StdFile::exists(path))
	{
		WTSLogger::error("Directory {} of UFT strategy factory not exists", path ? path : "");
		return false;
	}

	uint32_t count = 0;
	boost::filesystem::path myPath(path);
	boost::filesystem::directory_iterator endIter;
	for (boost::filesystem::directory_iterator iter(myPath); iter != endIter; iter++)
	{
		if (boost::filesystem::is_directory(iter->path()))
			continue;

#ifdef _WIN32
		if (iter->path().extension() != ".dll")
			continue;
#else //_UNIX
		if (iter->path().extension() != ".so")
			continue;
#endif

		DllHandle hInst = DLLHelper::load_library(iter->path().string().c_str());
		if (hInst == NULL)
			continue;

		FuncCreateUftStraFact creator = (FuncCreateUftStraFact)DLLHelper::get_symbol(hInst, "createStrategyFact");
		FuncDeleteUftStraFact remover = (FuncDeleteUftStraFact)DLLHelper::get_symbol(hInst, "deleteStrategyFact");
		if (creator == NULL || remover == NULL)
		{
			DLLHelper::free_library(hInst);
			continue;
		}

		IUftStrategyFact* pFact = creator();
		if (pFact == NULL)
		{
			DLLHelper::free_library(hInst);
			continue;
		}

		const char* fn = pFact->getName();
		std::string factKey = fn ? fn : "";
		// F5: 工厂名为空或同名工厂已加载时拒绝覆盖 (原 _factories[name] 直接覆盖旧 StraFactInfo 泄漏旧工厂且跳过销毁)
		if (factKey.empty() || _factories.find(factKey) != _factories.end())
		{
			WTSLogger::error("Duplicate or empty UFT strategy factory name [{}] in {}, refused", factKey, iter->path().string());
			remover(pFact);
			DLLHelper::free_library(hInst);
			continue;
		}

		std::shared_ptr<StraFactInfo> fInfoPtr(new StraFactInfo());
		fInfoPtr->_module_inst = hInst;
		fInfoPtr->_module_path = iter->path().string();
		fInfoPtr->_creator = creator;
		fInfoPtr->_remover = remover;
		fInfoPtr->_fact = pFact;
		_factories[factKey] = fInfoPtr;
		WTSLogger::info("UFT strategy factory[{}] loaded", fn);
		count++;
	}

	WTSLogger::info("{} UFT strategy factories in directory[{}] loaded", count, path);

	return true;
}

UftStrategyPtr UftStrategyMgr::createStrategy(const char* factname, const char* unitname, const char* id)
{
	if (id == NULL || *id == '\0' || factname == NULL)
	{
		WTSLogger::error("UftStrategyMgr::createStrategy rejected null/empty id or factory name");
		return UftStrategyPtr();
	}
	// F5: 同 id 拒绝覆盖 —— 原实现 _strategies[id] = ret 会把已在运行的旧实例从 map 替换掉,
	// 导致旧 wrapper 引用计数归零执行 deleteStrategy 销毁运行中的策略, 而旧 ctx 仍持裸指针 UAF!
	if (_strategies.find(id) != _strategies.end())
	{
		WTSLogger::error("Duplicate UFT strategy id [{}] refused (keep existing instance untouched)", id);
		return UftStrategyPtr();
	}

	auto it = _factories.find(factname);
	if (it == _factories.end() || !it->second || it->second->_fact == NULL)
		return UftStrategyPtr();

	StraFactInfo& fInfo = *(it->second);
	UftStrategy* raw = fInfo._fact->createStrategy(unitname, id);
	if (raw == NULL)
	{
		// F5: 工厂返回 nullptr 时返回空 shared_ptr 且不写入 _strategies (原包装成 self()==NULL 的假有效 shared_ptr 入表)
		WTSLogger::error("UFT strategy factory[{}] createStrategy({}, {}) returned NULL", factname, unitname ? unitname : "", id);
		return UftStrategyPtr();
	}

	UftStrategyPtr ret(new UftStraWrapper(raw, fInfo._fact));
	_strategies[id] = ret;
	return ret;
}

UftStrategyPtr UftStrategyMgr::createStrategy(const char* name, const char* id)
{
	if (name == NULL)
		return UftStrategyPtr();
	StringVector ay = StrUtil::split(name, ".");
	if (ay.size() < 2)
		return UftStrategyPtr();

	return createStrategy(ay[0].c_str(), ay[1].c_str(), id);
}

UftStrategyPtr UftStrategyMgr::getStrategy(const char* id)
{
	if (id == NULL)
		return UftStrategyPtr();
	auto it = _strategies.find(id);
	if (it == _strategies.end())
		return UftStrategyPtr();

	return it->second;
}

void UftStrategyMgr::clearStrategies()
{
	// _strategies 为 map<string, shared_ptr<UftStraWrapper>>, clear 触发 wrapper 析构回调各工厂 deleteStrategy;
	// 调用方保证 _factories 尚未析构/卸载 (本类析构体中调用时 _factories 成员仍未析构)
	_strategies.clear();
}

bool UftStrategyMgr::removeStrategy(const char* id)
{
	if (id == NULL)
		return false;
	auto it = _strategies.find(id);
	if (it == _strategies.end())
		return false;
	_strategies.erase(it);
	return true;
}
