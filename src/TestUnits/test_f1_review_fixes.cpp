/*!
 * \file test_f1_review_fixes.cpp
 * \project WonderTrader
 *
 * \brief F1–F5 全面复核发现的 F1 基础层问题闭环回归测试 (2026-12-24)
 * 覆盖:
 *  - WTSSessionInfo 午夜 0/2400 在全天段/跨午夜多段/纯收盘段/带偏移 session 下的口径一致性 (不破坏 test_allday 原契约);
 *  - WTSDataFactory 在午夜 00:00 tick 下无 uint32 下溢与 secMins 越界读, 非交易时段 timeToSeconds INVALID 不生成回绕 bar;
 *  - SignalHook 致命信号恢复默认并重投后真实以 WIFSIGNALED 信号死亡 (可产 core, 非 _exit(139) 普通退出),
 *    无 g_exitHandler 的优雅信号不再 _exit(0) 伪装成功, 有 g_exitHandler 时保留原回调契约;
 *  - WTSVariant::asBoolean 拒绝 NaN/Inf, create(double) 对 DBL_MAX 不再栈溢出;
 *  - CodeHelper::extractStdCode(nullptr) 不崩且 stdCommID 限长不破坏相邻成员;
 *  - WTSTradeDef / WTSTickData 各 setter/create 限长与默认枚举/字段初始化。
 */
#include "gtest/gtest/gtest.h"

#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSDataDef.hpp"
#include "../Share/CodeHelper.hpp"
#include "../WTSUtils/SignalHook.hpp"
#include "../WTSTools/WTSDataFactory.h"

#include <limits>
#include <string>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

USING_NS_WTP;

namespace
{
	class ExposedDataFactory : public WTSDataFactory
	{
	public:
		using WTSDataFactory::updateMin1Data;
		using WTSDataFactory::updateMin5Data;
		using WTSDataFactory::updateSecData;
	};

	WTSTickData* makeTickAt(uint32_t date, uint32_t hhmm, uint32_t secsMs, double price)
	{
		WTSTickData* t = WTSTickData::create("TEST");
		if (!t) return nullptr;
		WTSTickStruct& ts = t->getTickStruct();
		ts.action_date = date;
		ts.trading_date = date;
		ts.action_time = hhmm * 100000u + secsMs;
		ts.price = price;
		ts.open = price;
		ts.high = price;
		ts.low = price;
		ts.volume = 1;
		return t;
	}
}

TEST(ReviewF1Session, MidnightSemanticsConsistentAcrossShapes)
{
	// 1) 全天段 (0, 2400): 保留 test_allday 原契约 (timeToMinutes(0)=0 且 isLastOfSection(0)=true), 同时严格交易时间不误杀 00:00
	WTSSessionInfo* allDay = WTSSessionInfo::create("ALLDAY", "ALLDAY", 0);
	allDay->addTradingSection(0, 2400);
	EXPECT_EQ(allDay->timeToMinutes(0), 0u);
	EXPECT_TRUE(allDay->isLastOfSection(0));
	EXPECT_TRUE(allDay->isFirstOfSection(0));
	EXPECT_TRUE(allDay->isInTradingTime(0, false));
	EXPECT_TRUE(allDay->isInTradingTime(0, true)); // 0 同时是段首开盘, 严格判断不应当作收盘拒绝
	EXPECT_EQ(allDay->timeToSeconds(0), 0u);
	allDay->release();

	// 2) 跨午夜拆两段 [(0,230),(2100,2400)]: 00:00 属于第二段 (0,230) 的真实开盘而非前段收盘
	WTSSessionInfo* splitSec = WTSSessionInfo::create("SPLIT", "SPLIT", 0);
	splitSec->addTradingSection(0, 230);
	splitSec->addTradingSection(2100, 2400);
	EXPECT_EQ(splitSec->timeToMinutes(0), 0u);
	EXPECT_TRUE(splitSec->isInTradingTime(0, true));
	splitSec->release();

	// 3) 纯夜盘到 24:00 收盘 (2100,2400) (内部 second_raw=2400): 0 无段首开盘, 非严格视为收盘点有效, 严格排除
	WTSSessionInfo* night = WTSSessionInfo::create("NIGHT24", "NIGHT24", 0);
	night->addTradingSection(2100, 2400);
	EXPECT_EQ(night->timeToMinutes(0), 180u);
	EXPECT_TRUE(night->isLastOfSection(0));
	EXPECT_FALSE(night->isFirstOfSection(0));
	EXPECT_FALSE(night->isInTradingTime(0, true));
	EXPECT_TRUE(night->isInTradingTime(0, false));
	EXPECT_NE(night->timeToSeconds(0), INVALID_UINT32);
	EXPECT_EQ(night->timeToSeconds(0), night->timeToSeconds(235959));
	night->release();

	// 4) (900, 0) 段: addTradingSection 右对齐使内部 second=2400, timeToMinutes 与 timeToSeconds 对午夜 0 一致有效
	WTSSessionInfo* toZero = WTSSessionInfo::create("TOZERO", "TOZERO", 0);
	toZero->addTradingSection(900, 0);
	EXPECT_EQ(toZero->timeToMinutes(0), 900u);
	EXPECT_NE(toZero->timeToSeconds(0), INVALID_UINT32);
	EXPECT_NE(toZero->timeToSeconds(90000), INVALID_UINT32); // 09:00:00 段首秒
	toZero->release();

	// 5) 带偏移 session (offset=60) 偏移轴回绕出 offTime=0 不得被误当午夜 24:00 收盘改成 2400 (原 bug 返回 840)
	WTSSessionInfo* offSess = WTSSessionInfo::create("OFF60", "OFF60", 60);
	offSess->addTradingSection(900, 2300);
	EXPECT_EQ(offSess->timeToMinutes(2300, false), INVALID_UINT32);
	EXPECT_NE(offSess->timeToMinutes(2300, false), 840u);
	offSess->release();
}

