# WtOptionCore - Option Market Making
# Stage 4: Full migration with Scanners

cmake_minimum_required(VERSION 3.5)
project(WtOptionCore)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(OPTION_CORE_SOURCES
    # Skeleton
    HftOptionStrategy.cpp
    HftOptionStraFact.cpp
    AbiVersion.cpp
    core/OptionAsyncEventProcessor.cpp
    core/OptionScanCoordinator.cpp
    trading/OptionHedgeCoordinator.cpp
    config/OptionConfigLoader.cpp
    data/OptionExpiryLifecycle.cpp
    core/OptionCommandHandlers.cpp
    config/ParamRegistry.cpp
    trading/IHedgeExecuteUnit.cpp

    # Greeks & Black pricing math
    data/OptionGreeks.cpp
    pricing/BlackCalc.cpp
    data/StrikeData.cpp
    pricing/BlackImpliedCalculator.cpp

    # Data
    data/ExpiryData.cpp
    data/OptionData.cpp
    data/OptionRiskData.cpp
    data/OptionExpiryGreeks.cpp
    data/OptionGrid.cpp
    trading/OptionTradingGrid.cpp

    # Pricing
    pricing/OptionPricer2.cpp
    pricing/CompositeOptionPricer.cpp
    config/PricerConfigLoader.cpp
    config/OqmConfigLoader.cpp
    core/StrategyComposer.cpp
    Scanners/ScannerConfigLoader.cpp
    pricing/GammaScalpOptionPricer.cpp

    # Vol curves (GSL replaced by WLS3)
    vol/LinearVolCurve.cpp
    vol/GvvVolCurve.cpp
    pricing/PeriodicCurveFitter.cpp
    vol/PowerVolCurve.cpp

    # Strike finders / grids (data)
    data/StrikeFinders.cpp

    # Risk + Trading data
    risk/OptionRisk.cpp
    pricing/StressAnalyzer.cpp
    data/OptionTradingData.cpp
    data/UnderlyingTradingData.cpp

    # PnL (risk accounting)
    risk/PnlTracker.cpp

    # Quote statistics
    quote/QuoteStatistics.cpp

    # B7: Attribute publishing for monitoring
    quote/AttributePublisher.cpp

    # P1 UI bridge (JSON Lines over loopback TCP; design 2026-11-16 v2.1)
    ui/UiBridge.cpp
    ui/UiSnapshotBuilder.cpp

    # B9: Expiration simulator
    pricing/ExpirationSimulator.cpp

    # B10: Option value writer
    data/OptionValueWriter.cpp

    # Execution scheduling
    trading/ControllableTradingGrid.cpp
    quote/OptionQuoteManager.cpp
    core/check_markets.cpp

    # Scanners
    Scanners/MMScanner.cpp
    Scanners/ButterflyScanner.cpp
    Scanners/VolSpreadScanner.cpp
    Scanners/OpenScanner.cpp
    Scanners/StrikeSpreadScanner.cpp
    Scanners/SyntheticFutureScanner.cpp
    Scanners/GarchScanner.cpp
    Scanners/LowBidsScanner.cpp
    Scanners/SimplexScanner.cpp

    # Scanner base (IScanModule implementation + ScannerFactory)
    Scanners/IScanModule.cpp

    # Combo order execution (multi-leg scanner orders)
    trading/ComboOrders.cpp
    trading/OptionOrder.cpp
    trading/BaseOrder.cpp

    # Signals
    Signals/SignalFactory.cpp
    Signals/AlphaSignals.cpp
    Signals/DirectionPredictor.cpp
    Signals/LinearComboDirectionPredictor.cpp
    Signals/LinearModelDirectionPredictor.cpp
    Signals/RiskSignals.cpp

    # Enhancement modules (borrowed from quantbox)
    risk/RiskFilterChain.cpp
    risk/PositionOffsetMgr.cpp
    risk/PositionGuard.cpp
    risk/FillPriceChecker.cpp
    risk/RiskLimitsEx.cpp
)

