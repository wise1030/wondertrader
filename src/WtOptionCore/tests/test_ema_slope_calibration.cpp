/*!
 * \file test_ema_slope_calibration.cpp
 * \brief ema_slope parameter-grid replay calibration (§2.7 follow-up,
 *        framework-alignment-upgrade-plan-20261204) — the AtmSig gray-release
 *        prerequisite.
 *
 * Runs the ema_slope DirectionPredictor over a recorded underlying price
 * series (CSV: ts,price) across a parameter grid and scores each parameter
 * set with a PredictionEvaluator (hit rate / MAE / coverage).  The report
 * selects the gray-release parameter set.
 *
 * NOT a pass/fail ctest (data-dependent calibration tool, like
 * test_replay_benchmark).  Usage:
 *   EMA_CALIB_CSV=/path/to/prices.csv ./test_ema_slope_calibration [out.csv]
 */
#include "Signals/DirectionPredictor.h"
#include "pricing/PredictionEvaluator.h"

#include "WTSVariant.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace wt_option;

namespace {

struct Tick { double ts; double price; };

std::vector<Tick> loadCsv(const std::string& path) {
    std::vector<Tick> out;
    std::ifstream in(path);
    if (!in.is_open()) return out;
    std::string line;
    std::getline(in, line);   // header
    while (std::getline(in, line)) {
        std::stringstream ss(line);
        std::string a, b;
        if (!std::getline(ss, a, ',')) continue;
        if (!std::getline(ss, b, ',')) continue;
        try {
            Tick t{std::stod(a), std::stod(b)};
            if (std::isfinite(t.price) && t.price > 0 && std::isfinite(t.ts))
                out.push_back(t);
        } catch (...) { /* skip malformed */ }
    }
    return out;
}

wtp::WTSVariant* makeParams(double fastSec, double minConf, double maxAbsBps) {
    auto cfg = wtp::WTSVariant::createObject();
    cfg->append("fast_sec", fastSec);
    cfg->append("warmup_sec", 300.0);
    cfg->append("min_samples", 50);
    cfg->append("max_abs_bps", maxAbsBps);
    cfg->append("min_confidence", minConf);
    cfg->append("min_signal_bps", 1.0);
    cfg->append("noise_floor_bps", 1.0);
    cfg->append("stale_sec", 10.0);
    cfg->append("horizon_sec", 30.0);
    return cfg;
}

struct Result {
    double fastSec, minConf, maxAbsBps;
    uint32_t resolved = 0;
    double hitRate = 0, mae = 0;
    uint32_t forecasts = 0;
    double coverage = 0;   // forecasts / opportunities
};

Result runOne(const std::vector<Tick>& ticks, double fastSec, double minConf, double maxAbsBps) {
    Result r{fastSec, minConf, maxAbsBps, 0, 0, 0, 0, 0};
    auto pred = createDirectionPredictor("ema_slope");
    if (!pred) return r;
    auto* cfg = makeParams(fastSec, minConf, maxAbsBps);
    pred->init(cfg);

    PredictionEvaluator ev;
    double ts = 0;
    ev.setGetTimeFn([&]{ return ts; });

    double lastForecastTs = -1e9;
    uint32_t opportunities = 0;
    double maxAbsSignal = 0, maxConf = 0;
    uint32_t readyCount = 0, nonzeroDrift = 0;
    for (const auto& t : ticks) {
        ts = t.ts;
        pred->onUnderlyingTick(ts, t.price);
        ev.onRealized(t.price);
        // Evaluate the forecast at the predictor's horizon cadence.
        if (ts - lastForecastTs >= 30.0) {
            lastForecastTs = ts;
            ++opportunities;
            const auto fc = pred->forecast(ts);
            maxAbsSignal = std::max(maxAbsSignal, std::fabs(pred->diagSignalBps()));
            maxConf = std::max(maxConf, fc.confidence);
            if (fc.ready) ++readyCount;
            if (std::fabs(pred->diagSignalBps()) >= 1.0) ++nonzeroDrift;
            if (fc.ready && fc.expected_move_bps != 0.0) {
                const double predictedForward = t.price * (1.0 + fc.expected_move_bps * 1e-4);
                ev.onPrediction(predictedForward, fc.horizon_sec > 0 ? fc.horizon_sec : 30.0);
                ++r.forecasts;
            }
        }
    }
    if (fastSec == 20.0 && minConf == 0.6 && maxAbsBps == 5.0) {
        std::cout << "[diag] ready=" << readyCount << "/" << opportunities
                  << " maxAbsSignalBps=" << maxAbsSignal
                  << " maxConf=" << maxConf
                  << " nonzeroDrift(>=1bps)=" << nonzeroDrift << std::endl;
    }
    r.resolved = ev.resolvedCount();
    r.hitRate = ev.hitRate();
    r.mae = ev.meanAbsError();
    r.coverage = opportunities > 0 ? 100.0 * r.forecasts / opportunities : 0.0;
    return r;
}

} // namespace

int main(int argc, char** argv) {
    const char* csvPath = std::getenv("EMA_CALIB_CSV");
    std::string path = csvPath ? csvPath : "/tmp/ema_calib_prices.csv";
    std::string outPath = argc > 1 ? argv[1] : "";

    auto ticks = loadCsv(path);
    if (ticks.empty()) {
        std::cerr << "no ticks loaded from " << path
                  << " (set EMA_CALIB_CSV); skipping calibration" << std::endl;
        return 0;   // data-dependent tool: no data -> no-op, not a failure
    }
    std::cout << "loaded " << ticks.size() << " ticks from " << path << std::endl;

    const double fastSecs[] = {10.0, 20.0, 40.0};
    const double minConfs[] = {0.5, 0.6, 0.7};
    const double maxAbsBpss[] = {3.0, 5.0, 8.0};

    std::ostringstream report;
    report << "fast_sec,min_confidence,max_abs_bps,forecasts,coverage_pct,resolved,hit_rate_pct,mae\n";

    std::cout << "\n=== ema_slope calibration grid (" << ticks.size() << " ticks) ===" << std::endl;
    std::cout << "fast_sec  min_conf  max_bps  forecasts  cover%  resolved  hit%    MAE" << std::endl;
    for (double fs : fastSecs)
        for (double mc : minConfs)
            for (double mb : maxAbsBpss) {
                Result r = runOne(ticks, fs, mc, mb);
                char line[256];
                std::snprintf(line, sizeof(line),
                    "%-9.0f %-9.1f %-8.0f %-10u %-7.1f %-9u %-7.1f %.4f",
                    r.fastSec, r.minConf, r.maxAbsBps, r.forecasts, r.coverage,
                    r.resolved, r.hitRate, r.mae);
                std::cout << line << std::endl;
                report << r.fastSec << ',' << r.minConf << ',' << r.maxAbsBps << ','
                       << r.forecasts << ',' << r.coverage << ',' << r.resolved << ','
                       << r.hitRate << ',' << r.mae << '\n';
            }

    if (!outPath.empty()) {
        std::ofstream out(outPath);
        out << report.str();
        std::cout << "\nreport written to " << outPath << std::endl;
    }
    return 0;
}
