#pragma once
#include "encoding.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace mmAAC {
struct StreamConfig {
    unsigned sample_rate{48000};
    unsigned channels{2};
    unsigned channel_mask{};
    AacProfile profile{AacProfile::automatic};
    RateMode rate_mode{RateMode::streaming};
    int bitrate{128000};
    float quality{0.5f};
};

struct StreamInfo {
    AacProfile profile;
    unsigned frame_samples; // 復号後の一チャンネル当たりの標本数
    unsigned delay;         // 先頭で読み飛ばす標本数
    std::vector<std::uint8_t> audio_specific_config;
};

// 一つの入力に一つのインスタンスを使用する。各操作は同じスレッドから順に呼ぶ。
class StreamEncoder {
public:
    // ヘッダーなしの AAC 一フレームと，入力標本単位の開始時刻を同期的に渡す。
    // 先頭時刻は負の遅延量である。データの有効期間はコールバックが戻るまでである。
    using PacketSink = std::function<void(std::span<const std::uint8_t>, std::int64_t)>;

    StreamEncoder(const StreamConfig& config, PacketSink sink);
    ~StreamEncoder();
    const StreamInfo& info() const noexcept;
    // 正規化した浮動小数点信号をチャンネル交互に渡す。長さはチャンネル数の倍数とする。
    void push(std::span<const float> interleaved);
    // 末尾の重なりを出力する。二度目以降は何もしない。破棄時には自動出力しない。
    void finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
