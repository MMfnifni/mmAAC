#include "stream_encoder.hpp"
#include "audio_config.hpp"
#include "frame_analysis.hpp"
#include "frame_pipeline.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace mmAAC {
namespace {
WaveFormat stream_format(const StreamConfig& config) {
    if (config.channels > 8) throw std::invalid_argument("Unsupported channel count");
    WaveFormat f{3, static_cast<std::uint16_t>(config.channels), 32, config.sample_rate, config.channel_mask};
    if (!detail::supported(f)) throw std::invalid_argument("Unsupported sample rate or channel layout");
    if (config.rate_mode > RateMode::streaming || config.profile > AacProfile::hev2)
        throw std::invalid_argument("Invalid AAC settings");
    if (config.rate_mode == RateMode::quality &&
        (!std::isfinite(config.quality) || config.quality < 0 || config.quality > 1))
        throw std::invalid_argument("Quality must be between 0 and 1");
    return f;
}
}

struct StreamEncoder::Impl {
    WaveFormat input;
    detail::Plan plan;
    unsigned rate;
    StreamInfo info;
    PacketSink sink;
    std::int64_t pts;
    detail::FramePipeline pipeline;
    detail::FrameAnalysis analysis;
    enum class State { ready, busy, done, failed } state{State::ready};

    Impl(const StreamConfig& config, PacketSink callback)
        : input(stream_format(config)), plan(detail::select_plan(config, input)),
          rate(detail::nominal_rate(config, plan)),
          info{plan.profile, plan.block, plan.delay,
               audio_config(input.sample_rate, input.channels, detail::channel_config(input), plan.profile)},
          sink(std::move(callback)), pts(-static_cast<std::int64_t>(plan.delay)),
          pipeline(
              [this](std::span<const std::uint8_t> bytes) {
                  sink(bytes, pts);
                  pts += plan.block;
              },
              config.rate_mode, rate, plan, 1),
          analysis(input, plan, rate,
                   [this](codec::AnalysisFrame frame) { pipeline.submit(std::move(frame), std::nullopt); }) {
        if (!sink) throw std::invalid_argument("Missing AAC packet callback");
    }

    // コールバックからの再入と，途中で失敗した状態からの二重送信を防ぐ。
    void run(std::span<const float> samples, bool final) {
        if (final && state == State::done) return;
        if (state != State::ready) throw std::logic_error("AAC encoder is not ready");
        if (samples.size() % input.channels) throw std::invalid_argument("Incomplete PCM frame");
        state = State::busy;
        try {
            while (!samples.empty()) {
                auto space = analysis.writable();
                const auto n = std::min(samples.size(), space.size());
                std::copy_n(samples.begin(), n, space.begin());
                analysis.advance(n);
                samples = samples.subspan(n);
            }
            if (final) {
                if (analysis.samples()) analysis.finish();
                pipeline.finish();
            }
            state = final ? State::done : State::ready;
        } catch (...) {
            state = State::failed;
            throw;
        }
    }
};

StreamEncoder::StreamEncoder(const StreamConfig& config, PacketSink sink)
    : impl_(std::make_unique<Impl>(config, std::move(sink))) {
}
StreamEncoder::~StreamEncoder() = default;
const StreamInfo& StreamEncoder::info() const noexcept {
    return impl_->info;
}
void StreamEncoder::push(std::span<const float> samples) {
    impl_->run(samples, false);
}
void StreamEncoder::finish() {
    impl_->run({}, true);
}
}
