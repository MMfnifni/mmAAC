#include "stream_encoder.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <limits>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using namespace mmAAC;
using Bytes = std::span<const std::uint8_t>;
using Samples = std::span<const float>;
using Packets = std::vector<std::vector<std::uint8_t>>;

// 最適化ビルドでも必ず検査する。
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template <class Operation> void expect_error(Operation operation, const char* message) {
    try {
        operation();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error(message);
}

Packets encode(const StreamConfig& config, Samples input, unsigned chunk) {
    const bool lc = config.profile == AacProfile::lc;
    const unsigned frame = lc ? 1024 : 2048;
    const unsigned delay = lc ? 1024 : 4096;
    const auto frames = (input.size() / config.channels + delay + frame - 1) / frame;
    Packets packets;
    StreamEncoder encoder(config, [&](Bytes bytes, std::int64_t pts) {
        const auto expected = static_cast<std::int64_t>(packets.size()) * frame - delay;
        check(pts == expected, "Wrong packet timestamp");
        check(!bytes.empty(), "Empty packet");
        // ステレオの先頭はチャンネル対，HE-AAC v2 の低域は単音声である。
        const unsigned element = config.profile == AacProfile::hev2 ? 0 : 1;
        check((unsigned(bytes.front()) >> 5) == element, "Expected a raw AAC access unit");
        packets.emplace_back(bytes.begin(), bytes.end());
    });
    const auto& info = encoder.info();
    check(info.profile == config.profile, "Wrong profile");
    check(info.frame_samples == frame && info.delay == delay, "Wrong frame size or delay");
    // 48 kHz ステレオの構成情報。拡張形式のコアは 24 kHz である。
    const std::vector<std::uint8_t> asc = lc ? std::vector<std::uint8_t>{0x11, 0x90}
                                          : config.profile == AacProfile::he
                                              ? std::vector<std::uint8_t>{0x2b, 0x11, 0x88, 0x00}
                                              : std::vector<std::uint8_t>{0xeb, 0x09, 0x88, 0x00};
    check(info.audio_specific_config == asc, "Wrong AudioSpecificConfig");
    encoder.push({});
    while (!input.empty()) {
        const auto count = std::min<std::size_t>(input.size(), chunk * config.channels);
        encoder.push(input.first(count));
        input = input.subspan(count);
    }
    encoder.finish();
    check(packets.size() == frames, "Wrong packet count after draining");
    encoder.finish();
    check(packets.size() == frames, "Drained twice");
    const float pair[] = {0, 0};
    expect_error([&] { encoder.push(pair); }, "Accepted samples after finish");
    return packets;
}

void chunk_boundaries(Samples input) {
    // 1 標本ずつ渡す場合や窓の境界をまたぐ場合も，末尾まで一括入力と一致する。
    StreamConfig config;
    for (auto profile : {AacProfile::lc, AacProfile::he, AacProfile::hev2}) {
        config.profile = profile;
        config.bitrate = profile == AacProfile::lc ? 128000 : profile == AacProfile::he ? 64000 : 32000;
        const auto whole = encode(config, input, 65536);
        for (unsigned chunk : {1u, 257u, 1024u, 3071u})
            check(encode(config, input, chunk) == whole, "AAC payload depends on input chunk size");
        for (unsigned count : {1u, 1023u, 1024u, 1599u, 1600u, 2047u, 2048u, 2049u, 3041u, 3042u, 4096u})
            encode(config, input.first(2 * count), 113);
    }
    config = StreamConfig{};
    config.profile = AacProfile::lc;
    for (auto mode : {RateMode::target, RateMode::quality}) {
        config.rate_mode = mode;
        check(encode(config, input, 65536) == encode(config, input, 480),
              "Rate control depends on input chunk size");
    }
}

void first_packet(Samples input) {
    // 1 チャンネル当たり 1024 標本と先読み 576 標本で最初の出力が得られる。
    unsigned count = 0;
    {
        StreamEncoder encoder({}, [&](Bytes, std::int64_t) { ++count; });
        check(encoder.info().profile == AacProfile::lc, "Automatic profile selection failed");
        encoder.push(input.first(2 * 1599));
        check(count == 0, "Packet emitted before the lookahead was ready");
        encoder.push(input.subspan(2 * 1599, 2));
        check(count == 1, "First packet not delivered synchronously at 1600 samples");
    }
    check(count == 1, "Destructor unexpectedly called the sink");
}

void failures(Samples input) {
    auto sink = [](Bytes, std::int64_t) {};
    expect_error([] { StreamEncoder encoder({}, {}); }, "Empty callback accepted");
    expect_error([&] { StreamEncoder encoder({.sample_rate = 12345}, sink); }, "Invalid rate accepted");
    expect_error([&] { StreamEncoder encoder({.channels = 0}, sink); }, "Zero channels accepted");
    expect_error([&] { StreamEncoder encoder({.bitrate = 0}, sink); }, "Zero bitrate accepted");
    expect_error(
        [&] { StreamEncoder encoder({.sample_rate = 48000, .profile = AacProfile::lc, .bitrate = 1}, sink); },
        "Impossible bit budget accepted");
    expect_error([&] { StreamEncoder encoder({.channel_mask = 4}, sink); }, "Invalid stereo mask accepted");
    expect_error(
        [&] {
            StreamEncoder encoder(
                {.rate_mode = RateMode::quality, .quality = std::numeric_limits<float>::quiet_NaN()}, sink);
        },
        "NaN quality accepted");
    expect_error([&] { StreamEncoder encoder({.profile = static_cast<AacProfile>(255)}, sink); },
                 "Invalid profile accepted");
    expect_error([&] { StreamEncoder encoder({.channels = 1, .profile = AacProfile::hev2}, sink); },
                 "Mono HE-AAC v2 accepted");
    StreamEncoder encoder({}, sink);
    expect_error([&] { encoder.push(input.first(3)); }, "Incomplete stereo pair accepted");
    encoder.push(input.first(2));
    encoder.finish();
    // コールバック固有の例外を，通常処理と末尾処理の両方で呼び出し側に伝える。
    struct SinkError {};
    for (bool drain : {false, true}) {
        StreamEncoder interrupted({}, [](Bytes, std::int64_t) { throw SinkError{}; });
        if (drain) interrupted.push(input.first(2));
        try {
            if (drain)
                interrupted.finish();
            else
                interrupted.push(input);
        } catch (const SinkError&) {
            expect_error([&] { interrupted.push(input); }, "Encoder resumed after callback failure");
            expect_error([&] { interrupted.finish(); }, "Failed packet was retried");
            continue;
        }
        throw std::runtime_error("Callback exception swallowed");
    }
}

void callbacks(Samples input) {
    unsigned count = 0;
    StreamEncoder empty({}, [&](Bytes, std::int64_t) { ++count; });
    empty.finish();
    empty.finish();
    check(count == 0, "Empty stream produced packets");

    // 送出先が例外を処理して戻った場合には，外側の符号化は正常に続行できる。
    StreamEncoder encoder({}, [&](Bytes, std::int64_t) {
        ++count;
        expect_error([&] { encoder.push({}); }, "Recursive push accepted");
        expect_error([&] { encoder.finish(); }, "Recursive finish accepted");
    });
    encoder.push(input.first(4096));
    encoder.finish();
    check(count == 3, "Reentrant callback damaged encoder state");
}

void constant_rate() {
    // 端数がちょうど一バイトになる 3，441 フレーム目なども切り捨て誤差を許さない。
    for (unsigned rate : {44100u, 48000u, 96000u}) {
        StreamConfig cfg{.sample_rate = rate, .profile = AacProfile::lc, .bitrate = 128000};
        std::uint64_t frames = 0, bytes = 0;
        StreamEncoder encoder(cfg, [&](Bytes packet, std::int64_t) {
            bytes += packet.size();
            ++frames;
            check(bytes == frames * cfg.bitrate * 128 / rate, "CBR byte remainder is incorrect");
        });
        const std::vector<float> silence(2048);
        for (unsigned i = 0; i < 445; ++i) encoder.push(silence);
        encoder.finish();
        check(frames == 446, "Missing silent AAC frames");
    }
}
}

int main() {
    try {
        // 符号量の補正周期より長く，フレーム境界で終わらないステレオ信号を使う。
        std::vector<float> input(2 * (20 * 1024 + 317));
        for (std::size_t i = 0; i < input.size(); ++i) input[i] = (static_cast<int>((17 * i) % 243) - 121) / 128.0f;
        first_packet(input);
        chunk_boundaries(input);
        failures(input);
        callbacks(input);
        constant_rate();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "stream_api: %s\n", e.what());
        return 1;
    }
}
