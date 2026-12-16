#pragma once
#include "pcm_format.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>

namespace mmAAC {
class WaveReader {
public:
    WaveReader(FILE* stream, bool ignore_length);
    // ヘッダーのない PCM では外部から渡された形式で末尾まで読む。
    WaveReader(FILE* stream, WaveFormat pcm);
    const WaveFormat& format() const noexcept { return format_; }
    // 戻り値はチャンネルの区別なく数えた標本数である。
    std::size_t read(std::span<std::byte> float_samples);

private:
    FILE* stream_;
    WaveFormat format_;
    std::uint32_t remaining_{};
    bool ignore_length_;
};
}