TEST(ReviewF1Session, DataFactoryMidnightAndInvalidSecondSafe)
{
	ExposedDataFactory df;

	// (0,2400) 全天段在 00:00 (uMinute=0) 且 isLastOfSection(0)=true 时: uMinute-- 受 >0 保护不下溢为 0xffffffff, secMins 不越界
	for (int alignSec = 0; alignSec < 2; ++alignSec)
	{
		WTSSessionInfo* s = WTSSessionInfo::create("ALLDAY", "ALLDAY", 0);
		s->addTradingSection(0, 2400);
		WTSKlineData* kd = WTSKlineData::create("TEST", 0);
		kd->setPeriod(KP_Minute1, 1);
		WTSTickData* tick = makeTickAt(20261224, 0, 50000, 100.0);
		WTSBarStruct* bar = df.updateMin1Data(s, kd, tick, alignSec != 0);
		ASSERT_NE(bar, nullptr);
		EXPECT_LT(bar->time, (uint64_t)20270101000000ULL); // 未回绕产生荒谬时间戳
		tick->release();
		kd->release();

		kd = WTSKlineData::create("TEST", 0);
		kd->setPeriod(KP_Minute5, 1);
		tick = makeTickAt(20261224, 0, 50000, 100.0);
		bar = df.updateMin5Data(s, kd, tick, alignSec != 0);
		EXPECT_NE(bar, nullptr); // updateMin5Data 内 secIdx==0 的 uMinute-=5 同样防下溢
		tick->release();
		kd->release();
		s->release();
	}

	// 非交易时段 tick 的 updateSecData: timeToSeconds 返回 INVALID_UINT32, 原未判空直接 (curSeconds/seconds) 回绕成 0 生成开盘错时 bar
	WTSSessionInfo* night = WTSSessionInfo::create("NIGHT", "NIGHT", 0);
	night->addTradingSection(2100, 2300);
	WTSKlineData* kd = WTSKlineData::create("TEST", 0);
	kd->setPeriod(KP_Tick, 5);
	WTSTickData* outTick = makeTickAt(20261224, 900, 0, 100.0); // 09:00 不在 21:00-23:00 内
	EXPECT_EQ(night->timeToSeconds(90000), INVALID_UINT32);
	EXPECT_EQ(df.updateSecData(night, kd, outTick), nullptr);
	outTick->release();
	kd->release();
	night->release();
}

