#include "../ProbeCheckOnly.h"

#include <cassert>
#include <iostream>

using namespace wt_probe;

namespace
{
void test_check_only_blocks_all_mutating_verbs()
{
	ProbeCheckOnlyGuard guard(ProbeMode::CheckOnly);
	for (int i = 0; i < static_cast<int>(MutatingVerb::Count); ++i)
	{
		const auto verb = static_cast<MutatingVerb>(i);
		assert(!guard.Check(verb));
	}
	assert(guard.blockedAttempts() == static_cast<uint64_t>(MutatingVerb::Count));
	std::cout << "  PASS test_check_only_blocks_all_mutating_verbs" << std::endl;
}

void test_active_probe_allows_mutating_verbs()
{
	ProbeCheckOnlyGuard guard(ProbeMode::ActiveProbe);
	for (int i = 0; i < static_cast<int>(MutatingVerb::Count); ++i)
	{
		const auto verb = static_cast<MutatingVerb>(i);
		assert(guard.Check(verb));
	}
	assert(guard.blockedAttempts() == 0);
	std::cout << "  PASS test_active_probe_allows_mutating_verbs" << std::endl;
}

void test_report_explicitly_marks_unverified_quote_permission()
{
	CheckOnlyReport r;
	r.gateway = "CTP";
	r.loginOk = true;
	r.tradeDate = "20261221";
	r.instrument = "cu2701C70000";
	r.exchange = "SHFE";
	r.instrumentFound = true;
	r.listenSec = 10;
	r.tdForQuoteRspCount = 0;
	r.mutatingRequestsSent = 0;

	const std::string txt = FormatCheckOnlyReport(r);
	assert(txt.find("mutating_requests_sent      : 0") != std::string::npos);
	assert(txt.find("session_write_requests      : none") != std::string::npos);
	assert(txt.find("quote_permission_verified   : NO") != std::string::npos);
	assert(txt.find("td_for_quote_rsp_count      : 0") != std::string::npos);
	r.settlementConfirmSent = true;
	assert(FormatCheckOnlyReport(r).find("ReqSettlementInfoConfirm(1)") != std::string::npos);
	std::cout << "  PASS test_report_explicitly_marks_unverified_quote_permission" << std::endl;
}

void test_esunny_mappings_and_bounded_fields()
{
	assert(TradeRightName('0') == "0(normal)");
	assert(TradeRightName('1') == "1(no-trade)");
	assert(TradeRightName('2') == "2(close-only)");
	assert(std::string(MapEsunnyExchangeId('F')) == "GFEX");
	assert(std::string(MapEsunnyExchangeId('G')) == "SGE");
	assert(std::string(MapEsunnyExchangeId('S')) == "SHFE");
	assert(std::string(MapEsunnyExchangeId('?')) == "UNKNOWN");

	char full[4] = { 'A', 'B', 'C', 'D' };	// 满长无 NUL
	assert(SdkText(full, sizeof(full)) == "ABCD");
	char dst[4] = { 0 };
	CopyField(dst, std::string(64, 'X'));
	assert(std::string(dst) == "XXX");
	std::cout << "  PASS test_esunny_mappings_and_bounded_fields" << std::endl;
}
}

int main()
{
	std::cout << "ProbeCheckOnly tests:" << std::endl;
	test_check_only_blocks_all_mutating_verbs();
	test_active_probe_allows_mutating_verbs();
	test_report_explicitly_marks_unverified_quote_permission();
	test_esunny_mappings_and_bounded_fields();
	std::cout << "All ProbeCheckOnly tests passed" << std::endl;
	return 0;
}
