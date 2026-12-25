#pragma once

// Shared POD layout between the mock lib (mockdstar.so) and the test binary.
// Accessed only through dlsym-resolved C functions so the test executable never
// links against the mock DSO at build time (it is dlopen'd by TraderEsunny::init).
extern "C"
{
	struct MockDstarStats
	{
		int cpuId;
		int logCpuId;
		int runMode;
		int seqCounter;
		int cpuSeq;
		int runModeSeq;
		int firstInitSeq;
		int initCalls;
		int reqQryFundCount;
		int orderDeleteCount;
		unsigned long long lastDeleteOrderId;
		int offerInsertNewCount;
		int orderInsertCount;
		int qryFundRet;
		int orderDeleteRet;
		int offerInsertRet;
		int initRet;
		int createdCount;
		int destroyedCount;
	};

	MockDstarStats* MockGetStats();
	void MockResetStats();
}
