#include "atomic_output.hpp"
#include "audio_config.hpp"
#include "mp4.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace mmAAC {
namespace {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
constexpr std::size_t chapter_limit = 255;
constexpr unsigned bytes_per_channel = 6144 / 8;
static_assert(bytes_per_channel * 8 <= std::numeric_limits<u16>::max());

class Boxes {
public:
    std::vector<u8> data;

    void integer(u64 value, unsigned bytes) {
        for (unsigned i = bytes; i > 0; --i) data.push_back(static_cast<u8>(value >> (8 * (i - 1))));
    }
    void u32be(u32 value) { integer(value, 4); }
    void zeros(std::size_t count) { data.insert(data.end(), count, 0); }
    void text(std::string_view value) { data.insert(data.end(), value.begin(), value.end()); }
    template <class Writer> void box(std::string_view name, Writer write) {
        const auto start = data.size();
        zeros(4);
        text(name);
        write();
        const auto length = data.size() - start;
        if (length > std::numeric_limits<u32>::max())
            throw std::length_error("MP4 metadata exceeds the box size limit");
        for (unsigned i = 0; i < 4; ++i) data[start + i] = static_cast<u8>(length >> (24 - 8 * i));
    }
    void matrix() {
        for (u32 element : {0x10000u, 0u, 0u, 0u, 0x10000u, 0u, 0u, 0u, 0x40000000u}) u32be(element);
    }
    void handler(std::string_view type, std::string_view name) {
        box("hdlr", [&] {
            zeros(8);
            text(type);
            zeros(12);
            text(name);
            zeros(1);
        });
    }
};

// 復号開始時刻が同じ一秒間に入るパケットの合計を，一フレームずつずらして調べる。
// 末尾の切り詰めで最終フレームの開始時刻は変わらない。
u32 peak_bitrate(std::span<const u16> sizes, unsigned rate, unsigned frame_samples) {
    const auto window = (rate + frame_samples - 1) / frame_samples;
    u32 bytes = 0, peak = 0;
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        if (i >= window) bytes -= sizes[i - window];
        bytes += sizes[i];
        peak = std::max(peak, bytes);
    }
    return peak * 8;
}

void sample_description(Boxes& b, unsigned rate, unsigned channels, std::span<const u8> asc, u32 largest,
                        u32 maximum, u32 average) {
    const auto length = static_cast<unsigned>(asc.size());
    b.box("stsd", [&] {
        b.u32be(0);
        b.u32be(1);
        b.box("mp4a", [&] {
            b.zeros(6);
            b.integer(1, 2);
            b.zeros(8);
            b.integer(channels, 2);
            b.integer(16, 2);
            b.zeros(4);
            // 16.16 形式の欄に収まらない周波数は半分にし，正確な値は構成情報と時間尺度で示す。
            b.u32be((rate > 65535 ? rate / 2 : rate) << 16);
            b.box("esds", [&] {
                b.u32be(0);
                b.integer(3, 1);
                b.integer(23 + length, 1);
                b.integer(1, 2);
                b.integer(0, 1);
                b.integer(4, 1);
                b.integer(15 + length, 1);
                b.integer(0x40, 1);
                b.integer(0x15, 1);
                b.integer(largest, 3);
                b.u32be(maximum);
                b.u32be(average);
                b.integer(5, 1);
                b.integer(length, 1);
                for (const auto byte : asc) b.integer(byte, 1);
                b.integer(6, 1);
                b.integer(1, 1);
                b.integer(2, 1);
            });
        });
    });
}

// 編集リストの開始標本を正しく扱えるよう，全パケットに復号時の依存関係を付ける。
// 符号化の遅延標本数とは独立に，重なりを復元するため直前の一パケットを参照する。
void decoder_preroll(Boxes& b, u32 count) {
    b.box("sgpd", [&] {
        b.u32be(1u << 24);
        b.text("roll");
        b.u32be(2);
        b.u32be(1);
        b.integer(0xffff, 2); // 符号付き 16 ビットの −1
    });
    b.box("sbgp", [&] {
        b.u32be(0);
        b.text("roll");
        b.u32be(1);
        b.u32be(count);
        b.u32be(1);
    });
}