set(OPTION_CORE_HEADERS
    HftOptionStrategy.h
    WtOptionCoreVersion.h
    core/OptionScanCoordinator.h
    trading/OptionHedgeCoordinator.h
    data/OptionExpiryLifecycle.h
    core/OptionCommandHandlers.h
    pricing/OptionPricerMode.h
    core/OptionAsyncEventProcessor.h
    core/OptionTimeService.h
    config/OptionConfigLoader.h
    quote/LatencyHistogram.h
    core/SingleFlightTaskRunner.h
    pricing/AsyncVolFitter.h
    pricing/AsyncStress.h
    trading/OrderGateway.h
    trading/PositionBook.h
    optioncoretypes.h
    data/OptionGreeks.h
    pricing/BlackCalc.h
    pricing/BlackImpliedCalculator.h
    data/OptionValues.h
    data/StrikeData.h
    vol/WLS3.h
    data/ExpiryData.h
    data/OptionData.h
    data/OptionRiskData.h
    data/OptionRiskDataListener.h
    data/OptionExpiryGreeks.h
    data/OptionGrid.h
    trading/OptionTradingGrid.h
    quote/OptionQuoteManager.h
    quote/OptionRfqLedger.h
    data/IOptionGrid.h
    data/IOptionGridListener.h
    pricing/IOptionPricer.h
    pricing/OptionPricer2.h
    vol/IVolCurve.h
    vol/LinearVolCurve.h
    vol/GvvVolCurve.h
    pricing/PeriodicCurveFitter.h
    vol/PowerVolCurve.h
    data/IStrikeFinder.h
    data/CffexIOStrikeFinder.h
    data/DceMOStrikeFinder.h
    risk/OptionRisk.h
    pricing/StressAnalyzer.h
    data/OptionTradingData.h
    data/InstrumentTradingDataBase.h
    data/UnderlyingTradingData.h
    data/ExpiryTradingData.h
    risk/PnlTracker.h
    quote/QuoteStatistics.h
    data/OptionList.h
    pricing/CompositeOptionPricer.h
    pricing/GammaScalpOptionPricer.h
    trading/ControllableTradingGrid.h
    core/check_markets.h
    Scanners/IScanModule.h
    Scanners/EdgeScannerBase.h
    trading/ComboOrders.h
    Scanners/MMScanner.h
    Scanners/ButterflyScanner.h
    Scanners/VolSpreadScanner.h
    Scanners/OpenScanner.h
    Scanners/StrikeSpreadScanner.h
    Scanners/SyntheticFutureScanner.h
    Scanners/GarchScanner.h
    Scanners/LowBidsScanner.h
    Scanners/SimplexScanner.h

    # Signal framework
    Signals/ISignal.h
    Signals/SignalFactory.h
    Signals/AlphaSignals.h
    Signals/AlphaMode.h
    Signals/DirectionPredictor.h
    Signals/RiskSignals.h

    # Enhancement modules
    risk/RiskFilterChain.h
    risk/PositionOffsetMgr.h
    risk/PositionGuard.h
    risk/FillPriceChecker.h
    risk/RiskLimitsEx.h
    trading/IssuedOrderRegistry.h
    core/CommandBus.h

    # P1 UI bridge
    ui/UiBridge.h
    ui/UiSnapshotBuilder.h
    ui/UiSnapshotView.h

    # T7.1 (remediation): public headers added by the 2026-12-10 refactor and
    # the remediation itself were absent from the ABI hash — a stale test
    # binary would not detect a changed .so. Included-by-HftOptionStrategy.h
    # composition headers are part of the ABI surface too.
    pricing/IPricerCapabilities.h
    core/StrategyComposer.h
    core/ComponentCatalog.h
    config/ComponentSchemas.h
    config/ConfigValidator.h
    config/ConfigDiagnostics.h
    config/PricerConfigLoader.h
    config/OqmConfigLoader.h
    trading/ChannelRecoveryController.h
    quote/QuotePipelineHost.h
    core/SignalHost.h
    risk/PnlCheckpoint.h
    config/HotParamStore.h
    config/ParamRegistry.h
    quote/MmMetrics.h
    core/Sha256.h
    pricing/PredictionEvaluator.h
    Signals/LinearComboDirectionPredictor.h
    Signals/LinearModelDirectionPredictor.h

    # T7.2 (remediation): transitive closure of the listed headers — every
    # one of these participates in the ABI surface (scripts/check_abi_headers.py
    # guards this list against future additions).
    risk/AnalysisRecorder.h
    quote/AttributePublisher.h
    trading/BaseOrder.h
    quote/BatchQuoteValidator.h
    trading/DeltaHedgeExecutor.h
    pricing/ExpirationSimulator.h
    vol/GarchLiteEstimator.h
    trading/HedgeController.h
    trading/IHedgeExecuteUnit.h
    trading/OptionOrder.h
    data/OptionValueWriter.h
    trading/OrderJournal.h
    risk/RiskSourceRegistry.h
    Scanners/ScannerConfigLoader.h
    Signals/TradingIntensity.h
    core/TelemetryBus.h
    trading/TradingState.h

    # T7.3 (reorg 2026-12-20): headers that were already part of the ABI
    # surface (included by HftOptionStrategy.cpp / CompositeOptionPricer.cpp
    # / ControllableTradingGrid.cpp and by tests) but were absent from this
    # list, so a changed .so was not detected by a stale test binary.
    data/ListedStrikeFinder.h
    quote/QuoteRiskHelpers.h
    trading/TradingStateArbiter.h
)

