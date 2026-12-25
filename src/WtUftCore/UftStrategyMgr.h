/*!
 * \file HftStrategyMgr.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#pragma once
#include <memory>
#include <boost/core/noncopyable.hpp>

#include "../Includes/FasterDefs.h"
#include "../Includes/UftStrategyDefs.h"

#include "../Share/DLLHelper.hpp"

class UftStraWrapper
{
public:
	UftStraWrapper(UftStrategy* stra, IUftStrategyFact* fact) :_stra(stra), _fact(fact){}
	~UftStraWrapper()
	{
		if (_stra && _fact)
		{
			_fact->deleteStrategy(_stra);
			_stra = NULL;
		}
	}

	UftStrategy* self(){ return _stra; }


private:
	UftStrategy*		_stra;
	IUftStrategyFact*	_fact;
};

typedef std::shared_ptr<UftStraWrapper>	UftStrategyPtr;

class UftStrategyMgrTestAccess;

class UftStrategyMgr : private boost::noncopyable
{
public:
	UftStrategyMgr();
	~UftStrategyMgr();

public:
	bool loadFactories(const char* path);

	UftStrategyPtr createStrategy(const char* name, const char* id);
	UftStrategyPtr createStrategy(const char* factname, const char* unitname, const char* id);

	UftStrategyPtr getStrategy(const char* id);

	// F5: 显式按正确顺序销毁所有策略实例 (在工厂仍存活时调用; 幂等), 供 Runner 停机链使用
	void clearStrategies();
	// F5: 策略初始化后续步骤 (init/trader绑定) 失败时移除已建实例, 使 wrapper 立即走 deleteStrategy 回收
	bool removeStrategy(const char* id);

private:
	typedef struct _StraFactInfo
	{
		std::string		_module_path;
		DllHandle		_module_inst;
		IUftStrategyFact*	_fact;
		FuncCreateUftStraFact	_creator;
		FuncDeleteUftStraFact	_remover;

		_StraFactInfo()
		{
			_module_inst = NULL;
			_fact = NULL;
		}

		~_StraFactInfo()
		{
			// F5: _remover 判空; 模块句柄不在此 dlclose (防外部仍持有 wrapper shared_ptr 时卸载 .so 后回调 UAF, 进程退出由 OS 回收)
			if (_fact && _remover)
				_remover(_fact);
			_fact = NULL;
		}
	} StraFactInfo;
	// F5: 存 shared_ptr 而非裸值 StraFactInfo —— 原 map value 直接存带析构器但按值浅拷贝的结构,
	// unordered_dense 桶 vector 扩容重排时复制/移动 StraFactInfo 会逐个析构旧副本对同一 _fact 重复调用 _remover(double-free)!
	typedef wt_hashmap<std::string, std::shared_ptr<StraFactInfo>> StraFactMap;

	StraFactMap	_factories;

	typedef wt_hashmap<std::string, UftStrategyPtr> StrategyMap;
	StrategyMap	_strategies;

	friend class ::UftStrategyMgrTestAccess;
};

