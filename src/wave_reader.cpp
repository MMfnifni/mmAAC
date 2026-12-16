#include "wave_reader.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace mmAAC {
namespace {
using Bytes = std::span<const std::byte>;
[[noreturn]] void invalid() {
    throw std::runtime_error("Invalid or unsupported WAV");
}
std::uint32_t little(Bytes bytes) {
    std::uint32_t value{};
    for (std::size_t i = 0; i < bytes.size(); ++i) value |= std::to_integer<std::uint32_t>(bytes[i]) << (8 * i);
    return value;
}
std::size_t read_bytes(FILE* input, std::span<std::byte> bytes) {
    // パイプの書き込み境界が標本の途中でも，次の読み込みで残りのバイトをそろえる。
    std::size_t done = 0;
    while (done < bytes.size()) {
        const auto count = std::fread(bytes.data() + done, 1, bytes.size() - done, input);
        done += count;
        if (std::ferror(input)) throw std::runtime_error("Input read failed");
        if (std::feof(input)) break;
        if (!count) throw std::runtime_error("Input read stalled");
    }
    return done;
}
void take(FILE* input, std::span<std::byte> bytes) {
    if (read_bytes(input, bytes) != bytes.size()) invalid();
}
void skip(FILE* input, std::uint64_t size) {
    std::array<std::byte, 4096> scratch;
    while (size) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(size, scratch.size()));
        take(input, std::span(scratch).first(n));
        size -= n;
    }
}
bool tag(Bytes bytes, std::string_view name) {
    return std::memcmp(bytes.data(), name.data(), 4) == 0;
}
bool supported_pcm(const WaveFormat& f) {
    if (!f.channels || !f.sample_rate) return false;
    return (f.tag == 1 && (f.bits == 8 || f.bits == 16 || f.bits == 24 || f.bits == 32)) ||
           (f.tag == 3 && f.bits == 32);
}
WaveFormat parse_format(Bytes b, std::uint32_t size) {
    WaveFormat f;
    f.tag = static_cast<std::uint16_t>(little(b.first(2)));
    f.channels = static_cast<std::uint16_t>(little(b.subspan(2, 2)));
    f.sample_rate = little(b.subspan(4, 4));
    f.bits = static_cast<std::uint16_t>(little(b.subspan(14, 2)));
    if (f.tag == 0xfffe) {
        static constexpr std::uint8_t tail[]{0, 0, 0, 0, 16, 0, 128, 0, 0, 170, 0, 56, 155, 113};
        if (size < 40 || little(b.subspan(16, 2)) < 22 || little(b.subspan(16, 2)) > size - 18 ||
            std::memcmp(b.data() + 26, tail, sizeof(tail)) != 0)
            invalid();
        f.channel_mask = little(b.subspan(20, 4));
        f.tag = static_cast<std::uint16_t>(little(b.subspan(24, 2)));
        // 有効ビット数 0 は未指定として扱う。整数 PCM の有効部は格納幅の上位側にある。
        const auto valid_bits = little(b.subspan(18, 2));
        if (valid_bits > f.bits || (f.tag == 3 && valid_bits && valid_bits != f.bits)) invalid();
    } else if (f.tag == 3 && size != 16) {
        if (size < 18 || little(b.subspan(16, 2)) > size - 18) invalid();
    }
    if (!supported_pcm(f)) invalid();
    // 例えば 24 ビットを 4 バイト単位で格納した信号を 3 バイトずつ誤って読まない。
    const auto frame_bytes = std::uint64_t(f.channels) * (f.bits / 8);
    if (little(b.subspan(12, 2)) != frame_bytes || little(b.subspan(8, 4)) != frame_bytes * f.sample_rate)
        throw std::runtime_error("Inconsistent WAV block alignment or byte rate");
    return f;
}
// 一括読込みごとに形式を一度だけ判定する。非整列の出力先にも書き込めるようにする。
template <unsigned Width> void convert_pcm(const std::byte* input, std::byte* output, std::size_t count) {
    static_assert(std::endian::native == std::endian::little);
    for (std::size_t i = 0; i < count; ++i) {
        const auto* src = input + i * Width;
        float value;
        if constexpr (Width == 1) {
            value = (std::to_integer<int>(*src) - 128) * 0x1p-7f;
        } else if constexpr (Width == 2) {
            std::int16_t word;
            std::memcpy(&word, src, sizeof(word));
            value = word * 0x1p-15f;
        } else if constexpr (Width == 3) {
            // 上位バイトを符号拡張する。最後の標本でも四バイト目を先読みしない。
            std::uint16_t low;
            std::memcpy(&low, src, sizeof(low));
            const auto high = std::to_integer<std::int8_t>(src[2]);
            value = static_cast<float>(high * 65536 + low) * 0x1p-23f;
        } else {
            std::int32_t word;
            std::memcpy(&word, src, sizeof(word));
            value = static_cast<float>(word) * 0x1p-31f;
        }
        std::memcpy(output + i * sizeof(float), &value, sizeof(value));
    }
}
}
WaveReader::WaveReader(FILE* stream, WaveFormat pcm) : stream_(stream), format_(pcm), ignore_length_(true) {
    if (!supported_pcm(pcm)) throw std::runtime_error("Invalid PCM format");
}
WaveReader::WaveReader(FILE* stream, bool ignore_length) : stream_(stream), ignore_length_(ignore_length) {
    std::array<std::byte, 12> header;
    take(stream_, header);
    if (!tag(header, "RIFF") || !tag(Bytes(header).subspan(8), "WAVE")) invalid();
    const std::uint64_t declared = little(Bytes(header).subspan(4, 4));
    std::uint64_t consumed = 4;
    for (;;) {
        if (!ignore_length_ && consumed + 8 > declared) invalid();
        std::array<std::byte, 8> chunk;
        take(stream_, chunk);
        consumed += 8;
        const auto size = little(Bytes(chunk).subspan(4, 4));
        // 長さ未定の標準入力では data の全ビットが 1 の場合だけ自動で末尾まで読む。
        if (stream_ == stdin && tag(chunk, "data") && size == std::numeric_limits<std::uint32_t>::max())
            ignore_length_ = true;
        if (!ignore_length_ && size > declared - consumed) invalid();
        if (tag(chunk, "data")) {
            if (!format_.bits) invalid();
            // 宣言長が全チャンネル分の標本境界に合わなければ，出力を始める前に止める。
            if (!ignore_length_) {
                const auto width = format_.bits / 8;
                if (size % (width * format_.channels)) throw std::runtime_error("Incomplete WAV frame");
                remaining_ = size / width;
            }
            return;
        }
        const std::uint64_t padded = std::uint64_t(size) + (size & 1);
        if (!ignore_length_ && padded > declared - consumed) invalid();
        if (tag(chunk, "fmt ")) {
            if (format_.bits || size < 16) invalid();
            std::array<std::byte, 40> bytes{};
            const auto n = std::min<std::size_t>(size, bytes.size());
            take(stream_, std::span(bytes).first(n));
            format_ = parse_format(bytes, size);
            skip(stream_, padded - n);
        } else
            skip(stream_, padded);
        consumed += padded;
    }
}
std::size_t WaveReader::read(std::span<std::byte> output) {
    std::size_t count = output.size() / sizeof(float);
    if (!ignore_length_) count = std::min<std::size_t>(count, remaining_);
    const std::size_t width = format_.bits / 8;
    std::array<std::byte, 8192> buffer;
    std::size_t done = 0;
    while (done < count) {
        const auto n = std::min(count - done, buffer.size() / width);
        const auto got = read_bytes(stream_, std::span(buffer).first(n * width));
        if (got % width) throw std::runtime_error("Incomplete PCM sample");
        if (!ignore_length_ && got < n * width) throw std::runtime_error("Truncated WAV data");
        const auto whole = got / width;
        auto* dest = output.data() + done * sizeof(float);
        if (format_.tag == 3)
            std::memcpy(dest, buffer.data(), whole * sizeof(float));
        else
            switch (width) {
            case 1: convert_pcm<1>(buffer.data(), dest, whole); break;
            case 2: convert_pcm<2>(buffer.data(), dest, whole); break;
            case 3: convert_pcm<3>(buffer.data(), dest, whole); break;
            case 4: convert_pcm<4>(buffer.data(), dest, whole); break;
            }
        done += whole;
        if (whole != n) break;
    }
    if (!ignore_length_) remaining_ -= static_cast<std::uint32_t>(done);
    return done;
}
}