add_library(WtOptionCore SHARED ${OPTION_CORE_SOURCES} ${OPTION_CORE_HEADERS})

# ABI version stamp (P2/§2.8, framework-alignment-upgrade-plan-20261204):
# hash of the public headers, computed at configure time and compiled into
# BOTH the .so and the test binaries (PUBLIC definition propagates to linked
# test targets).  The .so exports it (AbiVersion.cpp); a stale test binary
# linked against a rebuilt .so detects the mismatch at startup with a clear
# "rebuild tests" error instead of a cryptic ABI abort (AGENTS.md 假阴性/假阳性).
# Re-configure picks up header changes (the deploy flow always re-configures).
set(_abi_hash_input "")
foreach(_h ${OPTION_CORE_HEADERS})
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${_h}" _h_hash)
    string(APPEND _abi_hash_input "${_h_hash}")
endforeach()
string(SHA256 WT_OPTIONCORE_ABI_HASH "${_abi_hash_input}")
target_compile_definitions(WtOptionCore PUBLIC WT_OPTIONCORE_ABI_HASH="${WT_OPTIONCORE_ABI_HASH}")
message(STATUS "WtOptionCore ABI hash: ${WT_OPTIONCORE_ABI_HASH}")

# Warnings (audit 2026-11-13 v2 T1-7): full -Wall/-Wextra on the library in
# every build type.  Two deliberate, documented relaxations:
#  - Framework interface headers (Includes/Share/WTSTools/WTSUtils) are
#    SYSTEM includes: 687 of 1132 initial warnings were attributed to them,
#    and the module workflow forbids editing framework files — -isystem
#    silences header-attributed diagnostics without touching them.
#  - -Wno-unused-parameter: 439 of the 445 own-code warnings were unused
#    parameters in virtual/interface implementations whose names exist for
#    documentation (callbacks, vol-curve operator() args). Zero-value churn
#    at that scale; the real classes (unused/dead variables etc.) are fixed
#    to zero instead.
target_compile_options(WtOptionCore PRIVATE -Wall -Wextra -Wno-unused-parameter
    -Wshadow -Wmisleading-indentation)

# P2 (2026-12-12): surface the two defect classes this module has actually
# shipped — an `if` guarding a declaration that the following statement is not
# part of (CompositeOptionPricer.cpp:1503-1504, since removed) and shadowed
# locals.  Deliberately NO -Werror: on the drvfs tree an incremental build can
# already be mixed-layout, and a hard warning gate would block builds over
# diagnostics that need triage rather than a bisect.

# PERF: Aggressive optimization for HFT low-latency
# -O3: maximum optimization level
# -march=x86-64-v3: AVX2/FMA without binding to the build host CPU
# -flto: link-time optimization for cross-TU inlining
# -ffinite-math-only: assume no NaN/Inf (faster sqrt/exp), but we use NAN as sentinel
#   so we use -fno-math-errno instead which only removes errno overhead from sqrt
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(WtOptionCore PRIVATE
        -O3
        # x86-64-v3 (AVX2/FMA) keeps the fast path but avoids binding the
        # shipped .so to the build host's exact CPU (native can SIGILL on
        # another machine).  Use an explicit target matrix if v3 is too new.
        -march=x86-64-v3
        -flto
        -fno-math-errno
        -fno-trapping-math
    )
    target_link_options(WtOptionCore PRIVATE -flto)
endif()

# Stage-2 reorg (2026-12-21): cross-directory includes are qualified with their
# category prefix (e.g. "data/OptionData.h", matching "Scanners/IScanModule.h").
# Only the module root stays on the include path — category sub-directories are
# deliberately NOT added, so same-name headers cannot be picked up ambiguously.
set(OPTION_CORE_INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR})

