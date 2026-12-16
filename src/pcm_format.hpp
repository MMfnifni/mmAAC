#pragma once
#include <cstdint>

namespace mmAAC {
// WAVE とヘッダーなし PCM で共有する入力形式。マスク 0 はチャンネル数ごとの標準配置を表す。
struct WaveFormat {
    std::uint16_t tag{}, channels{}, bits{};
    std::uint32_t sample_rate{}, channel_mask{};
};
}
