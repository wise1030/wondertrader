#include "../ParserEsunny.h"

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

namespace
{
class MockParserSpi : public IParserSpi
{
public:
	int closeEvents = 0;
	std::vector<std::string> logs;

	void handleSymbolList(const WTSArray*) override {}
	void handleQuote(WTSTickData*, uint32_t) override {}
	void handleParserLog(WTSLogLevel, const char* message) override
	{
		logs.emplace_back(message ? message : "");
	}
	IBaseDataMgr* getBaseDataMgr() override { return nullptr; }
	void handleEvent(WTSParserEvent e, int32_t) override
	{
		if (e == WPE_Close)
			++closeEvents;
	}
};

void test_split_contract_code()
{
	std::string prod, month;
	assert(ParserEsunny::splitContractCode("a2701", prod, month));
	assert(prod == "a" && month == "2701");

	assert(ParserEsunny::splitContractCode("m2705", prod, month));
	assert(prod == "m" && month == "2705");

	assert(ParserEsunny::splitContractCode("ec2701", prod, month));
	assert(prod == "ec" && month == "2701");

	assert(ParserEsunny::splitContractCode("MA701", prod, month));
	assert(prod == "MA" && month == "701");

	assert(!ParserEsunny::splitContractCode("2701", prod, month));
	assert(!ParserEsunny::splitContractCode("", prod, month));
	assert(!ParserEsunny::splitContractCode("MA", prod, month));
	std::cout << "  PASS test_split_contract_code" << std::endl;
}

void test_disconnect_before_ready_does_not_spam_close_event()
{
	ParserEsunny parser;
	MockParserSpi spi;
	parser.registerSpi(&spi);

	assert(!parser.isConnected());
	// Simulate auto-relogin failures outside trading hours before OnApiReady.
	for (int i = 0; i < 50; ++i)
		parser.OnDisconnect(-1);

	// Never became ready -> must NOT emit WPE_Close; repeated failures throttled to 1 log.
	assert(spi.closeEvents == 0);
	assert(spi.logs.size() == 1);
	assert(!parser.isConnected());

	// Once ready, a real disconnect flips isConnected() and emits WPE_Close once.
	parser.OnApiReady();
	assert(parser.isConnected());
	parser.OnDisconnect(-1);
	assert(!parser.isConnected());
	assert(spi.closeEvents == 1);

	parser.disconnect();
	assert(!parser.isConnected());
	std::cout << "  PASS test_disconnect_before_ready_does_not_spam_close_event" << std::endl;
}
}

int main()
{
	std::cout << "ParserEsunny tests:" << std::endl;
	test_split_contract_code();
	test_disconnect_before_ready_does_not_spam_close_event();
	std::cout << "All ParserEsunny tests passed" << std::endl;
	return 0;
}
