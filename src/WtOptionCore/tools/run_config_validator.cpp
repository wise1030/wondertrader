/*!
 * \file run_config_validator.cpp
 * \brief Standalone ConfigValidator runner — remediation checklist T0.3 / T1.10.
 *
 * Loads a YAML params file, runs the three startup validators
 * (validateStructure / validate / validateSignals) and prints every issue to
 * stdout via a console sink. Used to capture the "before" validator output on
 * production params (evidence fixture) and later the golden after-fix output.
 *
 * Explicitly initializes WTSLogger with level=warn: WTSLogger::m_logLevel
 * defaults to LL_NONE, which would silently swallow ALL validator warnings
 * (the exact "告警不可见" defect tracked in checklist T1.1).
 */
#include "config/ConfigValidator.h"
#include "config/ComponentSchemas.h"

#include <cstdio>

#include "WTSCfgLoader.h"
#include "WTSLogger.h"

USING_NS_WTP;

int main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <params.yaml>\n", argv[0]);
		return 2;
	}

	// Console sink, level=warn. Without this, m_logLevel==LL_NONE and every
	// ConfigValidator warning is dropped on the floor (see T1.1).
	WTSLogger::init(
		"{\"root\":{\"async\":false,\"level\":\"warn\","
		"\"sinks\":[{\"type\":\"console_sink\",\"pattern\":\"%v\"}]}}",
		false);

	WTSVariant* root = WTSCfgLoader::load_from_file(argv[1]);
	if (root == NULL) {
		fprintf(stderr, "ERROR: failed to load '%s'\n", argv[1]);
		return 2;
	}

	wt_option::ValidationResult res;
	res.merge(wt_option::ConfigValidator::validateStructure(root));
	res.merge(wt_option::ConfigValidator::validate(root));
	res.merge(wt_option::ConfigValidator::validateSignals(root));
	res.merge(wt_option::ConfigValidator::validateScanners(root));

	// Structured summary (T1.1): issues were already printed by the validator's
	// console sink; counts come from the structured result, not log parsing.
	fprintf(stderr, "[CONFIG-VALIDATION] %s\n", res.summaryLine().c_str());

	WTSLogger::stop();
	root->release();
	return res.ok() ? 0 : 1;
}