void chapter_marks(Boxes& b, std::span<const Chapter> chapters, unsigned rate, u64 duration) {
    // 空の入力で同時刻の章や終端だけの章を作らない。章数は chpl の一バイトに収める。
    std::array<const Chapter*, chapter_limit> marks{};
    std::size_t count = 0;
    for (std::size_t i = 0; i < chapters.size(); ++i) {
        const auto end = i + 1 < chapters.size() ? chapters[i + 1].sample : duration;
        if (chapters[i].sample > end || end > duration)
            throw std::invalid_argument("Chapter position is outside the track");
        if (chapters[i].sample == end) continue;
        if (count < marks.size()) marks[count] = &chapters[i];
        ++count;
    }
    if (!count) return;
    if (count > marks.size()) {
        std::fprintf(stderr, "mmAAC warning: storing only the first %zu of %zu chapters\n", marks.size(), count);
        count = marks.size();
    }
    b.box("chpl", [&] {
        b.u32be(1u << 24);
        b.zeros(4);
        b.integer(count, 1);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& chapter = *marks[i];
            const u64 time = (chapter.sample / rate) * 10000000 + (chapter.sample % rate) * 10000000 / rate;
            b.integer(time, 8);
            auto length = std::min<std::size_t>(chapter.title.size(), 255);
            while (length < chapter.title.size() && length > 0 &&
                   (static_cast<u8>(chapter.title[length]) & 0xc0) == 0x80)
                --length;
            b.integer(length, 1);
            b.text(std::string_view(chapter.title).substr(0, length));
        }
    });
}

void gapless_metadata(Boxes& b, u32 delay, u32 padding, u64 duration) {
    char value[160]{};
    std::snprintf(value, sizeof(value),
                  " 00000000 %08X %08X %016llX"
                  " 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000",
                  delay, padding, static_cast<unsigned long long>(duration));
    b.box("meta", [&] {
        b.u32be(0);
        b.handler("mdir", "");
        b.box("ilst", [&] {
            b.box("----", [&] {
                b.box("mean", [&] {
                    b.u32be(0);
                    b.text("com.apple.iTunes");
                });
                b.box("name", [&] {
                    b.u32be(0);
                    b.text("iTunSMPB");
                });
                b.box("data", [&] {
                    b.u32be(1);
                    b.u32be(0);
                    b.text(value);
                });
            });
        });
    });
}
}

struct Mp4Writer::Impl {
    const unsigned rate, channels, frame_samples, packet_limit, constant_bitrate;
    const std::vector<u8> asc;
    detail::AtomicOutput output;
    // 各パケットは最大 8 チャンネルで 6,144 バイトである。索引の出力時だけ 32 ビットに広げる。
    std::vector<u16> sizes;
    u64 payload_start{}, payload_size{};
    u16 largest{};

    Impl(const std::filesystem::path& path, unsigned hz, unsigned count, unsigned id, AacProfile type,
         unsigned fixed_rate)
        : rate(hz), channels(count), frame_samples(type == AacProfile::lc ? 1024u : 2048u),
          packet_limit(bytes_per_channel * (type == AacProfile::hev2 ? 1u : count)), constant_bitrate(fixed_rate),
          asc(audio_config(hz, count, id, type)), output(path) {
        Boxes b;
        b.box("ftyp", [&] {
            b.text("M4A ");
            b.u32be(0);
            b.text("M4A isommp42");
        });
        // 先にデータを書き，末尾に索引を置く。大きさを後で確定できるよう 64 bit 長を予約する。
        b.u32be(1);
        b.text("mdat");
        b.integer(0, 8);
        payload_start = b.data.size();
        output.write(b.data);
    }
    void sample_table(Boxes& b, u32 padding) const {
        const auto count = static_cast<u32>(sizes.size());
        // ISO/IEC 14496-1 に従い，可変レートでは平均欄を 0 にする。二パスを含む平均指定も該当する。
        // 固定レートはバイト境界の丸めによる差を除き，両欄に同じ公称値を記録する。
        const auto maximum = constant_bitrate ? constant_bitrate : peak_bitrate(sizes, rate, frame_samples);
        sample_description(b, rate, channels, asc, largest, maximum, constant_bitrate);
        b.box("stts", [&] {
            b.u32be(0);
            const u32 last = frame_samples - padding;
            const bool split = last < frame_samples && count > 1;
            b.u32be(split ? 2 : 1);
            if (split) {
                b.u32be(count - 1);
                b.u32be(frame_samples);
            }
            b.u32be(split ? 1 : count);
            b.u32be(last);
        });
        b.box("stsc", [&] {
            b.u32be(0);
            b.u32be(1);
            b.u32be(1);
            b.u32be(count);
            b.u32be(1);
        });
        b.box("stsz", [&] {
            b.u32be(0);
            b.u32be(0);
            b.u32be(count);
            for (u32 size : sizes) b.u32be(size);
        });
        b.box("stco", [&] {
            b.u32be(0);
            b.u32be(1);
            b.u32be(static_cast<u32>(payload_start));
        });
        decoder_preroll(b, count);
    }
    void track(Boxes& b, u64 duration, u32 delay, u32 padding) const {
        b.box("tkhd", [&] {
            b.u32be(0x01000007);
            b.zeros(16);
            b.u32be(1);
            b.zeros(4);
            b.integer(duration, 8);
            b.zeros(12);
            b.integer(0x100, 2);
            b.zeros(2);
            b.matrix();
            b.zeros(8);
        });
        b.box("edts", [&] {
            b.box("elst", [&] {
                b.u32be(1u << 24);
                b.u32be(1);
                b.integer(duration, 8);
                b.integer(delay, 8);
                b.u32be(0x10000);
            });
        });
        b.box("mdia", [&] {
            b.box("mdhd", [&] {
                b.u32be(1u << 24);
                b.zeros(16);
                b.u32be(rate);
                b.integer(duration + delay, 8);
                b.integer(0x55c4, 2);
                b.zeros(2);
            });
            b.handler("soun", "SoundHandler");
            b.box("minf", [&] {
                b.box("smhd", [&] { b.zeros(8); });
                b.box("dinf", [&] {
                    b.box("dref", [&] {
                        b.u32be(0);
                        b.u32be(1);
                        b.box("url ", [&] { b.u32be(1); });
                    });
                });
                b.box("stbl", [&] { sample_table(b, padding); });
            });
        });
    }
};

