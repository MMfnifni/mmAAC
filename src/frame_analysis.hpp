#pragma once
#include "analysis.hpp"
#include "band_extension.hpp"
#include "encoding_plan.hpp"
#include <functional>
#include <memory>

namespace mmAAC::detail {
// 一度に必要な分だけ入力を受け取る。読み込み単位は解析窓の境界と独立である。
class FrameAnalysis {
public:
    using Sink = std::function<void(codec::AnalysisFrame)>;
    FrameAnalysis(const WaveFormat& input, const Plan& plan, unsigned rate, Sink sink);
    std::span<float> writable() { return std::span(pcm_).subspan(filled_); }
    void advance(std::size_t values);
    void finish();
    std::uint64_t samples() const { return samples_; }

private:
    void step();
    void emit(codec::AnalysisFrame frame);
    void emit_extended();
    Plan plan_;
    unsigned rate_, channels_;
    bool quad_, primed_{};
    Sink sink_;
    codec::Analysis analysis_;
    // 高域解析の履歴と変換領域は HE 系を選んだときだけ用意する。
    std::unique_ptr<codec::BandExtension> extension_;
    std::vector<float> pcm_, current_, next_;
    std::vector<std::uint8_t> previous_side_, current_side_, next_side_;
    std::size_t filled_{};
    std::uint64_t samples_{}, emitted_{};
};
}
