#include "analysis.hpp"
#include "aac_tables.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace mmAAC::codec {
namespace {
constexpr unsigned hop = 1024;
constexpr unsigned short_hop = 128;
constexpr unsigned transition_offset = (hop - short_hop) / 2;
constexpr double pi = std::numbers::pi;
// AAC の逆変換の振幅規約に合わせ，正規化入力の余弦和をこの倍率で符号化器へ渡す。
constexpr float spectrum_scale = 65536.0f;

unsigned checked_channels(unsigned channels) {
    // 入力値を履歴バッファの長さとして使う前に調べる。
    if (channels == 0 || channels == 7 || channels > 8) throw std::invalid_argument("Invalid AAC channel count");
    return channels;
}

float sample_value(float sample) {
    // 浮動小数点入力の非数は無音にし，整数入力の二十四ビット以上の精度はそのまま保つ。
    return std::isfinite(sample) ? std::clamp(sample, -8.0f, 8.0f) : 0.0f;
}

std::complex<float> rotation(double angle) {
    return {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
}

double bark(double hz) {
    return 13.0 * std::atan(0.00076 * hz) + 3.5 * std::atan(std::pow(hz / 7500.0, 2.0));
}

double quiet_power(double hz) {
    const double khz = std::clamp(hz * 0.001, 0.02, 18.0);
    const double relative_db =
        3.64 * std::pow(khz, -0.8) - 6.5 * std::exp(-0.6 * std::pow(khz - 3.3, 2.0)) + 0.001 * std::pow(khz, 4.0);
    // 絶対可聴閾値を符号化用の基準レベルに写し，高域での閾値上昇を制限する。
    return std::pow(10.0, (std::min(36.0, relative_db) - 100.0) / 10.0);
}

bool upcoming_attack(std::span<const float> current, std::span<const float> next, unsigned channels,
                     float protection, unsigned ahead) {
    // 次のフレームの短窓が覆う中心区間を先読みする。左右どちらの打音でも窓をそろえる。
    // 短窓の終端は中心からさらに一窓分続く。長窓との重なり内の打音も早めに検出する。
    const unsigned last = hop + ahead;
    const float ratio = 8.0f - protection;
    for (unsigned ch = 0; ch < channels; ++ch) {
        if (is_lfe(channels, ch)) continue;
        std::array<float, 4> past{};
        unsigned count = 0;
        constexpr unsigned first = transition_offset - 4 * 64;
        float previous = sample_value(current[(first - 1) * channels + ch]);
        for (unsigned start = first; start < last; start += 64) {
            float energy = 0.0f;
            // 区間とフレームの境界がともに 64 標本の倍数なので，先頭だけで入力を決められる。
            const float* data =
                start < hop ? current.data() + start * channels + ch : next.data() + (start - hop) * channels + ch;
            for (unsigned i = 0; i < 64; ++i) {
                const float x = sample_value(data[i * channels]);
                const float hi = x - previous;
                energy += hi * hi + 0.05f * x * x;
                previous = x;
            }
            if (count >= 4) {
                const float baseline = (past[0] + past[1] + past[2] + past[3]) * 0.25f;
                if (energy > ratio * baseline + 0.000008f) return true;
            }
            past[count++ % 4] = energy;
        }
    }
    return false;
}

template <std::size_t N> void make_sine(std::array<float, N>& window) {
    for (std::size_t i = 0; i < N; ++i) window[i] = static_cast<float>(std::sin(pi * (double(i) + 0.5) / (2 * N)));
}
}

Analysis::Transform::Transform(unsigned length, unsigned rate)
    : length_(length), fft_(length / 2), before_(length / 2), after_(length / 2), work_(length / 2) {
    for (unsigned j = 0; j < length / 2; ++j) {
        before_[j] = rotation(-pi * j / length);
        after_[j] = rotation(-pi * (double(j) + 0.25) / length);
    }
    const auto offsets = scalefactor_bands(rate, length == short_hop);
    if (offsets.size() < 2 || offsets.size() > 65 || offsets.front() != 0 || offsets.back() != length)
        throw std::invalid_argument("Invalid AAC scale factor bands");

    std::vector<double> centers;
    centers.reserve(offsets.size() - 1);
    bands_.reserve(offsets.size() - 1);
    for (std::size_t b = 0; b + 1 < offsets.size(); ++b) {
        if (offsets[b + 1] <= offsets[b] + 1) throw std::invalid_argument("Invalid AAC scale factor band width");
        const double hz = double(offsets[b] + offsets[b + 1]) * rate / (4.0 * length);
        centers.push_back(bark(hz));
        const double reference = double(spectrum_scale) * length / 2.0;
        bands_.push_back({offsets[b],
                          offsets[b + 1],
                          static_cast<float>(reference * reference * quiet_power(hz)),
                          static_cast<float>(hz),
                          0,
                          {}});
    }
    for (std::size_t b = 0; b < bands_.size(); ++b) {
        for (std::size_t source = 0; source < bands_.size(); ++source) {
            const double d = centers[b] - centers[source];
            const double loss = std::abs(d) * (d > 0.0 ? 16.0 : 27.0);
            // Bark 尺度上の中心は昇順なので，寄与が非零の帯域は一続きになる。
            if (loss >= 64.0) continue;
            if (bands_[b].spread.empty()) bands_[b].first_source = source;
            bands_[b].spread.push_back(static_cast<float>(std::pow(10.0, -loss / 10.0)));
        }
    }
}

// 周波数と設定レートだけで決まる倍率は，量子化誤差の見積もりから分離する。
void Analysis::Transform::configure(float kbps, float protection) {
    const float knee = 6500.0f + 110.0f * kbps;
    const float relaxed = std::clamp((knee - 18820.0f) / 10560.0f, 0.0f, 1.0f);
    const float relief = std::exp2(4.0f * std::clamp((112.0f - kbps) / 80.0f, 0.0f, 1.0f)) - 1.0f;
    auto smooth = [](float t) {
        const float x = std::clamp(t, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    const float sustain = protection * std::clamp((kbps - 32.0f) / 20.0f, 0.0f, 1.0f);
    for (auto& band : bands_) {
        const float tilt = std::min(4.0f, (band.center_hz + 1600.0f) / 4000.0f);
        band.tilt = tilt + relaxed * (1.0f - tilt);
        band.taper = 1.0f + relief * smooth((band.center_hz - knee) / 4500.0f);
        if (length_ == hop && sustain > 0) {
            // 長窓は倍音を分離できるので，高域の誤差を早い段階から二重に緩めない。
            // 短窓では過渡音の時間分解能を優先し，従来の周波数配分を保つ。
            const float presence = std::min(2.0f, tilt * std::sqrt(tilt));
            const float rolloff = 1.0f + 2.25f * smooth((band.center_hz - 14500.0f) / 3500.0f);
            band.tilt = std::lerp(band.tilt, presence, sustain);
            band.taper = std::lerp(band.taper, rolloff, sustain);
        }
    }
}

void Analysis::Transform::analyze(std::span<const float> x, std::span<float> spectrum) {
    const unsigned n = length_;
    // 二重長の入力を折り畳み，偶数・逆順の奇数を複素対にして第四種余弦変換を求める。
    auto folded = [&](unsigned k) {
        const float reflected = x[3 * n / 2 - 1 - k];
        return k < n / 2 ? -x[3 * n / 2 + k] - reflected : x[k - n / 2] - reflected;
    };
    for (unsigned j = 0; j < n / 2; ++j)
        work_[j] = std::complex<float>(folded(2 * j), folded(n - 1 - 2 * j)) * before_[j];
    fft_.apply(work_);
    for (unsigned j = 0; j < n / 2; ++j) {
        const auto value = work_[j] * after_[j];
        spectrum[2 * j] = value.real() * spectrum_scale;
        spectrum[n - 1 - 2 * j] = -value.imag() * spectrum_scale;
    }
}

void Analysis::Transform::estimate(std::span<const float> spectrum, std::span<float> thresholds,
                                   std::array<float, 64>& previous, float margin, float onset_limit) const {
    std::array<float, 64> mask_density{};
    std::array<float, 64> band_energy{};
    double total_energy = 0;
    for (std::size_t b = 0; b < bands_.size(); ++b) {
        const auto& band = bands_[b];
        double energy = 0.0, fourth = 0.0;
        for (unsigned bin = band.begin; bin < band.end; ++bin) {
            const double power = double(spectrum[bin]) * spectrum[bin];
            energy += power;
            fourth += power * power;
        }
        const double width = band.end - band.begin;
        // 有効な線スペクトル数を使い，同じエネルギーでも純音より雑音の遮蔽を強くする。
        const double occupied = fourth > 0 ? energy * energy / fourth : 1.0;
        const double noise = std::clamp(2.4 * (occupied - 1.0) / (width - 1.0), 0.0, 1.0);
        mask_density[b] = static_cast<float>(energy / width * (0.001 + noise * noise * 0.034));
        band_energy[b] = static_cast<float>(energy);
        total_energy += energy;
    }

    // 曲全体の音量に依存しない基準を作り，局所閾値の極端な差による配分の偏りを抑える。
    const double reference_density = std::max(1e-20, 0.004 * total_energy / length_);
    for (std::size_t b = 0; b < bands_.size(); ++b) {
        const auto& band = bands_[b];
        double density = 0.0;
        for (std::size_t i = 0; i < band.spread.size(); ++i)
            density += band.spread[i] * mask_density[band.first_source + i];
        const float masked = static_cast<float>(density * (band.end - band.begin));
        const unsigned width = band.end - band.begin;
        const double local_density = std::max(band.quiet_energy, masked) / width;
        // 対数エネルギー上で局所閾値を四分の一，窓全体の基準を四分の三だけ取り込む。
        const double relative = std::sqrt(std::sqrt(local_density / reference_density));
        const float threshold = static_cast<float>(reference_density * relative * width) * band.tilt;
        // 過渡音直前の誤差を抑える。履歴には制限前の値を保存し，打音後まで精度を固定しない。
        float limited = threshold;
        if (previous[b] > 0) {
            const float onset_bound = std::max(onset_limit * previous[b], band_energy[b] * 0.001f);
            limited = std::min(limited, std::max(band.quiet_energy, onset_bound));
        }
        previous[b] = threshold;
        thresholds[b] = std::max(1e-20f, limited * margin * band.taper);
    }
}

Analysis::Analysis(unsigned sample_rate, unsigned channels)
    : sample_rate_(sample_rate), channel_count_(checked_channels(channels)), long_transform_(hop, sample_rate),
      short_transform_(short_hop, sample_rate), history_(channel_count_), prior_threshold_(channel_count_),
      windowed_(2 * hop) {
    make_sine(long_sine_);
    make_sine(short_sine_);
    // 長窓への復帰は無音区間，短い正弦窓，平坦部の順である。短窓への移行には逆順で使う。
    const auto flat =
        std::copy(short_sine_.begin(), short_sine_.end(), transition_sine_.begin() + transition_offset);
    std::fill(flat, transition_sine_.end(), 1.0f);
}

unsigned Analysis::lookahead(unsigned bitrate) const noexcept {
    return transition_offset + (bitrate < 112000u * channel_count_ ? short_hop : 0u);
}

void Analysis::configure(unsigned bitrate) {
    const float kbps = float(bitrate) / (1000.0f * channel_count_);
    // 1 チャンネル当たり 96～112 kb/s で打音の保護を徐々に緩める。
    protection_ = std::clamp((112.0f - kbps) / 16.0f, 0.0f, 1.0f);
    long_transform_.configure(kbps, protection_);
    short_transform_.configure(kbps, protection_);
    const float bits_per_sample = float(bitrate) / (float(sample_rate_) * channel_count_);
    const float extra_db = std::clamp(9.0f * (bits_per_sample - 1.0f), -3.0f, 36.0f);
    margin_ = std::pow(10.0f, -extra_db / 10.0f);
    last_bitrate_ = bitrate;
}

void Analysis::advance_window(bool need_next) noexcept {
    switch (sequence_) {
    case WindowSequence::long_stop:
    case WindowSequence::long_only:
        sequence_ = need_next || upcoming_short_ ? WindowSequence::long_start : WindowSequence::long_only;
        break;
    case WindowSequence::long_start: sequence_ = WindowSequence::eight_short; break;
    case WindowSequence::eight_short:
        sequence_ = upcoming_short_ || need_next ? WindowSequence::eight_short : WindowSequence::long_stop;
        break;
    }
    upcoming_short_ = need_next;
}

AnalysisFrame Analysis::analyze(std::span<const float> current, std::span<const float> next, unsigned bitrate) {
    const unsigned ahead = lookahead(bitrate);
    if (current.size() != hop * channel_count_ || next.size() < ahead * channel_count_ || !bitrate)
        throw std::invalid_argument("Invalid AAC analysis block");
    if (bitrate != last_bitrate_) configure(bitrate);
    const float short_limit = 6.0f - 4.5f * protection_;
    const float long_limit = 6.0f - 4.0f * protection_;
    const auto old = sequence_;
    advance_window(upcoming_attack(current, next, channel_count_, protection_, ahead));
    AnalysisFrame result{sequence_, std::vector<AnalyzedChannel>(channel_count_)};
    // どちらの窓も変換に使う範囲全体を書き換える。窓掛け後の作業領域は各回で再利用する。
    std::array<float, 2 * hop> block{};
    auto& windowed = windowed_;
    result.mask_margin = margin_;
    const bool short_now = sequence_ == WindowSequence::eight_short;

    for (unsigned ch = 0; ch < channel_count_; ++ch) {
        auto& prior = history_[ch];
        std::copy(prior.begin(), prior.end(), block.begin());
        for (unsigned i = 0; i < hop; ++i) {
            prior[i] = sample_value(current[i * channel_count_ + ch]);
            block[hop + i] = prior[i];
        }
        // 低域効果チャンネルは他のチャンネルの過渡音にかかわらず長い正弦窓に固定する。
        const bool lfe = is_lfe(channel_count_, ch);
        if (!lfe && short_now != (old == WindowSequence::eight_short)) prior_threshold_[ch].fill(0);
        auto& out = result.channels[ch];
        if (result.uses_short_window(ch)) {
            for (unsigned w = 0; w < 8; ++w) {
                const unsigned offset = transition_offset + w * short_hop;
                for (unsigned i = 0; i < short_hop; ++i) {
                    windowed[i] = block[offset + i] * short_sine_[i];
                    windowed[short_hop + i] = block[offset + short_hop + i] * short_sine_[short_hop - 1 - i];
                }
                auto spectrum = std::span(out.spectrum).subspan(w * short_hop, short_hop);
                short_transform_.analyze(std::span(windowed).first(2 * short_hop), spectrum);
                short_transform_.estimate(spectrum, std::span(out.error_budget).subspan(w * 64, 64),
                                          prior_threshold_[ch], margin_, short_limit);
            }
        } else {
            const auto& rising = !lfe && sequence_ == WindowSequence::long_stop ? transition_sine_ : long_sine_;
            const auto& falling = !lfe && sequence_ == WindowSequence::long_start ? transition_sine_ : long_sine_;
            for (unsigned i = 0; i < hop; ++i) {
                windowed[i] = block[i] * rising[i];
                windowed[hop + i] = block[hop + i] * falling[hop - 1 - i];
            }
            long_transform_.analyze(windowed, out.spectrum);
            long_transform_.estimate(out.spectrum, out.error_budget, prior_threshold_[ch], margin_, long_limit);
        }
    }
    return result;
}
}
