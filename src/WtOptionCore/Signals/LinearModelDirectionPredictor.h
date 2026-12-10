/*!
 * \file LinearModelDirectionPredictor.h
 * \brief Integrated model-file direction predictor ("linear_model").
 *
 * Step 3 (2026-12-11): aligns with quantbox's MatlabSignalsConfigFile —
 * feature specs (signal) AND weights live in the SAME model file so they
 * cannot drift across files.  Main config only points to `model_file` and
 * sets runtime gates (max_abs_bps / min_confidence / warmup / horizon).
 *
 * Model file schema (YAML):
 *   version: 1
 *   desc: ["ema_slope_20s", "vol_chg_20s"]   # optional labels, must match len
 *   bias_bps: 0.0
 *   weights: [1.0, 0.5]
 *   signal:
 *       - { type: ema_slope_bps,  fast_sec: 20, scale_bps: 5.0,  clip_abs: 3.0 }
 *       - { type: vol_change_bps, fast_sec: 20, scale_bps: 10.0, clip_abs: 5.0 }
 *   output_ema_sec: 20.0
 *
 * Strict load gate: version==1, non-empty weights, weights.size()==signal.size(),
 * desc.size()==weights.size() when desc present, every signal[i].type known.
 */
#pragma once

#include "LinearComboDirectionPredictor.h"

namespace wt_option {

class LinearModelDirectionPredictor : public LinearComboDirectionPredictor {
public:
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;

private:
    std::string m_name = "linear_model";
};

} // namespace wt_option