target_include_directories(WtOptionCore PUBLIC
    ${OPTION_CORE_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}/../build_all/compat_inc
    ${INCS}
)
target_include_directories(WtOptionCore SYSTEM PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../Includes
    ${CMAKE_CURRENT_SOURCE_DIR}/../Share
    ${CMAKE_CURRENT_SOURCE_DIR}/../WTSTools
    ${CMAKE_CURRENT_SOURCE_DIR}/../WTSUtils
)

# 插件边界: WtOptionCore 是 HFT 引擎上的策略插件, 头文件只依赖 Includes/*;
# libWtOptionCore.so 的 nm -D -u 中无任何 Wt/wtp 符号, 故不链接 WtCore。
target_link_libraries(WtOptionCore PUBLIC
    WTSTools
    WTSUtils	#复核修正: WtOptionCore 代码调用 WTSCfgLoader (定义于 WTSUtils), 原只链 WTSTools 漏声明传递链接依赖 (ASan 下 libasan 保留该 .so 时暴露 undefined reference, Release 仅靠 --as-needed 丢弃未引用 .so 掩盖)
    Share
    boost_filesystem
    boost_system
)

# OpenMP support (replaces TBB)
find_package(OpenMP QUIET)
if(OpenMP_CXX_FOUND)
    target_link_libraries(WtOptionCore PUBLIC OpenMP::OpenMP_CXX)
else()
    target_compile_options(WtOptionCore PRIVATE -fopenmp)
    target_link_libraries(WtOptionCore PUBLIC gomp)
endif()

find_package(Boost COMPONENTS thread system QUIET)
if(Boost_FOUND)
    target_link_libraries(WtOptionCore PUBLIC ${Boost_LIBRARIES})
    target_include_directories(WtOptionCore PRIVATE ${Boost_INCLUDE_DIRS})
else()
    find_package(Threads REQUIRED)
    target_link_libraries(WtOptionCore PUBLIC Threads::Threads)
endif()

if(WIN32)
    target_compile_definitions(WtOptionCore PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN)
endif()

install(TARGETS WtOptionCore ARCHIVE DESTINATION lib LIBRARY DESTINATION lib)
install(FILES ${OPTION_CORE_HEADERS} DESTINATION include/WtOptionCore)

# ============================================================================
# Unit Tests
# ============================================================================
enable_testing()

# Test: CTG ranking + risk
add_executable(test_ctg_ranking tests/test_ctg_ranking.cpp)
target_link_libraries(test_ctg_ranking PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_ctg_ranking PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_ctg_ranking COMMAND test_ctg_ranking)
add_executable(test_combo_residual tests/test_combo_residual.cpp)
target_link_libraries(test_combo_residual PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_combo_residual PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_combo_residual COMMAND test_combo_residual)
add_executable(test_ctg_retry_closure tests/test_ctg_retry_closure.cpp)
target_link_libraries(test_ctg_retry_closure PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_ctg_retry_closure PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_ctg_retry_closure COMMAND test_ctg_retry_closure)
add_executable(test_ctg_purge tests/test_ctg_purge.cpp)
target_link_libraries(test_ctg_purge PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_ctg_purge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_ctg_purge COMMAND test_ctg_purge)
add_executable(test_pricer_config_equiv tests/test_pricer_config_equiv.cpp)
target_link_libraries(test_pricer_config_equiv PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_pricer_config_equiv PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_pricer_config_equiv COMMAND test_pricer_config_equiv)
add_executable(test_strategy_composer tests/test_strategy_composer.cpp)
target_link_libraries(test_strategy_composer PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_strategy_composer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_strategy_composer COMMAND test_strategy_composer)
add_executable(test_signal_predictor_config tests/test_signal_predictor_config.cpp)
target_link_libraries(test_signal_predictor_config PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_signal_predictor_config PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_signal_predictor_config COMMAND test_signal_predictor_config)
add_executable(test_config_schema tests/test_config_schema.cpp)
target_link_libraries(test_config_schema PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_config_schema PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_config_schema COMMAND test_config_schema)

# Test: Enhancement modules (RiskFilterChain, PositionOffsetMgr, PositionGuard, FillPriceChecker, RiskLimitsEx)
add_executable(test_enhancements tests/test_enhancements.cpp)
target_link_libraries(test_enhancements PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_enhancements PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_enhancements COMMAND test_enhancements)

