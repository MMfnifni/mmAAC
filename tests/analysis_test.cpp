#include "analysis.hpp"
#include "rate_control.hpp"

#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using namespace mmAAC::codec;
constexpr double pi = std::numbers::pi;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template <class F> void invalid(F operation) {
    try {
        operation();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("Invalid analysis input was accepted");
}

void fourier() {
    // 直接和との比較により，並べ替え，回転の符号，実部と虚部の取り違えを検出する。
    for (unsigned n : {1u, 2u, 4u, 64u, 512u}) {
        const mmAAC::ForwardFft fft(n);
        std::vector<std::complex<float>> input(n);
        for (unsigned i = 0; i < n; ++i) input[i] = {std::sin(0.3f * i), std::cos(0.7f * i)};
        auto output = input;
        fft.apply(output);
        for (unsigned k = 0; k < n; ++k) {
            std::complex<double> expected{};
            for (unsigned j = 0; j < n; ++j)
                expected += std::complex<double>(input[j]) * std::polar(1.0, -2 * pi * j * k / n);
            check(std::abs(expected - std::complex<double>(output[k])) < 0.0001, "FFT error");
        }
        invalid([&] { fft.apply(std::span(output).first(n - 1)); });
    }
    invalid([] { mmAAC::ForwardFft fft(0); });
    invalid([] { mmAAC::ForwardFft fft(std::numeric_limits<std::size_t>::max()); });
}

double rising(int i, int length) {
    if (i < 0) return 0.0;
    if (i >= length) return 1.0;
    return std::sin(pi * (i + 0.5) / (2 * length));
}

// 分析対象を疎なインパルス列に限定し，折り畳みと FFT を使わずに MDCT の定義式を評価する。
void verify_spectrum(WindowSequence sequence, const AnalyzedChannel& channel,
                     const std::array<float, 2048>& signal) {
    const bool short_windows = sequence == WindowSequence::eight_short;
    const int n = short_windows ? 128 : 1024;
    for (int offset = 0; offset < 1024; offset += n) {
        const int start = short_windows ? 448 + offset : 0;
        std::array<double, 1024> expected{};
        for (int i = 0; i < 2 * n; ++i) {
            if (signal[start + i] == 0.0f) continue;
            const double up = sequence == WindowSequence::long_stop ? rising(i - 448, 128) : rising(i, n);
            const int j = 2 * n - 1 - i;
            const double down = sequence == WindowSequence::long_start ? rising(j - 448, 128) : rising(j, n);
            const double amplitude = 65536.0 * signal[start + i] * up * down;
            const double phase = pi / n * (i + 0.5 + n * 0.5);
            for (int k = 0; k < n; ++k) expected[k] += amplitude * std::cos(phase * (k + 0.5));
        }
        for (int k = 0; k < n; ++k)
            check(std::abs(expected[k] - channel.spectrum[offset + k]) < 0.0001, "MDCT error");
    }
}

void windows(unsigned count) {
    constexpr unsigned bitrate = 64000;
    Analysis analysis(48000, count);
    std::vector<float> pcm(1024 * count), next(analysis.lookahead(bitrate) * count);
    std::array<float, 2048> signal{};
    unsigned frame = 0;
    for (auto sequence : {WindowSequence::long_start, WindowSequence::eight_short, WindowSequence::long_stop,
                          WindowSequence::long_only}) {
        // 右の打音で窓を切り替える。左には全短窓を検査できる微弱な信号を入れる。
        pcm[900 * count + 1] = frame == 0 ? 1.0f : 0.0f;
        for (unsigned i = 64; i < 1024; i += 128) {
            signal[i] = signal[i + 1024];
            signal[i + 1024] = 0.00001f * (1 + frame + i / 128);
            pcm[i * count] = signal[i + 1024];
            if (count > 2) pcm[i * count + 3] = signal[i + 1024];
        }
        const auto result = analysis.analyze(pcm, next, bitrate);
        check(result.sequence == sequence, "Invalid window sequence");
        verify_spectrum(sequence, result.channels[0], signal);
        if (count > 2) {
            check(!result.uses_short_window(3), "Short LFE window");
            verify_spectrum(WindowSequence::long_only, result.channels[3], signal);
        }
        ++frame;
    }
    if (count > 2) {
        pcm[900 * count + 3] = 1.0f;
        check(analysis.analyze(pcm, next, bitrate).sequence == WindowSequence::long_only,
              "LFE triggered a short window");
    }
}

void limits() {
    invalid([] { Analysis analysis(0, 2); });
    invalid([] { Analysis analysis(44100, std::numeric_limits<unsigned>::max()); });
    Analysis analysis(48000, 1);
    std::array<float, 1024> block{};
    for (unsigned rate : {111999u, 112000u}) {
        const unsigned ahead = rate == 112000 ? 448 : 576;
        check(analysis.lookahead(rate) == ahead, "Invalid lookahead");
        invalid([&] { analysis.analyze(block, std::span(block).first(ahead - 1), rate); });
        // 先読み境界直後の打音は無視し，末尾の打音は検出する。連打時には短窓を維持する。
        auto pulse = block;
        pulse[ahead] = 1.0f;
        check(analysis.analyze(block, pulse, rate).sequence == WindowSequence::long_only, "Excess lookahead");
        pulse[ahead] = 0.0f;
        pulse[ahead - 1] = 1.0f;
        check(analysis.analyze(block, std::span(pulse).first(ahead), rate).sequence == WindowSequence::long_start,
              "Missed final lookahead sample");
        auto second = block;
        second[200] = 1.0f;
        check(analysis.analyze(pulse, second, rate).sequence == WindowSequence::eight_short, "Missed onset");
        check(analysis.analyze(second, block, rate).sequence == WindowSequence::eight_short, "Missed second onset");
        check(analysis.analyze(block, block, rate).sequence == WindowSequence::long_stop, "Stuck on short windows");
    }
    invalid([&] { analysis.analyze(block, block, 0); });
    // 非有限値は無音，有限な過大入力は両極性とも制限される。
    block[17] = std::numeric_limits<float>::quiet_NaN();
    block[37] = std::numeric_limits<float>::infinity();
    block[380] = std::numeric_limits<float>::max();
    block[550] = -std::numeric_limits<float>::max();
    std::array<float, 1024> reference{};
    reference[380] = 8.0f;
    reference[550] = -8.0f;
    const auto actual = Analysis(48000, 1).analyze(block, block, 96000);
    const auto expected = Analysis(48000, 1).analyze(reference, reference, 96000);
    check(actual.sequence == expected.sequence && actual.channels[0].spectrum == expected.channels[0].spectrum &&
              actual.channels[0].error_budget == expected.channels[0].error_budget,
          "Invalid PCM handling");
}

void lfe_budget() {
    // 低域効果音への配分は先頭の 12 係数だけで決まり，他のチャンネルの窓切替には依存しない。
    for (unsigned count : {6u, 8u}) {
        AnalysisFrame frame;
        frame.channels.resize(count);
        auto& lfe = frame.channels[3];
        auto weight = [&] { return mmAAC::detail::complexity(frame, 48000); };
        const double silence = weight();
        lfe.error_budget.fill(1.0f);
        lfe.spectrum[11] = 100.0f;
        const double active = weight();
        check(active > silence, "Missing LFE energy");
        lfe.spectrum[12] = lfe.spectrum[512] = 100.0f;
        check(weight() == active, "Uncoded LFE energy was counted");
        frame.sequence = WindowSequence::eight_short;
        check(weight() == active, "Wrong LFE energy during short windows");
    }
}
}

int main() {
    try {
        fourier();
        for (unsigned count : {2u, 6u, 8u}) windows(count);
        lfe_budget();
        limits();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