TEST(ReviewF1SignalHook, FatalSignalDiesBySignalAndCanCoreDump)
{
	// 子进程 1: 安装 hook 后 raise(SIGABRT) -> 必须以 WIFSIGNALED + WTERMSIG==SIGABRT 终止 (修复前 raise 被屏蔽挂起后 _exit(134), WIFEXITED 为真且不产 core!)
	pid_t pid1 = fork();
	ASSERT_NE(pid1, -1);
	if (pid1 == 0)
	{
		alarm(10);
		install_signal_hooks([](const char*) {}, nullptr);
		raise(SIGABRT);
		_exit(99); // 不可达兜底
	}
	int st1 = 0;
	ASSERT_EQ(waitpid(pid1, &st1, 0), pid1);
	EXPECT_TRUE(WIFSIGNALED(st1)) << "child should die by signal, not _exit (status=" << st1 << ")";
	EXPECT_EQ(WTERMSIG(st1), SIGABRT);

	// 子进程 2: 未设置 g_exitHandler 时收到 SIGTERM -> 不得 _exit(0) 伪装成功, 应保持信号终止语义
	pid_t pid2 = fork();
	ASSERT_NE(pid2, -1);
	if (pid2 == 0)
	{
		alarm(10);
		install_signal_hooks([](const char*) {}, nullptr);
		raise(SIGTERM);
		_exit(99);
	}
	int st2 = 0;
	ASSERT_EQ(waitpid(pid2, &st2, 0), pid2);
	EXPECT_TRUE(WIFSIGNALED(st2)) << "SIGTERM without exitHandler must not _exit(0) (status=" << st2 << ")";
	EXPECT_EQ(WTERMSIG(st2), SIGTERM);

	// 子进程 3: 设置了 g_exitHandler 时 SIGINT -> 保留原优雅停机回调契约 (子进程干净 _exit(0))
	pid_t pid3 = fork();
	ASSERT_NE(pid3, -1);
	if (pid3 == 0)
	{
		alarm(10);
		install_signal_hooks([](const char*) {}, [](int s) {
			_exit(s == SIGINT ? 0 : 3);
		});
		raise(SIGINT);
		_exit(99);
	}
	int st3 = 0;
	ASSERT_EQ(waitpid(pid3, &st3, 0), pid3);
	EXPECT_TRUE(WIFEXITED(st3));
	EXPECT_EQ(WEXITSTATUS(st3), 0);

	// 子进程 4: SIGHUP 保持忽略不被运维 HUP 误杀 (基线契约)
	pid_t pid4 = fork();
	ASSERT_NE(pid4, -1);
	if (pid4 == 0)
	{
		alarm(10);
		install_signal_hooks([](const char*) {}, nullptr);
		raise(SIGHUP);
		_exit(0); // 能走到这里说明 SIGHUP 被忽略
	}
	int st4 = 0;
	ASSERT_EQ(waitpid(pid4, &st4, 0), pid4);
	EXPECT_TRUE(WIFEXITED(st4));
	EXPECT_EQ(WEXITSTATUS(st4), 0);
}

TEST(ReviewF1Variant, NaNInfRejectedAndHugeDoubleNoStackOverflow)
{
	const char* falses[] = { "nan", "-nan", "NaN", "inf", "-inf", "infinity", "0", "0.0", "false", "off", "" };
	for (const char* s : falses)
	{
		WTSVariant* obj = WTSVariant::createObject();
		obj->append("k", s);
		WTSVariant* v = obj->get("k");
		ASSERT_NE(v, nullptr);
		EXPECT_FALSE(v->asBoolean()) << "value should be false: " << s;
		obj->release();
	}
	const char* trues[] = { "true", "yes", "on", "1", "2.5", "-3" };
	for (const char* s : trues)
	{
		WTSVariant* obj = WTSVariant::createObject();
		obj->append("k", s);
		WTSVariant* v = obj->get("k");
		ASSERT_NE(v, nullptr);
		EXPECT_TRUE(v->asBoolean()) << "value should be true: " << s;
		obj->release();
	}

	WTSVariant* objNan = WTSVariant::createObject();
	objNan->append("d", std::numeric_limits<double>::quiet_NaN()); // create(double) 内部生成 "nan" 字符串
	EXPECT_FALSE(objNan->get("d")->asBoolean());
	objNan->release();

	// DBL_MAX %.10f 展开超 320 字符, 原 create(double) sprintf 写 32B 栈数组必溢出 (ASan 下直接报错)
	WTSVariant* objMax = WTSVariant::createObject();
	objMax->append("d", std::numeric_limits<double>::max());
	const char* maxStr = objMax->get("d") ? objMax->get("d")->asCString() : nullptr;
	EXPECT_NE(maxStr, nullptr);
	if (maxStr)
		EXPECT_GT(strlen(maxStr), 250u);
	objMax->release();

	WTSVariant* obj = WTSVariant::createObject();
	EXPECT_FALSE(obj->asBoolean()); // 不把容器指针误当 string*
	obj->release();
}