Mp4Writer::Mp4Writer(const std::filesystem::path& path, unsigned rate, unsigned channels, unsigned config,
                     AacProfile profile, unsigned constant_bitrate)
    : impl_(std::make_unique<Impl>(path, rate, channels, config, profile, constant_bitrate)) {
}
Mp4Writer::~Mp4Writer() = default;

void Mp4Writer::packet(std::span<const u8> bytes) {
    if (!impl_) throw std::logic_error("MP4 output is closed");
    auto& s = *impl_;
    if (bytes.empty() || bytes.size() > s.packet_limit) throw std::invalid_argument("Invalid AAC packet");
    // 一標本四バイトの表と章名を含む管理情報を 32 bit のボックス長に収める。
    constexpr auto max_frames = (std::numeric_limits<u32>::max() - 131072u) / 4;
    if (s.sizes.size() >= max_frames) throw std::length_error("MP4 sample table is full");
    const auto size = static_cast<u16>(bytes.size());
    s.sizes.push_back(size);
    s.output.write(bytes);
    s.payload_size += size;
    s.largest = std::max(s.largest, size);
}

void Mp4Writer::finish(u64 duration, unsigned delay, std::span<const Chapter> chapters) {
    // 索引やヘッダーの途中で失敗した場合も，再確定を許さず一時ファイルを破棄する。
    if (!impl_) throw std::logic_error("MP4 output is closed");
    auto writer = std::move(impl_);
    auto& s = *writer;
    const u64 decoded = static_cast<u64>(s.sizes.size()) * s.frame_samples;
    if (s.sizes.empty() || duration > decoded || delay > decoded - duration ||
        decoded - duration - delay >= s.frame_samples)
        throw std::invalid_argument("AAC packet count disagrees with the trimmed track duration");
    const auto padding = static_cast<u32>(decoded - duration - delay);
    Boxes moov;
    // 表の構築中に長時間録音のバッファーを何度も再確保するのを防ぐ。
    moov.data.reserve(1024 + 4 * s.sizes.size() + 264 * std::min(chapters.size(), chapter_limit));
    moov.box("moov", [&] {
        moov.box("mvhd", [&] {
            moov.u32be(1u << 24);
            moov.zeros(16);
            moov.u32be(s.rate);
            moov.integer(duration, 8);
            moov.u32be(0x10000);
            moov.integer(0x100, 2);
            moov.zeros(10);
            moov.matrix();
            moov.zeros(24);
            moov.u32be(2);
        });
        moov.box("trak", [&] { s.track(moov, duration, delay, padding); });
        moov.box("udta", [&] {
            chapter_marks(moov, chapters, s.rate, duration);
            gapless_metadata(moov, delay, padding, duration);
        });
    });
    s.output.write(moov.data);
    s.output.seek(s.payload_start - 8);
    Boxes size;
    size.integer(s.payload_size + 16, 8);
    s.output.write(size.data);
    s.output.commit();
}
}