# 2026-12-09: gateway send-style / venue routing regression (futures must
# never reach the CTP quote API regardless of OQM creation order).
add_executable(test_order_gateway tests/test_order_gateway.cpp)
target_include_directories(test_order_gateway PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_order_gateway COMMAND test_order_gateway)

# Test: Scanner factory/lifecycle/signal acceptance
add_executable(test_scanners tests/test_scanners.cpp)
target_link_libraries(test_scanners PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_scanners PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_scanners COMMAND test_scanners)

# Test: Phase 2 stress analyzer
add_executable(test_stress tests/test_stress.cpp)
target_link_libraries(test_stress PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_stress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_stress COMMAND test_stress)

# Test: Phase 2 hedge coordinator (in-flight/cooldown/sizing)
add_executable(test_hedge_coordinator tests/test_hedge_coordinator.cpp)
target_link_libraries(test_hedge_coordinator PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_hedge_coordinator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_hedge_coordinator COMMAND test_hedge_coordinator)

# Test: 11-30 live-pressure-test fixes (presumed-dead sweep / send-time cancel
# counting / resetGuards / permanent-reject classification / inflight expiry)
add_executable(test_live_pressure_fixes tests/test_live_pressure_fixes.cpp)
target_link_libraries(test_live_pressure_fixes PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_live_pressure_fixes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_live_pressure_fixes COMMAND test_live_pressure_fixes)

# Test: 2026-12-12 ToxicitySignal per-contract adverse detection regression
# (the resolve loop compared a record against itself and the counting loop
#  broke on the newest unresolved record, pinning m_consecutiveAdverse at 0).
add_executable(test_risk_signals tests/test_risk_signals.cpp)
target_link_libraries(test_risk_signals PRIVATE WtOptionCore WTSTools WTSUtils)
target_include_directories(test_risk_signals PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_risk_signals COMMAND test_risk_signals)

# Test: C1 hot-param dimensional sanity guardrail (header-only, hot-params-alignment-plan §C)
add_executable(test_hotparam_sanity tests/test_hotparam_sanity.cpp)
add_test(NAME test_hotparam_sanity COMMAND test_hotparam_sanity)

# Test: batch-2 expiry hot-push contract (P0-1 no-clobber, find-only setters)
add_executable(test_expiry_hotpush tests/test_expiry_hotpush.cpp)
target_link_libraries(test_expiry_hotpush PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_expiry_hotpush PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_expiry_hotpush COMMAND test_expiry_hotpush)

# Test: batch-3 hot_params.json v2 codec (HotParamStore.h, header-only)
add_executable(test_hotparam_store tests/test_hotparam_store.cpp)
target_include_directories(test_hotparam_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_hotparam_store COMMAND test_hotparam_store)

# Test: OrderJournal (P0-3 对账 journal)
add_executable(test_order_journal tests/test_order_journal.cpp)
target_link_libraries(test_order_journal PRIVATE WtOptionCore)
target_include_directories(test_order_journal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_order_journal COMMAND test_order_journal)

# Test: Phase 2 command handlers
add_executable(test_command_handlers tests/test_command_handlers.cpp)
target_link_libraries(test_command_handlers PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_command_handlers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_command_handlers COMMAND test_command_handlers)

# Test: Phase 0 async event exactly-once / control wakeup regressions
add_executable(test_async_event_processor tests/test_async_event_processor.cpp)
target_link_libraries(test_async_event_processor PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_async_event_processor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_async_event_processor COMMAND test_async_event_processor)

# Test: explicit alpha architecture (alpha-dimension-design-revision-20261204)
add_executable(test_alpha_architecture tests/test_alpha_architecture.cpp)
target_link_libraries(test_alpha_architecture PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_alpha_architecture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_alpha_architecture COMMAND test_alpha_architecture)

# Synthetic replay-style benchmark harness.  P2-10 (2026-12-20): registered
# as a smoke ctest with a small workload — it always exits 0, so the value is
# keeping the target building/running, not asserting a latency budget.
add_executable(test_replay_benchmark tests/test_replay_benchmark.cpp)
target_link_libraries(test_replay_benchmark PRIVATE WtOptionCore)
add_test(NAME test_replay_benchmark COMMAND test_replay_benchmark 200 20)

# ema_slope parameter-grid calibration tool (§2.7 follow-up; data-dependent).
# Reads EMA_CALIB_CSV, outputs a calibration report; with no data it prints
# "skipping calibration" and returns 0, so the smoke ctest stays green.
add_executable(test_ema_slope_calibration tests/test_ema_slope_calibration.cpp)
target_link_libraries(test_ema_slope_calibration PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_ema_slope_calibration PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_ema_slope_calibration COMMAND test_ema_slope_calibration)