TEST(ReviewF1CodeAndTradeDef, NullSafetyBoundsAndDefaultEnums)
{
	// extractStdCode(nullptr) 原在 isStdChnFutOptCode 里解引用 stdCode[0] 必崩
	CodeHelper::CodeInfo cNull = CodeHelper::extractStdCode(nullptr, nullptr);
	EXPECT_STREQ(cNull._code, "");
	EXPECT_STREQ(cNull._exchg, "");
	CodeHelper::CodeInfo cEmpty = CodeHelper::extractStdCode("", nullptr);
	EXPECT_STREQ(cEmpty._code, "");
	CodeHelper::CodeInfo cCzce = CodeHelper::extractStdCode("CZCE.CF.2105", nullptr);
	EXPECT_STREQ(cCzce._exchg, "CZCE");
	EXPECT_STREQ(cCzce._code, "CF105"); // CZCE 4位月转 native 3位月

	// stdCommID 限长: _exchg/_product 各 31 字符拼接超 _fullpid[32], 不得越界覆盖紧邻 _exright
	CodeHelper::CodeInfo ci;
	wt_strncpy_s(ci._exchg, sizeof(ci._exchg), "ABCDEFGHIJKLMNOPQRSTUVWXYZ12345");
	wt_strncpy_s(ci._product, sizeof(ci._product), "abcdefghijklmnopqrstuvwxyz12345");
	ci._exright = 7;
	const char* pidStr = ci.stdCommID();
	EXPECT_NE(pidStr, nullptr);
	EXPECT_LT(strlen(pidStr), sizeof(ci._fullpid));
	EXPECT_EQ(ci._exright, (uint8_t)7); // 相邻成员未被 NUL 或溢出字节污染

	// WTSEntrustAction 限长与 null 安全
	std::string longStr(200, 'X');
	WTSEntrustAction* act = WTSEntrustAction::create(longStr.c_str(), longStr.c_str());
	ASSERT_NE(act, nullptr);
	EXPECT_LE(strlen(act->getCode()), (size_t)MAX_INSTRUMENT_LENGTH - 1);
	EXPECT_LT(strlen(act->getExchg()), (size_t)MAX_EXCHANGE_LENGTH);
	act->setEntrustID(longStr.c_str());
	EXPECT_LE(strlen(act->getEntrustID()), (size_t)63);
	act->setOrderID(nullptr);
	EXPECT_STREQ(act->getOrderID(), "");
	act->release();

	// WTSOrderInfo 默认字段初始化 (池复用也不残留脏 code / 未初始化枚举)
	WTSOrderInfo* ord = WTSOrderInfo::create();
	ASSERT_NE(ord, nullptr);
	EXPECT_STREQ(ord->getCode(), "");
	EXPECT_STREQ(ord->getExchg(), "");
	EXPECT_EQ(ord->getDirection(), WDT_LONG);
	EXPECT_EQ(ord->getOffsetType(), WOT_OPEN);
	EXPECT_EQ(ord->getPriceType(), WPT_ANYPRICE);
	EXPECT_EQ(ord->getOrderFlag(), WOF_NOR);
	EXPECT_EQ(ord->getContractInfo(), nullptr);
	ord->setCode(longStr.c_str(), 150); // 显式 len 大于字段容量也必须被夹紧到容量-1 并写 NUL
	EXPECT_LE(strlen(ord->getCode()), (size_t)MAX_INSTRUMENT_LENGTH - 1);
	ord->setEntrustID(longStr.c_str());
	EXPECT_LE(strlen(ord->getEntrustID()), (size_t)63);
	ord->release();

	WTSTradeInfo* trd = WTSTradeInfo::create(longStr.c_str(), "SHFE");
	ASSERT_NE(trd, nullptr);
	EXPECT_EQ(trd->getDirection(), WDT_LONG);
	EXPECT_EQ(trd->getOffsetType(), WOT_OPEN);
	trd->setTradeID(longStr.c_str());
	EXPECT_LE(strlen(trd->getTradeID()), (size_t)63);
	trd->setRefOrder(longStr.c_str());
	EXPECT_LE(strlen(trd->getRefOrder()), (size_t)63);
	trd->release();

	std::string longCur(50, 'C');
	WTSPositionItem* pos = WTSPositionItem::create("rb2505", longCur.c_str(), "SHFE");
	ASSERT_NE(pos, nullptr);
	EXPECT_LE(strlen(pos->getCurrency()), (size_t)7); // m_strCurrency[8]
	pos->release();

	// WTSTickData::setCode 限长与 null 安全 (原 len 大于 32 直接 memcpy 越界写)
	WTSTickData* tk = WTSTickData::create("rb2505");
	ASSERT_NE(tk, nullptr);
	tk->setCode(longStr.c_str(), 150);
	EXPECT_LE(strlen(tk->code()), (size_t)MAX_INSTRUMENT_LENGTH - 1);
	tk->setCode(nullptr);
	EXPECT_STREQ(tk->code(), "");
	tk->release();
}
