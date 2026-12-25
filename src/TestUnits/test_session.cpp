#include "../Includes/WTSSessionInfo.hpp"
#include "gtest/gtest/gtest.h"

USING_NS_WTP;

TEST(test_session, test_allday)
{
	// F1 框架午夜 2400/0 缺陷已修复: 保留全部原始断言不变并验证全过, 下方追加 addTradingSection(x,0) 等价断言
	WTSSessionInfo* sInfo = WTSSessionInfo::create("ALLDAY", "ALLDAY", 0);
	sInfo->addTradingSection(0, 2400);

	EXPECT_EQ(sInfo->timeToMinutes(0), 0);
	EXPECT_EQ(sInfo->minuteToTime(0), 0);
	EXPECT_EQ(sInfo->minuteToTime(1440), 0);

	EXPECT_EQ(sInfo->getOpenTime(), 0);
	EXPECT_EQ(sInfo->getCloseTime(true), 2400);

	EXPECT_EQ(sInfo->getTradingMins(), 1440);
	EXPECT_EQ(sInfo->getTradingSeconds(), 1440*60);

	EXPECT_TRUE(sInfo->isInTradingTime(900));
	EXPECT_TRUE(sInfo->isInTradingTime(0));
	EXPECT_TRUE(sInfo->isInTradingTime(2359));

	EXPECT_TRUE(sInfo->isLastOfSection(0));
	EXPECT_TRUE(sInfo->isFirstOfSection(0));

	EXPECT_EQ(sInfo->offsetTime(0, true), 0);
	EXPECT_EQ(sInfo->offsetTime(0, false), 2400);

	sInfo->release();

	WTSSessionInfo* sMid = WTSSessionInfo::create("FN0000", "FN0000", 0);
	sMid->addTradingSection(900, 0);
	EXPECT_EQ(sMid->getCloseTime(true), 2400u);
	EXPECT_EQ(sMid->timeToMinutes(1500), 360u);
	EXPECT_EQ(sMid->minuteToTime(360), 1500u); // 09:00 + 360min = 15:00 (与上一行 timeToMinutes(1500)==360 互逆)
	EXPECT_EQ(sMid->minuteToTime(900), 0u);   // 09:00 + 900min = 24:00 -> 午夜墙钟 0
	EXPECT_EQ(sMid->timeToMinutes(0), 900u);  // 午夜 0 归一为前段 24:00 收盘点 -> 900 交易分钟
	EXPECT_TRUE(sMid->isLastOfSection(0));
	EXPECT_TRUE(sMid->isLastOfSection(2400));
	sMid->release();
}