#pragma once
#include "encoding.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace mmAAC {
struct Chapter {
    std::uint64_t sample;
    std::string title;
};

// AAC の各フレームを順次格納し，完了時に標本単位の再生範囲を記録する。
class Mp4Writer {
public:
    // 固定レートでは指定した毎秒のビット数を渡し，品質指定と平均レートでは 0 を渡す。
    Mp4Writer(const std::filesystem::path& output, unsigned sample_rate, unsigned channels, unsigned channel_config,
              AacProfile profile, unsigned constant_bitrate);
    ~Mp4Writer();
    void packet(std::span<const std::uint8_t> bytes);
    void finish(std::uint64_t original_samples_per_channel, unsigned encoder_delay,
                std::span<const Chapter> chapters = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
