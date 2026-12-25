/*!
 * \file ActionPolicyMgr.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "ActionPolicyMgr.h"

#include "../Share/StdUtils.hpp"
#include "../WTSTools/WTSLogger.h"

#include "../Includes/WTSVariant.hpp"
#include "../WTSUtils/WTSCfgLoader.h"

USING_NS_WTP;

ActionPolicyMgr::ActionPolicyMgr()
{
}


ActionPolicyMgr::~ActionPolicyMgr()
{
}

bool ActionPolicyMgr::init(const char* filename)
{
	if (filename == NULL)
		return false;
	WTSVariant* cfg = WTSCfgLoader::load_from_file(filename);
	if (cfg == NULL || !cfg->isObject())
	{
		if (cfg) cfg->release();
		return false;
	}

	// 复核加固: 重复 init 先清空旧规则与映射, 防重复追加规则叠加
	_rules.clear();
	_comm_rule_map.clear();

	auto keys = cfg->memberNames();
	for (auto it = keys.begin(); it != keys.end(); it++)
	{
		const char* gpName = (*it).c_str();
		WTSVariant*	vGpItem = cfg->get(gpName);
		if (vGpItem == NULL)
			continue;
		ActionRuleGroup& gp = _rules[gpName];

		WTSVariant* vOrds = vGpItem->get("order");
		if(vOrds != NULL && vOrds->isArray())
		{
			for (uint32_t i = 0; i < vOrds->size(); i++)
			{
				WTSVariant* vObj = vOrds->get(i);
				if (vObj == NULL || !vObj->isObject())
					continue;
				ActionRule aRule; aRule._atype = AT_Open; aRule._limit = 0; aRule._limit_s = 0; aRule._limit_l = 0; aRule._pure = false;
				const char* action = vObj->getCString("action");
				if (action == NULL)
					continue;
				uint32_t uLimit = vObj->getUInt32("limit");
				uint32_t uLimitS = vObj->getUInt32("limit_s");
				uint32_t uLimitL = vObj->getUInt32("limit_l");
				if (wt_stricmp(action, "open") == 0)
					aRule._atype = AT_Open;
				else if (wt_stricmp(action, "close") == 0)
					aRule._atype = AT_Close;
				else if (wt_stricmp(action, "closetoday") == 0)
					aRule._atype = AT_CloseToday;
				else if (wt_stricmp(action, "closeyestoday") == 0)
					aRule._atype = AT_CloseYestoday;
				else 
				{
					WTSLogger::error("Loading action policy failed: unrecognized type {}", action);
					continue;
				}

				aRule._limit = uLimit;
				aRule._limit_s = uLimitS;
				aRule._limit_l = uLimitL;
				aRule._pure = vObj->getBoolean("pure");
				gp.emplace_back(aRule);
			}
		}

		WTSVariant* filters = vGpItem->get("filters");
		if(filters!=NULL && filters->isArray() && filters->size()>0)
		{
			for (uint32_t i = 0; i < filters->size(); i++)
			{
				WTSVariant* fItem = filters->get(i);
				if (fItem == NULL)
					continue;
				const char* commid = fItem->asCString();
				if (commid == NULL || commid[0] == '\0')
					continue;
				_comm_rule_map[commid] = gpName;
			}
		}
	}

	cfg->release();
	return true;
}

const ActionRuleGroup& ActionPolicyMgr::getActionRules(const char* pid)
{
	std::string gpName = "default";

	{//先找到品种对应的规则组名称
		if (pid != NULL)
		{
			auto it = _comm_rule_map.find(pid);
			if (it != _comm_rule_map.end())
				gpName = it->second;
		}
	}

	{
		auto it = _rules.find(gpName);
		if (it == _rules.end())
		{
			it = _rules.find("default");
			WTSLogger::error("Action policy group {} not exists, changed to default group", gpName.c_str());
		}

		// F2: 原 assert(it != end()) 在 Release -DNDEBUG 下被抹掉, default 组也缺失时 return it->second 解引用 end() 野迭代器 (实测返回 0x20 崩溃);
		// 现显式判空并返回进程级只读空规则组兜底 (保守不交易, 绝不返回悬垂引用)
		if (it == _rules.end())
		{
			WTSLogger::error("Action policy default group missing as well, fallback to empty rule group (no trade)");
			static const ActionRuleGroup s_empty_fallback_group;
			return s_empty_fallback_group;
		}
		return it->second;
	}
}
