#pragma once

#include <cstdint>
#include <span>

namespace mmAAC::codec {

struct AacCode {
    std::uint32_t bits;
    std::uint8_t length;
};

// スペクトル係数の組を辞書順で引く。符号語の上位ビットから送信する。
std::span<const AacCode> spectral_codes(unsigned book) noexcept;
// 隣接帯域のスケールファクター差分に 60 を加えた値を添字とする。
std::span<const AacCode> scalefactor_codes() noexcept;
// 両端を含む帯域境界を返す。対応しない標本周波数では空とする。
std::span<const std::uint16_t> scalefactor_bands(unsigned rate, bool short_window) noexcept;
// 標本周波数が規定表にない場合の値は 15 である。
unsigned sampling_index(unsigned rate) noexcept;

}
