#pragma once
#include "stream_encoder.hpp"
#include "pcm_format.hpp"

namespace mmAAC::detail {
inline constexpr unsigned hop = 1024;
inline constexpr unsigned bits_per_channel = 6144;

struct Plan {
    WaveFormat core;
    AacProfile profile;
    unsigned block, delay;
};

bool supported(const WaveFormat& format);
unsigned channel_config(const WaveFormat& format);
Plan select_plan(const StreamConfig& settings, const WaveFormat& input);
unsigned nominal_rate(const StreamConfig& settings, const Plan& plan);

// ビットストリーム上の配置が同じでも，後方と側方の入れ替えは許可しない。
bool same_layout(const WaveFormat& left, const WaveFormat& right) noexcept;
}
