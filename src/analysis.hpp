#pragma once
#include "fourier.hpp"
#include <array>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mmAAC::codec {
enum class WindowSequence : unsigned { long_only, long_start, eight_short, long_stop };

// 5.1 と 7.1 では WAVE 配列の 4 番目が低域効果音であり，常に長窓を使う。
inline constexpr unsigned lfe_bins = 12;
constexpr bool is_lfe(std::size_t channels, std::size_t channel) noexcept {
    return (channels == 6 || channels == 8) && channel == 3;
}

struct AnalyzedChannel {
    std::array<float, 1024> spectrum{};
    // 短窓では各窓に六十四帯域分の領域を割り当てる。
    std::array<float, 8 * 64> error_budget{};
};

struct AnalysisFrame {
    WindowSequence sequence{WindowSequence::long_only};
    std::vector<AnalyzedChannel> channels;
    std::vector<std::uint8_t> extension{};
    bool quad{};
    float mask_margin{1.0f};

    bool uses_short_window(std::size_t channel) const noexcept {
        return sequence == WindowSequence::eight_short && !is_lfe(channels.size(), channel);
    }
};

class Analysis {
public:
    Analysis(unsigned sample_rate, unsigned channels);
    // 打音判定で参照する次のブロックの先頭標本数を一チャンネル分だけ返す。
    unsigned lookahead(unsigned bitrate) const noexcept;
    // 現在のブロックは一チャンネル千二十四標本，次のブロックは先読み部分だけでよい。
    AnalysisFrame analyze(std::span<const float> interleaved, std::span<const float> next_interleaved,
                          unsigned bitrate);

private:
    struct MaskBand {
        unsigned begin, end;
        float quiet_energy, center_hz;
        std::size_t first_source{};
        std::vector<float> spread;
        float tilt = 1.0f, taper = 1.0f;
    };

    class Transform {
    public:
        Transform(unsigned length, unsigned rate);
        void configure(float kbps_per_channel, float protection);
        void analyze(std::span<const float> windowed, std::span<float> spectrum);
        void estimate(std::span<const float> spectrum, std::span<float> thresholds, std::array<float, 64>& previous,
                      float margin, float onset_limit) const;

    private:
        unsigned length_;
        ForwardFft fft_;
        std::vector<std::complex<float>> before_, after_, work_;
        std::vector<MaskBand> bands_;
    };

    void configure(unsigned bitrate);
    void advance_window(bool need_next) noexcept;
    unsigned sample_rate_, channel_count_;
    Transform long_transform_, short_transform_;
    std::array<float, 1024> long_sine_{};
    std::array<float, 1024> transition_sine_{};
    std::array<float, 128> short_sine_{};
    std::vector<std::array<float, 1024>> history_;
    std::vector<std::array<float, 64>> prior_threshold_;
    std::vector<float> windowed_;
    WindowSequence sequence_ = WindowSequence::long_only;
    bool upcoming_short_ = false;
    unsigned last_bitrate_{};
    float protection_{}, margin_{};
};
}