# P1 UI bridge: builder/encoder unit tests + loopback integration test
add_executable(test_uibridge tests/test_uibridge.cpp)
target_link_libraries(test_uibridge PRIVATE WtOptionCore WtCore WTSTools WTSUtils)
target_include_directories(test_uibridge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_uibridge COMMAND test_uibridge)
target_include_directories(test_replay_benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Tool: standalone ConfigValidator runner (remediation T0.3 evidence capture,
# T1.10 golden config validation). Not a test — deliberately NOT add_test'd.
add_executable(run_config_validator tools/run_config_validator.cpp)
target_link_libraries(run_config_validator PRIVATE WtOptionCore WTSTools WTSUtils)
target_include_directories(run_config_validator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Test: T3.3/T3.4 (remediation) OQM loader safe defaults + golden equivalence
add_executable(test_oqm_config_loader tests/test_oqm_config_loader.cpp)
target_link_libraries(test_oqm_config_loader PRIVATE WtOptionCore WTSTools WTSUtils)
target_include_directories(test_oqm_config_loader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_oqm_config_loader COMMAND test_oqm_config_loader)

# Test: 2026-12-17 native quote pair lifecycle (no fallback / conservative
# requote / per-leg reject / partial sweep / CloseOnly / new cancel attempts)
add_executable(test_quote_pair_lifecycle tests/test_quote_pair_lifecycle.cpp)
target_link_libraries(test_quote_pair_lifecycle PRIVATE WtOptionCore WTSTools WTSUtils)
target_include_directories(test_quote_pair_lifecycle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_quote_pair_lifecycle COMMAND test_quote_pair_lifecycle)

# Test: T5.1/T5.6 (remediation) PnL checkpoint atomic write + known-good fallback
add_executable(test_pnl_checkpoint tests/test_pnl_checkpoint.cpp)
target_link_libraries(test_pnl_checkpoint PRIVATE WtOptionCore WTSTools WTSUtils)
target_include_directories(test_pnl_checkpoint PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_pnl_checkpoint COMMAND test_pnl_checkpoint)

# Test: T8.5 (remediation) ParamRegistry strict expiry parse + scoped mutation
add_executable(test_param_registry tests/test_param_registry.cpp)
target_link_libraries(test_param_registry PRIVATE WtOptionCore WTSTools WTSUtils)
target_include_directories(test_param_registry PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_param_registry COMMAND test_param_registry)

# Test: T8.4 (remediation) buildHedgeCtx allocation/latency measurement
add_executable(test_hedge_ctx_alloc tests/test_hedge_ctx_alloc.cpp)
target_link_libraries(test_hedge_ctx_alloc PRIVATE WtOptionCore WTSTools WTSUtils)
target_include_directories(test_hedge_ctx_alloc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_hedge_ctx_alloc COMMAND test_hedge_ctx_alloc)

# Phase-1 reorg (2026-12-20): every target defined in this directory needs the
# module root plus the category sub-directories on its include path.  This loop
# is last on purpose: BUILDSYSTEM_TARGETS only lists targets created so far.
get_property(_option_core_all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t ${_option_core_all_targets})
    if(_t MATCHES "^(test_|run_config_validator)")
        target_include_directories(${_t} PRIVATE ${OPTION_CORE_INCLUDE_DIRS})
    endif()
endforeach()

# ABI self-check (P2/§2.8): force-include the startup verifier into every
# test binary so a stale test binary (public headers changed, .so rebuilt,
# tests not) aborts at startup with a clear "rebuild tests" message instead
# of a cryptic ABI failure.  See WtOptionCoreAbiCheck.h.
#
# 2026-12-20: this loop used to sit mid-file.  BUILDSYSTEM_TARGETS only lists
# the targets created so far, so the five targets defined after it
# (test_oqm_config_loader, test_quote_pair_lifecycle, test_pnl_checkpoint,
# test_param_registry, test_hedge_ctx_alloc) silently never got the
# force-include and were not protected against a stale .so.  Keep it LAST.
get_property(_option_core_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t ${_option_core_targets})
    if(_t MATCHES "^test_")
        target_compile_options(${_t} PRIVATE
            -include ${CMAKE_CURRENT_SOURCE_DIR}/WtOptionCoreAbiCheck.h)
    endif()
endforeach()
