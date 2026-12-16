#pragma once

#include "fourier.hpp"
#include <array>
#include <complex>
#include <cstdint>
#include <span>
#include <vector>

namespace mmAAC::codec {
namespace detail {
// 四つの合成帯域を一区画とし，各区画の合計電力と全体で最も強い成分を保持する。
struct HighBandPower {
    std::array<double, 10> bands{};
    double peak{};
    unsigned peak_bin{};
};
}

// 高域の包絡とステレオ情報を原音から採り，低域を半分の標本数に変換する。
class BandExtension {
public:
    static constexpr unsigned block = 2048;
    static constexpr unsigned fft_size = 512;
    static constexpr unsigned filter_delay = 32;
    static constexpr unsigned synthesis_delay = 962;
    // 復号側が先頭と末尾を同じフレーム内で切り詰めずに済むようにする。
    static constexpr unsigned lead_in = block - filter_delay - synthesis_delay;

    BandExtension(unsigned sample_rate, unsigned channels, bool stereo_parameters, unsigned bitrate = 0);
    std::vector<std::uint8_t> split(std::span<const float> source, std::span<float> low);

private:
    unsigned channels_, first_band_, start_code_, last_band_;
    bool ps_;
    unsigned side_limit_, side_ceiling_;
    // 帯域合成に先行する低域の解析遅延を高域の測定位置にも反映する。
    std::array<detail::HighBandPower, 2> previous_high_{};
    ForwardFft fft_{fft_size};
    std::array<std::complex<float>, fft_size> work_{};
    static constexpr unsigned spectrum_delay = 128;
    std::array<std::complex<float>, spectrum_delay> spectrum_tail_{};
    std::array<float, fft_size> window_{};
    std::array<float, filter_delay + 1> kernel_{};
    std::array<std::array<float, block + 2 * filter_delay>, 2> history_{};
    float left_gain_ = 0.5f, right_gain_ = 0.5f;
    bool started_ = false;
};
}
