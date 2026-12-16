#include "frame_analysis.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mmAAC::detail {
FrameAnalysis::FrameAnalysis(const WaveFormat& input, const Plan& plan, unsigned rate, Sink sink)
    : plan_(plan), rate_(rate), channels_(input.channels), quad_(channels_ == 4 && channel_config(input) == 0),
      sink_(std::move(sink)), analysis_(plan.core.sample_rate, plan.core.channels) {
    if (plan.profile == AacProfile::lc) {
        pcm_.resize((hop + analysis_.lookahead(rate)) * channels_);
        return;
    }
    extension_ = std::make_unique<codec::BandExtension>(input.sample_rate, channels_,
                                                        plan.profile == AacProfile::hev2, rate);
    pcm_.resize(plan.block * channels_);
    current_.resize(hop * plan.core.channels);
    next_.resize(current_.size());
    // 低域解析に先行する無音区間にも帯域複製情報が必要である。
    previous_side_ = extension_->split(pcm_, current_);
    filled_ = codec::BandExtension::lead_in * channels_;
}

void FrameAnalysis::advance(std::size_t values) {
    if (values > writable().size() || values % channels_) throw std::invalid_argument("Incomplete PCM frame");
    filled_ += values;
    samples_ += values / channels_;
    if (filled_ == pcm_.size()) step();
}

void FrameAnalysis::emit(codec::AnalysisFrame frame) {
    frame.quad = quad_;
    sink_(std::move(frame));
    emitted_ += plan_.block;
}

void FrameAnalysis::emit_extended() {
    auto frame = analysis_.analyze(current_, next_, rate_);
    // 低域の重畳変換は一ブロック遅れるため，高域も同じ区間の情報を添付する。
    frame.extension = std::move(previous_side_);
    emit(std::move(frame));
    previous_side_ = std::move(current_side_);
    current_side_ = std::move(next_side_);
    current_.swap(next_);
}

void FrameAnalysis::step() {
    if (!extension_) {
        // 打音判定が参照する先頭部分だけを次の窓へ引き継ぐ。
        const auto block = std::span(pcm_);
        const auto ahead = block.subspan(hop * channels_);
        emit(analysis_.analyze(block.first(hop * channels_), ahead, rate_));
        std::copy(ahead.begin(), ahead.end(), block.begin());
        filled_ = ahead.size();
        return;
    }
    if (!primed_) {
        current_side_ = extension_->split(pcm_, current_);
        primed_ = true;
    } else {
        next_side_ = extension_->split(pcm_, next_);
        emit_extended();
    }
    filled_ = 0;
}

void FrameAnalysis::finish() {
    auto pad = [&] {
        std::ranges::fill(writable(), 0.0f);
        step();
    };
    if (extension_) {
        if (filled_) pad();
        // 間引きフィルタの末尾を一度だけ取り出し，残りの先読み区間は無音とする。
        if (samples_) pad();
    }
    while (emitted_ < samples_ + plan_.delay) {
        if (extension_) {
            std::ranges::fill(next_, 0.0f);
            emit_extended();
        } else
            pad();
    }
}
}
