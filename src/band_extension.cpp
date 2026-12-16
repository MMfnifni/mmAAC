#include "band_extension.hpp"
#include "aac_bits.hpp"
#include "aac_tables.hpp"
#include "bit_writer.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <initializer_list>
#include <numbers>
#include <stdexcept>

namespace mmAAC::codec {
namespace {
constexpr double pi = std::numbers::pi;
constexpr unsigned size = BandExtension::fft_size;
constexpr unsigned frames = BandExtension::block / size;
constexpr int compact_level = 4;
constexpr int compact_coherence = 5;

// SBR の周波数方向の包絡差（1.5 dB 単位）。静かな帯域の直後に鋭いピークが
// あっても削らないように，規格の全差分について符号長順に符号語を組み立てる。
constexpr int max_delta = 60;
constexpr auto envelope_codes = [] {
    std::array<AacCode, 2 * max_delta + 1> table{};
    unsigned codeword = 0;
    auto group = [&](std::uint8_t length, std::initializer_list<int> deltas) {
        codeword <<= 1;
        for (const int delta : deltas) table[max_delta + delta] = {codeword++, length};
    };
    group(2, {0, -1});
    group(3, {1, -2});
    group(4, {-3, 2});
    group(5, {-4, 3});
    group(6, {-5, 4});
    group(7, {-6});
    group(8, {5, -7, 6});
    group(9, {-8, 7, -9});
    group(10, {8, -10});
    group(11, {9, -11, 10, 11});
    group(12, {-12, 12, -13, 13});
    group(13, {14, -14, -15, 15});
    group(14, {16, 17, -16});
    group(15, {-17, -18});
    group(16, {-19, 18, 19, -20, -21});
    group(17, {20, 21, -24, -23, -22, -26});
    group(18, {-28, 22, 23, 25, -41, -25, 26, 27, -30, -27, 24, 28, 44});
    group(19, {-51, -46, -44, -43, -37, -33, -31, -29, 30, 37, 42, 47, 48, -60, -59});
    codeword <<= 1;
    for (auto& entry : table)
        if (!entry.length) entry = {codeword++, 20};
    return table;
}();
static_assert(envelope_codes.back().bits == (1u << 20) - 1);

// PS の左右レベル差・相関の符号語。
constexpr AacCode level_codes[] = {{131067, 17}, {131068, 17}, {131069, 17}, {131066, 17}, {65532, 16}, {32764, 15},
                                   {8189, 13},   {1022, 10},   {510, 9},     {126, 7},     {60, 6},     {29, 5},
                                   {13, 4},      {5, 3},       {0, 1},       {4, 3},       {12, 4},     {28, 5},
                                   {61, 6},      {62, 6},      {254, 8},     {2046, 11},   {8188, 13},  {16380, 14},
                                   {16381, 14},  {32765, 15},  {131070, 17}, {262142, 18}, {262143, 18}};
constexpr AacCode coherence_codes[] = {{16383, 14}, {16382, 14}, {4094, 12}, {1022, 10}, {126, 7},
                                       {30, 5},     {6, 3},      {0, 1},     {2, 2},     {14, 4},
                                       {62, 6},     {254, 8},    {510, 9},   {2046, 11}, {8190, 13}};

struct Power {
    double left{}, right{}, cross{};
    void add(double l, double r, double lr) {
        left += l;
        right += r;
        cross += lr;
    }
    double coherence() const {
        if (left * right < 1e-24) return 1.0;
        return std::clamp(cross / std::sqrt(left * right), -1.0, 1.0);
    }
};
using Spectrum = std::array<Power, size / 2>;

void code(BitWriter& bits, AacCode word) {
    bits.put(word.bits, word.length);
}

template <std::size_t N> int nearest(double value, const double (&steps)[N]) {
    int best = 0;
    for (int i = 1; i < int(N); ++i)
        if (std::abs(value - steps[i]) < std::abs(value - steps[best])) best = i;
    return best;
}

struct Stereo {
    std::array<int, 20> levels{};
    std::array<int, 10> coherence{};
    bool inverted{}, right_anchor{};
    int overall_level{}, overall_coherence{};
};

Stereo analyze_stereo(const Spectrum& spectrum) {
    Stereo result;
    Power all;
    for (const auto& v : spectrum) all.add(v.left, v.right, v.cross);
    result.inverted = all.coherence() < -0.75;
    result.right_anchor = result.inverted && all.right > 4 * all.left;
    // 低域は合成時の細分帯域に合わせ，左右の強さを二十帯域，相関を十帯域で推定する。
    constexpr unsigned end_bin[] = {1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 28, 32, 36, 44, 56, 72, 92, 140, 256};
    constexpr double level_db[] = {0, 2, 4, 7, 10, 14, 18, 25};
    constexpr double correlation[] = {1, .937, .84118, .60092, .36764, 0, -.589, -1};

    const double level = 10 * std::log10((all.left + 1e-5) / (all.right + 1e-5));
    result.overall_level = (level < 0 ? -1 : 1) * nearest(std::abs(level), level_db);
    result.overall_coherence = nearest(all.coherence(), correlation);
    Power pair;
    const double total = all.left + all.right;
    double peak = 0;
    for (unsigned band = 0; band < 20; ++band) {
        Power sum;
        const unsigned begin = band ? end_bin[band - 1] : 0;
        const unsigned end = end_bin[band];
        // 境界線上の成分は隣接する双方へ半分ずつ配分する。
        for (unsigned k = begin; k <= end && k < spectrum.size(); ++k) {
            const double scale = (k == begin || k == end) ? 0.5 : 1;
            const auto& v = spectrum[k];
            sum.add(v.left * scale, v.right * scale, v.cross * scale);
            peak = std::max(peak, v.left + v.right);
        }
        pair.add(sum.left, sum.right, sum.cross);
        const double db = 10 * std::log10((sum.left + 1e-5) / (sum.right + 1e-5));
        result.levels[band] = (db < 0 ? -1 : 1) * nearest(std::abs(db), level_db);
        if (band % 2) {
            // 強い単一成分を無相関化すると，位相差で片側だけが相殺される。
            // 支配的な音の左右差は主にレベル差で表す。
            const double similarity = pair.coherence();
            const double focus =
                similarity < -0.75 ? 0.0 : std::clamp((peak / (total + 1e-12) - 0.03) * 10, 0.0, 1.0);
            if (pair.left + pair.right > 1e-5)
                result.coherence[band / 2] = nearest(std::lerp(similarity, 1.0, focus), correlation);
            pair = {};
            peak = 0;
        }
    }
    return result;
}

void extension_data(BitWriter& out, BitWriter& bits) {
    const auto payload = bits.finish();
    const unsigned length = static_cast<unsigned>(payload.size());
    out.put(std::min(length, 15u), 4);
    if (length >= 15) out.put(length - 15, 8);
    for (auto b : payload) out.put(b, 8);
}

void stereo_data(BitWriter& bits, std::span<const Stereo> stereo, bool phase) {
    BitWriter ps;
    const bool ipd = phase && std::any_of(stereo.begin(), stereo.end(), [](const auto& v) { return v.inverted; });
    ps.put(2, 2);
    ps.put(1, 1);
    // 極低レートで再試行するときだけ音量差を十帯域にまとめる。
    ps.put(1, 1);
    ps.put(phase ? 1 : 0, 3);
    ps.put(1, 1);
    ps.put(0, 3);
    ps.put(ipd, 1);
    ps.put(0, 1);
    ps.put(static_cast<unsigned>(stereo.size()), 2);
    // 各フレーム内の差分だけで完結させ，途中からの再生に対応する。
    for (const auto& v : stereo) {
        ps.put(0, 1);
        int prior = 0;
        for (unsigned i = 0; i < v.levels.size(); i += phase ? 1 : 2) {
            const int value = v.levels[i];
            code(ps, level_codes[14 + value - prior]);
            prior = value;
        }
    }
    for (const auto& v : stereo) {
        ps.put(0, 1);
        int prior = 0;
        for (unsigned i = 0; i < v.coherence.size(); ++i) {
            // 位相差で逆相を指定した帯域は，無相関化の重複を避ける。
            const int value = ipd && v.inverted && i < 5 ? 0 : v.coherence[i];
            code(ps, coherence_codes[7 + value - prior]);
            prior = value;
        }
    }
    if (ipd) {
        BitWriter phase_bits;
        phase_bits.put(0, 2);
        phase_bits.put(1, 1);
        for (const auto& v : stereo) {
            // 十一帯域の左右位相差をまとめて送り，基準側の位相を保つ。
            phase_bits.put(0, 1);
            if (v.inverted)
                phase_bits.put(2, 4);
            else
                phase_bits.put(1, 1);
            phase_bits.put(1023, 10);
            phase_bits.put(0, 1);
            if (v.right_anchor)
                phase_bits.put(15, 5);
            else
                phase_bits.put(1, 1);
            phase_bits.put(1023, 10);
        }
        phase_bits.put(0, 1);
        extension_data(ps, phase_bits);
    }
    extension_data(bits, ps);
}

using High = detail::HighBandPower;
using Segments = std::array<High, frames>;
struct Envelope {
    std::array<int, 10> level{};
    unsigned noise{};
};

Envelope measure(const Segments& segments, unsigned bands, unsigned begin, unsigned length) {
    Envelope result;
    double total = 0, peak = 0;
    for (unsigned k = begin; k < begin + length; ++k) peak = std::max(peak, segments[k].peak);
    for (unsigned band = 0; band < bands; ++band) {
        double sum = 0;
        for (unsigned k = begin; k < begin + length; ++k) sum += segments[k].bands[band];
        total += sum;
        // ハン窓の二乗平均と片側スペクトルの倍率を補正し，合成帯域ごとの電力に直す。
        const double band_power = sum / (length * size * size * 0.375 * 2.0);
        constexpr double energy_scale = 0x1p36 * std::numbers::sqrt2;
        const double steps = 2 * std::log2(std::max(1.0, band_power * energy_scale));
        result.level[band] = std::clamp(int(std::lround(steps)), 0, 63);
    }
    result.noise = total < 1e-8 ? 30u : unsigned(std::lround(6 + 9 * std::sqrt(peak / total)));
    return result;
}

unsigned grid(const Segments& segments) {
    // 四分の一フレームごとに電力を比較し，変動の大きい箇所だけ時間分解能を上げる。
    double energy[frames]{};
    for (unsigned i = 0; i < frames; ++i)
        for (double power : segments[i].bands) energy[i] += power;
    auto varies = [](double a, double b, double ratio) {
        return std::max(a, b) > ratio * (std::min(a, b) + 0.002);
    };
    if (varies(energy[0], energy[1], 7) || varies(energy[2], energy[3], 7)) return 2;
    if (varies(energy[0] + energy[1], energy[2] + energy[3], 4)) return 1;
    return 0;
}

unsigned harmonic_mask(const Segments& segments, unsigned bands) {
    // 高域に孤立した持続音があるときは，複製元の低域が無音でも正弦波を合成できるようにする。
    // 短い打音や広帯域の雑音で笛のような音を足さないよう，四区間すべてで同じピークを要求する。
    const unsigned bin = segments.front().peak_bin;
    for (const auto& s : segments) {
        double total = 0;
        for (double power : s.bands) total += power;
        if (s.peak_bin != bin || s.peak < 0.01 || s.peak < total * 0.45) return 0;
    }
    // 電力を記録した区画内で，合成音の中心が 6 番目と 14 番目のうち近い方を選ぶ。
    const unsigned index = 2 * (bin / 16) + (bin % 16 >= 10);
    return 1u << (2 * bands - 1 - index);
}

void write_envelope(BitWriter& bits, const Envelope& envelope, unsigned bands, int delta_limit) {
    const auto& levels = envelope.level;
    int previous = levels[0];
    if (delta_limit < max_delta) {
        // 差分に使える符号量が小さい場合は包絡全体を代表する高さから始める。
        int sum = 0;
        for (unsigned i = 0; i < bands; ++i) sum += levels[i];
        previous = (sum + int(bands) / 2) / int(bands);
    }
    bits.put(previous, 7);
    for (unsigned i = 1; i < bands; ++i) {
        const int delta = std::clamp(levels[i] - previous, -delta_limit, delta_limit);
        code(bits, envelope_codes[max_delta + delta]);
        previous += delta;
    }
}

std::vector<std::uint8_t> encode_side(const std::array<Segments, 2>& energies, unsigned start, unsigned bands,
                                      unsigned channels, std::span<const Stereo> stereo, unsigned max_grid,
                                      bool phase, int delta_limit = max_delta) {
    BitWriter bits;
    bits.put(13, 4);
    bits.put(1, 1);
    bits.put(0, 1);
    bits.put(start, 4);
    bits.put(15, 4);
    bits.put(0, 5);
    bits.put(1, 1);
    bits.put(0, 1);
    // 等間隔の高域表を二帯域ずつ束ね，雑音床の周波数帯は一つにまとめる。
    bits.put(0, 2);
    bits.put(1, 1);
    bits.put(0, 2);
    bits.put(0, 1);
    if (channels == 2) bits.put(0, 1);
    unsigned counts[2]{};
    std::array<std::array<Envelope, frames>, 2> envelopes{};
    for (unsigned ch = 0; ch < channels; ++ch) {
        const unsigned exponent = std::min(grid(energies[ch]), max_grid);
        const unsigned count = 1u << exponent;
        const unsigned length = frames / count;
        counts[ch] = count;
        bits.put(exponent << 1, 5);
        for (unsigned i = 0; i < count; ++i) envelopes[ch][i] = measure(energies[ch], bands, i * length, length);
    }
    for (unsigned ch = 0; ch < channels; ++ch) bits.put(0, counts[ch] + std::min(2u, counts[ch]));
    for (unsigned ch = 0; ch < channels; ++ch) bits.put(1, 2);
    for (unsigned ch = 0; ch < channels; ++ch)
        for (unsigned n = 0; n < counts[ch]; ++n) write_envelope(bits, envelopes[ch][n], bands, delta_limit);
    for (unsigned ch = 0; ch < channels; ++ch) {
        // 固定格子では包絡数が四つの場合も雑音床は前半と後半の二つである。
        for (unsigned i = 0; i < std::min(2u, counts[ch]); ++i) {
            unsigned value = envelopes[ch][i].noise;
            if (counts[ch] == 4) value = std::min(envelopes[ch][2 * i].noise, envelopes[ch][2 * i + 1].noise);
            bits.put(value, 5);
        }
    }
    for (unsigned ch = 0; ch < channels; ++ch) {
        const unsigned harmonics = delta_limit == max_delta ? harmonic_mask(energies[ch], bands) : 0;
        bits.put(harmonics != 0, 1);
        if (harmonics) bits.put(harmonics, 2 * bands);
    }
    bits.put(!stereo.empty(), 1);
    if (!stereo.empty()) stereo_data(bits, stereo, phase);
    return bits.finish();
}
}

BandExtension::BandExtension(unsigned rate, unsigned channels, bool stereo_parameters, unsigned bitrate)
    : channels_(channels), ps_(stereo_parameters) {
    if ((channels != 1 && channels != 2) || (ps_ && channels != 2))
        throw std::invalid_argument("Invalid SBR channel count.");
    // 開始周波数の番号は出力周波数ごとに異なる。終端は開始帯域の三倍までとする。
    switch (rate) {
    case 16000:
        first_band_ = 24;
        start_code_ = 8;
        break;
    case 22050:
    case 24000:
    case 32000:
        first_band_ = 20;
        start_code_ = 8;
        break;
    case 44100:
        first_band_ = 16;
        start_code_ = 7;
        break;
    case 48000:
        first_band_ = 16;
        start_code_ = 8;
        break;
    case 64000:
        first_band_ = 12;
        start_code_ = 5;
        break;
    case 88200:
    case 96000:
        first_band_ = 12;
        start_code_ = 7;
        break;
    default: throw std::invalid_argument("Invalid SBR sample rate.");
    }
    last_band_ = std::min(64u, 3 * first_band_);
    const unsigned available = static_cast<unsigned>(std::uint64_t(bitrate) * block / (rate * 8));
    // 充填要素は 15 バイト目から長さ欄が一バイト増える。短窓でも収まる方を選ぶ。
    const unsigned core_channels = ps_ ? 1 : channels_;
    auto capacity = [&](unsigned limit) {
        const auto overhead = minimum_packet_bits(core_channels, false, true, limit) / 8 - limit;
        return available > overhead ? std::min(limit, available - overhead) : 0u;
    };
    side_ceiling_ = bitrate ? std::max(capacity(14), capacity(269)) : 269;
    side_limit_ = std::min(side_ceiling_, bitrate ? std::clamp(available / 4, 18u, 150u) : 48u);
    // 無音時の包絡だけで可否を判定すると，左右差の大きい区間で途中停止し得る。
    // 最小構成の包絡と最も長い符号を必要とする左右差を起動時に一度だけ試す。
    Stereo minimal;
    minimal.levels.fill(compact_level);
    minimal.coherence.fill(compact_coherence);
    const auto side = encode_side({}, start_code_, (last_band_ - first_band_) / 4, core_channels,
                                  {&minimal, ps_ ? 1u : 0u}, 0, false, 0);
    if (side.size() > side_ceiling_) throw std::invalid_argument("Bitrate too low for this format.");
    for (unsigned i = 0; i < size; ++i) window_[i] = float(0.5 - 0.5 * std::cos(2 * pi * (i + 0.5) / size));
    // 対称な低域通過フィルタの片側を保持する。直流の利得を一にそろえる。
    const double cutoff = (first_band_ + 1.5) / 128.0;
    double norm = 0;
    for (unsigned i = 0; i <= filter_delay; ++i) {
        const double sinc = i ? std::sin(2 * pi * cutoff * i) / (pi * i) : 2 * cutoff;
        const double a = pi * i / filter_delay;
        kernel_[i] = float(sinc * (0.42 + 0.5 * std::cos(a) + 0.08 * std::cos(2 * a)));
        norm += kernel_[i] * (i ? 2 : 1);
    }
    for (auto& coeff : kernel_) coeff /= static_cast<float>(norm);
}

std::vector<std::uint8_t> BandExtension::split(std::span<const float> source, std::span<float> low) {
    const unsigned count = ps_ ? 1 : channels_;
    if (source.size() != block * channels_ || low.size() != block / 2 * count)
        throw std::invalid_argument("Invalid SBR block length.");
    constexpr unsigned tail = 2 * filter_delay;
    std::array<Power, frames> energy{};
    for (unsigned i = 0; i < block; ++i) {
        for (unsigned ch = 0; ch < channels_; ++ch) {
            const float x = source[i * channels_ + ch];
            history_[ch][tail + i] = std::isfinite(x) ? std::clamp(x, -8.0f, 8.0f) : 0.0f;
        }
        if (ps_) {
            const double l = history_[0][tail + i], r = history_[1][tail + i];
            energy[i / size].add(l * l, r * r, l * r);
        }
    }
    std::array<Spectrum, 2> halves{};
    std::array<Segments, 2> energies{};
    auto& work = work_;
    // 左右を複素数の実部と虚部に詰め，共役対称性を使って一度の変換で分離する。
    for (unsigned frame = 0; frame < frames; ++frame) {
        // 合成フィルタの群遅延に合わせて分析窓をずらし，境界をまたぐ原音を引き継ぐ。
        const unsigned offset = frame ? 0 : spectrum_delay;
        for (unsigned i = 0; i < offset; ++i) work[i] = spectrum_tail_[i] * window_[i];
        for (unsigned i = offset; i < size; ++i) {
            const auto pos = tail + frame * size + i - spectrum_delay;
            work[i] = {history_[0][pos] * window_[i], history_[1][pos] * window_[i]};
        }
        fft_.apply(work);
        std::array<High, 2> now{};
        for (unsigned k = ps_ ? 0 : 4 * first_band_; k < (ps_ ? size / 2 : 4 * last_band_); ++k) {
            const auto mirror = std::conj(work[(size - k) % size]);
            const auto l = (work[k] + mirror) * 0.5f;
            const auto r = (work[k] - mirror) * std::complex<float>(0, -0.5f);
            const double left = std::norm(l), right = std::norm(r);
            if (ps_) halves[frame / 2][k].add(left, right, std::real(l * std::conj(r)));
            if (k < 4 * first_band_ || k >= 4 * last_band_) continue;
            const unsigned index = (k - 4 * first_band_) / 16;
            for (unsigned ch = 0; ch < count; ++ch) {
                const double power = ps_ ? (left + right) * 0.5 : ch ? right : left;
                now[ch].bands[index] += power;
                if (power > now[ch].peak) {
                    now[ch].peak = power;
                    now[ch].peak_bin = k - 4 * first_band_;
                }
            }
        }
        for (unsigned ch = 0; ch < count; ++ch) {
            energies[ch][frame] = previous_high_[ch];
            previous_high_[ch] = now[ch];
        }
    }
    for (unsigned i = 0; i < spectrum_delay; ++i) {
        const auto pos = tail + block - spectrum_delay + i;
        spectrum_tail_[i] = {history_[0][pos], history_[1][pos]};
    }
    Stereo single;
    std::array<Stereo, 2> stereo{};
    std::span<const Stereo> parameters;
    if (ps_) {
        // 逆相では右の符号を反転してから和をとり，左右の強さが違っても音量を保つ。
        for (unsigned frame = 0; frame < frames; ++frame) {
            const auto& e = energy[frame];
            const double share = std::clamp(2.5 + 5 * e.coherence(), -1.0, 1.0);
            // 片側の弱い逆相は強い側を基準とし，減衰や過大なゲインを防ぐ。
            const bool right_anchor = e.right > 4 * e.left;
            const double strong = right_anchor ? e.right : e.left;
            const double other = right_anchor ? e.left : e.right;
            const double power = strong + share * share * other + 2 * share * e.cross;
            const double gain = std::sqrt((e.left + e.right + 1e-16) / (2 * power + 4e-16));
            const float main = float(std::min(1.5, gain)), side = float(main * share);
            const float left = right_anchor ? side : main, right = right_anchor ? main : side;
            if (!started_) {
                left_gain_ = left;
                right_gain_ = right;
            }
            for (unsigned i = 0; i < size; ++i) {
                const float t = std::min(1.0f, float(i) / 96);
                const auto pos = tail + frame * size + i;
                history_[0][pos] = history_[0][pos] * std::lerp(left_gain_, left, t) +
                                   history_[1][pos] * std::lerp(right_gain_, right, t);
            }
            left_gain_ = left;
            right_gain_ = right;
            started_ = e.left + e.right > 1e-14;
        }
        Power pair[2]{};
        for (unsigned i = 0; i < frames; ++i) pair[i / 2].add(energy[i].left, energy[i].right, energy[i].cross);
        auto balance = [](const Power& p) { return (p.left - p.right) / (p.left + p.right + 1e-12); };
        const bool change = std::abs(balance(pair[0]) - balance(pair[1])) > 0.55 ||
                            std::abs(pair[0].coherence() - pair[1].coherence()) > 1.0;
        if (change) {
            for (unsigned i = 0; i < 2; ++i) stereo[i] = analyze_stereo(halves[i]);
            parameters = stereo;
        }
        for (unsigned k = 0; k < size / 2; ++k) {
            const auto& v = halves[1][k];
            halves[0][k].add(v.left, v.right, v.cross);
        }
        single = analyze_stereo(halves[0]);
        if (!change) parameters = {&single, 1};
    }
    for (unsigned ch = 0; ch < count; ++ch) {
        auto& signal = history_[ch];
        for (unsigned i = 0; i < block / 2; ++i) {
            const unsigned center = 2 * i + filter_delay;
            float sum = kernel_[0] * signal[center];
            for (unsigned j = 1; j <= filter_delay; ++j)
                sum += kernel_[j] * (signal[center - j] + signal[center + j]);
            low[i * count + ch] = sum;
        }
        std::copy_n(signal.begin() + block, tail, signal.begin());
    }
    // 低レートで付加情報が膨らむ場合は時間分割を減らして低域の符号量を確保する。
    const unsigned bands = (last_band_ - first_band_) / 4;
    auto result = encode_side(energies, start_code_, bands, count, parameters, 2, true);
    if (result.size() <= side_limit_) return result;
    const unsigned exponent = std::max(grid(energies[0]), grid(energies[1]));
    if (parameters.size() > 1 || exponent == 2) {
        if (ps_) parameters = {&single, 1};
        result = encode_side(energies, start_code_, bands, count, parameters, 1, true);
    }
    if (result.size() > side_limit_ && exponent)
        result = encode_side(energies, start_code_, bands, count, parameters, 0, true);
    if (result.size() <= side_ceiling_) return result;
    // 特に低い固定レートで一フレームに収まらないときだけ左右差と相関を全帯域で共有する。
    single.levels.fill(single.overall_level);
    single.coherence.fill(single.overall_coherence);
    for (int limit : {6, 3, 0}) {
        if (!limit) {
            // 最小の符号量では逆相指定を無相関に寄せ，左右差の段階を制限する。
            single.levels.fill(std::clamp(single.overall_level, -compact_level, compact_level));
            single.coherence.fill(std::min(single.overall_coherence, compact_coherence));
        }
        result = encode_side(energies, start_code_, bands, count, parameters, 0, false, limit);
        if (result.size() <= side_ceiling_) break;
    }
    return result;
}
}
