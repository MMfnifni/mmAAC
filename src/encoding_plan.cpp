#include "encoding_plan.hpp"
#include "aac_tables.hpp"
#include "band_extension.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace mmAAC::detail {
bool supported(const WaveFormat& f) {
    if (codec::sampling_index(f.sample_rate) == 15) return false;
    // 要素順へ写せる WAVE の配置だけを受け入れる。
    switch (f.channels) {
    case 1: return !f.channel_mask || f.channel_mask == 0x4;
    case 2: return !f.channel_mask || f.channel_mask == 0x3;
    case 3: return !f.channel_mask || f.channel_mask == 0x7;
    case 4: return !f.channel_mask || f.channel_mask == 0x33 || f.channel_mask == 0x107;
    case 5: return !f.channel_mask || f.channel_mask == 0x37 || f.channel_mask == 0x607;
    case 6: return !f.channel_mask || f.channel_mask == 0x3f || f.channel_mask == 0x60f;
    case 8: return !f.channel_mask || f.channel_mask == 0x63f;
    default: return false;
    }
}

unsigned channel_config(const WaveFormat& f) {
    return f.channels == 8 || (f.channels == 4 && f.channel_mask != 0x107) ? 0 : f.channels;
}

Plan select_plan(const StreamConfig& o, const WaveFormat& input) {
    const bool can_extend =
        input.channels <= 2 && input.sample_rate >= 16000 && codec::sampling_index(input.sample_rate / 2) != 15;
    auto profile = o.profile;
    if (profile == AacProfile::automatic) {
        const bool quality = o.rate_mode == RateMode::quality;
        const bool low = quality ? o.quality < 0.31f : o.bitrate < 42000 * input.channels;
        const bool joint = quality ? o.quality <= 0.15f : o.bitrate <= 38000;
        profile = (!can_extend || !low) ? AacProfile::lc
                                        : (input.channels == 2 && joint ? AacProfile::hev2 : AacProfile::he);
    }
    if (profile == AacProfile::lc) return {input, profile, hop, hop};
    if (!can_extend) throw std::runtime_error("HE-AAC requires mono or stereo at 16-96 kHz");
    if (profile == AacProfile::hev2 && input.channels != 2) throw std::runtime_error("HE-AAC v2 requires stereo");
    WaveFormat core = input;
    core.sample_rate /= 2;
    if (profile == AacProfile::hev2) {
        core.channels = 1;
        core.channel_mask = 4;
    }
    // 低域変換，間引きフィルタ，帯域合成による遅れを出力側の標本数で保持する。
    const unsigned delay = 2 * hop + codec::BandExtension::lead_in + codec::BandExtension::filter_delay +
                           codec::BandExtension::synthesis_delay;
    return {core, profile, 2 * hop, delay};
}

unsigned nominal_rate(const StreamConfig& o, const Plan& plan) {
    const auto& f = plan.core;
    const unsigned ceiling = f.sample_rate * f.channels * (bits_per_channel / hop);
    if (o.rate_mode != RateMode::quality) {
        if (o.bitrate <= 0) throw std::runtime_error("Bitrate must be positive");
        if (static_cast<unsigned>(o.bitrate) > ceiling)
            throw std::runtime_error("Bitrate exceeds " + std::to_string(ceiling) + " bit/s");
        return static_cast<unsigned>(o.bitrate);
    }
    // 各形式の品質値を公称符号量へ換算し，広帯域の入力には追加の符号量を確保する。
    const auto q = std::clamp(double(o.quality), 0.0, 1.0);
    if (plan.profile != AacProfile::lc) {
        const double kbps =
            plan.profile == AacProfile::hev2 ? 16 + 150 * q + 350 * q * q : (9 + 116 * q + 86 * q * q) * f.channels;
        const double bps = kbps * 1000 * std::sqrt(f.sample_rate / 22050.0);
        return std::min(static_cast<unsigned>(std::lround(bps)), ceiling);
    }
    // 自動選択で高域再現から通常の符号化に移る境界でも，品質値と符号量の順序を保つ。
    // 広帯域入力には標本周波数に応じた余裕を持たせ，無音に近い超高域の分は割り引く。
    const double per_channel = std::max(18000 + 102000 * q, 230000 * q - 20000);
    const double ratio = f.sample_rate / 44100.0;
    const double rate = per_channel * f.channels * std::pow(ratio, ratio > 1.0 ? 0.80 : 0.5);
    return std::min(static_cast<unsigned>(std::lround(rate)), ceiling);
}

bool same_layout(const WaveFormat& left, const WaveFormat& right) noexcept {
    if (left.channels != right.channels) return false;
    // マスク省略時には，標準の WAVE 順を補う。
    const auto mask = [](const WaveFormat& f) {
        if (f.channel_mask) return f.channel_mask;
        constexpr unsigned standard[] = {0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3f, 0, 0x63f};
        return f.channels < std::size(standard) ? standard[f.channels] : 0u;
    };
    return mask(left) == mask(right);
}
}
