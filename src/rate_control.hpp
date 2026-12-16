#pragma once
#include "aac_tables.hpp"
#include "analysis.hpp"
#include "encoding_plan.hpp"
#include <algorithm>
#include <cmath>
#include <optional>

namespace mmAAC::detail {
inline double complexity(const codec::AnalysisFrame& frame, unsigned sample_rate, bool normalize = false) {
    // 可変レートでは許容誤差に掛けた品質別の倍率を打ち消し，品質値の効果を二重に数えない。
    const double margin = normalize ? frame.mask_margin : 1.0;
    double entropy = 0;
    for (std::size_t index = 0; index < frame.channels.size(); ++index) {
        const auto& channel = frame.channels[index];
        // LFE は他のチャンネルの窓切替にかかわらず，長窓の低域だけを符号化する。
        const bool short_window = frame.uses_short_window(index);
        const unsigned windows = short_window ? 8 : 1;
        const auto bands = codec::scalefactor_bands(sample_rate, short_window);
        const unsigned limit = codec::is_lfe(frame.channels.size(), index) ? codec::lfe_bins : hop / windows;
        for (unsigned w = 0; w < windows; ++w) {
            const float* data = channel.spectrum.data() + w * (hop / windows);
            for (std::size_t b = 1; b < bands.size(); ++b) {
                if (bands[b - 1] >= limit) break;
                const auto end = std::min<unsigned>(bands[b], limit);
                double energy = 0;
                for (unsigned i = bands[b - 1]; i < end; ++i) energy += double(data[i]) * data[i];
                const double tolerance = std::max(1.0e-20, double(channel.error_budget[w * 64 + b - 1]));
                entropy += (end - bands[b - 1]) * std::log2(1.0 + energy * margin / tolerance);
            }
        }
    }
    // 定常音と過渡音の符号量差を圧縮し，一フレームに極端な配分が集中するのを防ぐ。
    return std::sqrt(0.20 + entropy / (hop * frame.channels.size()));
}

class RateControl {
public:
    RateControl(RateMode mode, unsigned rate, const WaveFormat& f)
        : mode_(mode), average_(double(rate) * hop / f.sample_rate), ceiling_(bits_per_channel * f.channels),
          sample_rate_(f.sample_rate), byte_numerator_(rate * (hop / 8)) {}

    unsigned budget(double weight, std::optional<double> pass_weight) {
        if (mode_ == RateMode::streaming) {
            // 端数は整数のまま繰り越す。48 kHz，128 kb/s なら 341，341，342 バイトを繰り返す。
            remainder_ += byte_numerator_;
            const auto bytes = remainder_ / sample_rate_;
            remainder_ %= sample_rate_;
            return bytes * 8;
        }
        double factor;
        if (pass_weight)
            factor = *pass_weight;
        else if (mode_ == RateMode::quality) {
            factor = std::clamp(weight, 0.25, 1.70);
        } else {
            if (history_ == 0) history_ = weight;
            factor = std::clamp(weight / history_, 0.5, 1.70);
            history_ += 0.04 * (weight - history_);
        }
        const double scheduled = average_ * factor;
        // 一パスでは実消費を公称平均と照合し，二パスでは全曲を先読みした配分と照合する。
        const double allowance = pass_weight ? scheduled : average_;
        const double available = scheduled + (mode_ == RateMode::target ? credit_ * 0.2 : 0.0);
        const double floor = std::max(64.0, average_ * 0.25);
        const unsigned reserved = static_cast<unsigned>(std::clamp(available, floor, double(ceiling_)));
        if (mode_ == RateMode::target) settle(allowance - reserved);
        return reserved;
    }

    void settle(double surplus) { credit_ = std::clamp(credit_ + surplus, -3.0 * average_, 3.0 * average_); }

private:
    RateMode mode_;
    double average_;
    unsigned ceiling_, sample_rate_, byte_numerator_, remainder_{};
    double credit_{}, history_{};
};

}
