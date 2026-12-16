#include "bit_writer.hpp"
#include "aac_bits.hpp"
#include "aac_tables.hpp"
#include "analysis.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mmAAC::codec {
namespace {

constexpr unsigned noise_book = 13;
constexpr unsigned largest_coefficient = 8191;

struct Group {
    unsigned start, length;
};
struct Choice {
    int scale{};
    unsigned book{}, bits{}, rate{};
    double loss{}, envelope_delta{};
};
struct Band {
    unsigned begin, end;
    float peak_power{};
    int minimum_scale{}, zero_scale{};
    double weight{}, energy{}, activity{}, envelope{};
    bool compare_envelope{};
    std::vector<Choice> choices;
    std::size_t selected{};
    bool omit{}, noise_like{};
    int scale{};
    unsigned book{}, spectral_bits{};
};
struct Channel {
    std::array<float, 1024> power{};
    std::array<float, 1024> magnitude{};
    std::array<bool, 1024> negative{};
    std::array<std::int16_t, 1024> quantized{};
    std::vector<Band> bands;
    unsigned gain{};
};
enum ElementType : unsigned { single_channel = 0, channel_pair = 1, low_frequency = 3 };
struct Route {
    ElementType type;
    unsigned tag, left, right;
};
struct Element {
    Route route{};
    std::vector<std::uint8_t> ms;
    unsigned max_sfb{}, ms_mode{}, first_ms{}, first_lr{};
};
struct Windows {
    WindowSequence sequence;
    unsigned bands{};
    std::vector<Group> groups;
};
struct Packet : Windows {
    Windows lfe;
    std::vector<Channel> channels;
    std::vector<Element> elements;
    std::vector<std::uint8_t> extension;
};

std::span<const Route> layout(std::size_t channels, bool quad) {
    // 入力は WAVE のチャンネル順，出力は AAC の要素順である。最小符号量の見積もりにも同じ表を使う。
    static constexpr Route front{channel_pair, 0, 0, 1};
    static constexpr Route center{single_channel, 0, 2, 2};
    static constexpr Route lfe{low_frequency, 0, 3, 3};
    static constexpr Route mono[] = {{single_channel, 0, 0, 0}};
    static constexpr Route stereo[] = {front};
    static constexpr Route three[] = {center, front};
    static constexpr Route four[] = {center, front, {single_channel, 1, 3, 3}};
    static constexpr Route corners[] = {front, {channel_pair, 1, 2, 3}};
    static constexpr Route five[] = {center, front, {channel_pair, 1, 3, 4}};
    static constexpr Route surround[] = {center, front, {channel_pair, 1, 4, 5}, lfe};
    static constexpr Route wide[] = {center, front, {channel_pair, 1, 6, 7}, {channel_pair, 2, 4, 5}, lfe};
    if (quad) {
        if (channels != 4) throw std::invalid_argument("Invalid quad layout");
        return corners;
    }
    switch (channels) {
    case 1: return mono;
    case 2: return stereo;
    case 3: return three;
    case 4: return four;
    case 5: return five;
    case 6: return surround;
    case 8: return wide;
    default: throw std::invalid_argument("AAC channel layout");
    }
}

constexpr unsigned max_fill_bytes = 269;
constexpr unsigned byte_aligned(unsigned bits) {
    return (bits + 7) / 8 * 8;
}

void prepare_band(Channel& ch, unsigned index, unsigned begin, std::span<const float> signal, double threshold,
                  double stereo_weight, bool allow_noise) {
    auto& b = ch.bands[index];
    // 前のフレームで確保した候補配列を引き継ぎ，帯域ごとのメモリ確保を避ける。
    auto choices = std::move(b.choices);
    b = Band{};
    b.choices = std::move(choices);
    b.choices.clear();
    b.begin = begin;
    b.end = begin + static_cast<unsigned>(signal.size());
    double maximum = 0, fourth_sum = 0;
    for (std::size_t i = 0; i < signal.size(); ++i) {
        const float x = std::abs(signal[i]);
        const float root = std::sqrt(x);
        ch.negative[begin + i] = signal[i] < 0;
        ch.power[begin + i] = root * std::sqrt(root);
        b.peak_power = std::max(b.peak_power, ch.power[begin + i]);
        ch.magnitude[begin + i] = x;
        b.energy += double(x) * x;
        if (allow_noise) {
            const double power = double(x) * x;
            fourth_sum += power * power;
        }
        maximum = std::max(maximum, static_cast<double>(x));
    }
    b.omit = !std::isfinite(threshold) || maximum == 0;
    if (!b.omit) {
        // 誤差の絶対量と，帯域ごとのマスキング閾値を併用して割当の偏りを抑える。
        b.weight = stereo_weight / std::pow(std::max(1e-20, threshold / signal.size()), 0.38);
        // 正規化入力の約 −78 dBFS に相当する基準以下では，微小な残響を雑音化しない。
        constexpr double noise_floor = (32768.0 * 1024.0) * (32768.0 * 1024.0) * 1.58489319e-8;
        if (allow_noise && signal.size() >= 8 && b.energy > noise_floor) {
            // 分散の広がりと最大線の割合を調べ，明瞭な倍音を雑音に置き換えないようにする。
            const double occupancy = b.energy * b.energy / (signal.size() * fourth_sum);
            b.noise_like = occupancy >= 0.21 && maximum * maximum / b.energy <= std::max(0.16, 3.5 / signal.size());
        }
        const double peak_scale = 100.0 + 4 * std::log2(maximum);
        b.zero_scale = std::clamp(static_cast<int>(std::ceil(peak_scale + 4.0)), 0, 255);
        b.minimum_scale = std::clamp(
            static_cast<int>(std::ceil(peak_scale - (16.0 / 3.0) * std::log2(double(largest_coefficient)))), 0,
            255);
    }
}

void group_bands(Packet& p, const AnalysisFrame& frame, unsigned rate) {
    p.sequence = frame.sequence;
    const bool short_window = frame.sequence == WindowSequence::eight_short;
    const auto swb = scalefactor_bands(rate, short_window);
    if (swb.size() < 2) throw std::invalid_argument("AAC sample rate");
    p.bands = static_cast<unsigned>(swb.size() - 1);
    if (short_window)
        p.groups = {{0, 2}, {2, 2}, {4, 2}, {6, 2}};
    else
        p.groups = {{0, 1}};
    const auto long_swb = scalefactor_bands(rate, false);
    p.lfe = {WindowSequence::long_only,
             static_cast<unsigned>(std::lower_bound(long_swb.begin(), long_swb.end(), lfe_bins) - long_swb.begin()),
             {{0, 1}}};
    const auto routes = layout(frame.channels.size(), frame.quad);
    p.channels.resize(frame.channels.size());
    p.elements.resize(routes.size());
    p.extension = frame.extension;
    for (std::size_t slot = 0; slot < routes.size(); ++slot) {
        auto& element = p.elements[slot];
        const auto& route = routes[slot];
        element.route = route;
        const bool pair = route.type == channel_pair;
        const bool lfe = route.type == low_frequency;
        const auto& windows = lfe ? p.lfe : static_cast<const Windows&>(p);
        const auto offsets = lfe ? long_swb : swb;
        const auto& left = frame.channels[route.left];
        const auto& right = frame.channels[route.right];
        const auto band_count = windows.bands * windows.groups.size();
        p.channels[route.left].bands.resize(band_count);
        if (pair) {
            p.channels[route.right].bands.resize(band_count);
            element.ms.clear();
            element.ms.reserve(band_count);
            element.first_ms = element.first_lr = windows.bands;
        }
        unsigned begin = 0, index = 0;
        for (auto group : windows.groups) {
            for (unsigned b = 0; b < windows.bands; ++b) {
                std::array<float, 1024> x, y;
                unsigned size = 0;
                double ex = 0, ey = 0, xy = 0, tx = 0, ty = 0;
                for (unsigned w = group.start; w < group.start + group.length; ++w) {
                    tx += left.error_budget[w * 64 + b];
                    ty += right.error_budget[w * 64 + b];
                    for (unsigned k = offsets[b]; k < offsets[b + 1]; ++k) {
                        x[size] = lfe && k >= lfe_bins ? 0.0f : left.spectrum[w * 128 + k];
                        y[size] = right.spectrum[w * 128 + k];
                        ex += double(x[size]) * x[size];
                        ey += double(y[size]) * y[size];
                        xy += double(x[size]) * y[size];
                        ++size;
                    }
                }
                // 左右の一方だけを鳴らす音は独立に保ち，相関の強い帯域を和差表現にする。
                const bool ms =
                    pair && std::isfinite(tx) && std::isfinite(ty) && std::abs(2 * xy) > 0.72 * (ex + ey);
                if (pair) {
                    element.ms.push_back(ms);
                    // 窓群を通して各方式が初めて現れる帯域を一度だけ記録する。
                    auto& first = ms ? element.first_ms : element.first_lr;
                    first = std::min(first, b);
                }
                if (ms) {
                    const double a = std::sqrt(std::max(0.0, ex + ey + 2 * xy));
                    const double bside = std::sqrt(std::max(0.0, ex + ey - 2 * xy));
                    const double allowance = std::min(tx, ty);
                    tx = allowance * a / (a + bside);
                    ty = allowance * bside / (a + bside);
                    for (unsigned i = 0; i < size; ++i) {
                        const float mid = 0.5f * (x[i] + y[i]);
                        y[i] = 0.5f * (x[i] - y[i]);
                        x[i] = mid;
                    }
                }
                const bool noise = !ms && !lfe && p.sequence == WindowSequence::long_only &&
                                   (offsets[b] + offsets[b + 1]) * rate >= 3500u * 4096;
                prepare_band(p.channels[route.left], index, begin, {x.data(), size}, tx, ms ? 2.0 : 1.0, noise);
                if (pair)
                    prepare_band(p.channels[route.right], index, begin, {y.data(), size}, ty, ms ? 2.0 : 1.0,
                                 noise);
                ++index;
                begin += size;
            }
        }
    }
}

// 量子化幅を比較する段階では，ハフマン符号自体を作らず，必要なビット数だけを調べる。
struct Quantizer {
    struct Magnitude {
        float restored;
        unsigned escaped;
    };
    std::array<float, 256> gain{}, inverse{};
    std::array<Magnitude, largest_coefficient + 1> powers{};
    std::array<std::array<unsigned, 169>, 5> lengths{};
    std::array<unsigned, 289> escape_lengths{};

    Quantizer() {
        for (int i = 0; i < 256; ++i) {
            gain[i] = std::exp2((100 - i) * (3.0f / 16.0f));
            inverse[i] = std::exp2((i - 100) * 0.25f);
        }
        for (unsigned i = 1; i < powers.size(); ++i) {
            // 符号帳 11 では下位八ビットを添字，上位を正負と拡張部の合計長に使う。
            const unsigned extra = i < 16 ? 0 : 2 * (std::bit_width(i) - 1) - 3;
            powers[i] = {float(i * std::cbrt(double(i))), std::min(i, 16u) | ((1 + extra) << 8)};
        }
        for (unsigned book = 1; book <= 9; book += 2) {
            const auto a = spectral_codes(book), b = spectral_codes(book + 1);
            const unsigned radix = book <= 3 ? 3 : book == 5 ? 9 : book == 7 ? 8 : 13;
            for (unsigned i = 0; i < a.size(); ++i) {
                unsigned signs = 0;
                if (book != 1 && book != 5)
                    for (unsigned v = i; v; v /= radix) signs += (v % radix) != 0;
                // 一帯域は最大 1024 係数で，どちらの合計長も十六ビットに収まる。
                lengths[book / 2][i] = (a[i].length + signs) | ((b[i].length + signs) << 16);
            }
        }
        const auto codes = spectral_codes(11);
        for (unsigned i = 0; i < codes.size(); ++i) escape_lengths[i] = codes[i].length;
    }
};

const Quantizer& quantizer() {
    static const Quantizer table;
    return table;
}

int quantize(float power, float gain) {
    return static_cast<int>(std::min(float(largest_coefficient), power * gain + 0.4054f));
}

// 同じ基数・次元の二つの符号帳を一度に評価する。帯域幅は常に四の倍数である。
template <unsigned Kind>
Choice measure(const Quantizer& table, const Channel& ch, const Band& band, int scale, float gain) {
    const float inverse = table.inverse[scale];
    double error = 0, reconstructed_energy = 0;
    auto digit = [&](unsigned i) -> unsigned {
        const int a = quantize(ch.power[i], gain);
        const auto& p = table.powers[a];
        const double reconstructed = p.restored * inverse;
        const double delta = ch.magnitude[i] - reconstructed;
        error += delta * delta;
        if (band.compare_envelope) reconstructed_energy += reconstructed * reconstructed;
        if constexpr (Kind == 11) {
            return p.escaped;
        } else if constexpr (Kind == 1 || Kind == 5) {
            constexpr int center = Kind == 1 ? 1 : 4;
            return static_cast<unsigned>(center + (ch.negative[i] ? -a : a));
        } else {
            return static_cast<unsigned>(a);
        }
    };
    unsigned bits = 0;
    constexpr unsigned width = Kind <= 3 ? 4 : 2;
    for (unsigned i = band.begin; i < band.end; i += width) {
        const unsigned a = digit(i), b = digit(i + 1);
        if constexpr (Kind == 11) {
            bits += table.escape_lengths[(a & 255) * 17 + (b & 255)] + (a >> 8) + (b >> 8);
        } else if constexpr (width == 4) {
            const unsigned c = digit(i + 2), d = digit(i + 3);
            bits += table.lengths[Kind / 2][((a * 3 + b) * 3 + c) * 3 + d];
        } else {
            constexpr unsigned radix = Kind == 5 ? 9 : Kind == 7 ? 8 : 13;
            bits += table.lengths[Kind / 2][a * radix + b];
        }
    }
    unsigned book = Kind;
    if constexpr (Kind != 11) {
        const unsigned alternate = bits >> 16;
        bits &= 65535;
        if (alternate < bits) {
            ++book;
            bits = alternate;
        }
    }
    if (!band.compare_envelope) return {scale, book, bits, bits + 7, error, 0};
    const double ratio = std::clamp(reconstructed_energy / band.energy, 0.01, 100.0);
    return {scale, book, bits, bits + 7, error, std::log10(ratio)};
}

Choice trial(const Channel& ch, const Band& band, int scale) {
    const auto& table = quantizer();
    const float gain = table.gain[scale];
    // 量子化は単調なので，最大値一個で使用可能な符号帳を決められる。
    const int peak = quantize(band.peak_power, gain);
    if (!peak) return {scale, 0, 0, 0, band.energy, 2.0};
    if (peak <= 1) return measure<1>(table, ch, band, scale, gain);
    if (peak <= 2) return measure<3>(table, ch, band, scale, gain);
    if (peak <= 4) return measure<5>(table, ch, band, scale, gain);
    if (peak <= 7) return measure<7>(table, ch, band, scale, gain);
    if (peak <= 12) return measure<9>(table, ch, band, scale, gain);
    return measure<11>(table, ch, band, scale, gain);
}

// 採用したスケールだけを再量子化し，試行時の誤差計算と符号長集計を省く。
void reconstruct(Channel& ch, const Band& band, int scale) {
    const float gain = quantizer().gain[scale];
    for (unsigned i = band.begin; i < band.end; ++i) {
        const int a = quantize(ch.power[i], gain);
        ch.quantized[i] = static_cast<std::int16_t>(ch.negative[i] ? -a : a);
    }
}

// 各符号帳の辞書添字は，組を構成する係数を左から基数展開した値である。
template <unsigned Kind> void spectral(std::span<const std::int16_t> q, unsigned book, BitWriter& writer) {
    const auto codes = spectral_codes(book);
    constexpr bool sign_in_code = Kind == 1 || Kind == 5;
    constexpr unsigned dimension = Kind <= 3 ? 4 : 2;
    constexpr unsigned radix = Kind <= 3 ? 3 : Kind == 5 ? 9 : Kind == 7 ? 8 : Kind == 9 ? 13 : 17;
    for (std::size_t i = 0; i < q.size(); i += dimension) {
        unsigned index = 0, sign_bits = 0, signs = 0;
        for (unsigned j = 0; j < dimension; ++j) {
            const int v = q[i + j];
            if constexpr (sign_in_code) {
                index = index * radix + static_cast<unsigned>(v + int(radix / 2));
            } else {
                const unsigned a = static_cast<unsigned>(std::abs(v));
                index = index * radix + (Kind == 11 ? std::min(a, 16u) : a);
                if (a) {
                    signs = (signs << 1) | (v < 0);
                    ++sign_bits;
                }
            }
        }
        const auto code = codes[index];
        writer.put((code.bits << sign_bits) | signs, code.length + sign_bits);
        if constexpr (Kind == 11) {
            for (unsigned j = 0; j < 2; ++j) {
                const unsigned a = static_cast<unsigned>(std::abs(q[i + j]));
                if (a < 16) continue;
                const unsigned exponent = std::bit_width(a) - 1;
                const unsigned prefix = exponent - 4;
                writer.put((1u << (prefix + 1)) - 2, prefix + 1);
                writer.put(a - (1u << exponent), exponent);
            }
        }
    }
}

void code_band(std::span<const std::int16_t> q, unsigned book, BitWriter& writer) {
    switch (book) {
    case 1:
    case 2: return spectral<1>(q, book, writer);
    case 3:
    case 4: return spectral<3>(q, book, writer);
    case 5:
    case 6: return spectral<5>(q, book, writer);
    case 7:
    case 8: return spectral<7>(q, book, writer);
    case 9:
    case 10: return spectral<9>(q, book, writer);
    case 11: return spectral<11>(q, book, writer);
    }
}

void alternatives(const Channel& ch, Band& b, int center, double noise_cost) {
    auto& candidates = b.choices;
    candidates.reserve(36);
    candidates.push_back({100, 0, 0, 0, b.energy, 2.0});
    if (b.noise_like) {
        const int amplitude = std::clamp(static_cast<int>(std::lround(2 * std::log2(b.energy))), -100, 155);
        candidates.push_back({amplitude, noise_book, 0, 8, noise_cost * b.energy});
    }
    if (!b.omit && b.minimum_scale < b.zero_scale) {
        // 符号量と信号の大きさから予測した範囲は一段ずつ調べる。
        // 予測から外れる純音や残響のため，その外側も両端まで粗く走査する。
        const int span = b.zero_scale - b.minimum_scale;
        center = std::clamp(center, 1, span);
        for (int distance = 1;;) {
            const auto candidate = trial(ch, b, b.zero_scale - distance);
            if (candidate.book) candidates.push_back(candidate);
            if (distance == span) break;
            const int offset = std::abs(distance - center);
            const int step = offset <= 5 ? 1 : offset <= 11 ? 2 : offset <= 23 ? 4 : 9;
            distance = std::min(span, distance + step);
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const Choice& a, const Choice& d) {
        return a.rate != d.rate ? a.rate < d.rate : a.scale < d.scale;
    });
}

// 包絡と波形の誤差をまとめ，符号量に対して有利な候補に絞る。
void prune(Band& b, double mix) {
    const double weight = mix * b.activity * b.envelope;
    auto& list = b.choices;
    std::size_t kept = 0;
    for (auto c : list) {
        c.loss = (c.loss + weight * c.envelope_delta * c.envelope_delta) * b.weight;
        if (kept && c.loss >= list[kept - 1].loss) continue;
        if (kept && c.rate == list[kept - 1].rate) --kept;
        // 誤差と符号量の下側凸包を配列の先頭に詰め，採用されない候補を除く。
        while (kept >= 2) {
            const auto& a = list[kept - 2];
            const auto& m = list[kept - 1];
            if ((a.loss - m.loss) * (c.rate - m.rate) > (m.loss - c.loss) * (m.rate - a.rate)) break;
            --kept;
        }
        list[kept++] = c;
    }
    list.resize(kept);
    b.selected = kept - 1;
}

bool choose(Channel& ch, double lambda) {
    bool changed = false;
    int previous = -1;
    ch.gain = 100;
    for (auto& b : ch.bands) {
        // 凸包の傾きは単調である。二分探索の前回の選択点から隣へ動かす。
        const auto better = [&](std::size_t i) {
            const auto& a = b.choices[i - 1];
            const auto& c = b.choices[i];
            return a.loss - c.loss > lambda * (c.rate - a.rate);
        };
        auto& position = b.selected;
        const auto before = position;
        while (position && !better(position)) --position;
        while (position + 1 < b.choices.size() && better(position + 1)) ++position;
        changed |= position != before;
        Choice selected = b.choices[position];
        if (selected.book && selected.book != noise_book) {
            int scale = selected.scale;
            if (previous >= 0) scale = std::clamp(scale, std::max(0, previous - 60), std::min(255, previous + 60));
            if (scale != selected.scale) selected = trial(ch, b, scale);
        }
        b.book = selected.book;
        b.scale = selected.scale;
        b.spectral_bits = selected.bits;
        if (b.book && b.book != noise_book) {
            if (previous < 0) ch.gain = static_cast<unsigned>(b.scale);
            previous = b.scale;
        }
    }
    return changed;
}

void find_limits(Packet& p) {
    for (auto& e : p.elements) {
        const auto& windows = e.route.type == low_frequency ? p.lfe : static_cast<const Windows&>(p);
        e.max_sfb = 0;
        // 最上位の非零帯域より下は，別の窓群でも確認する必要がない。
        for (unsigned g = 0; g < windows.groups.size() && e.max_sfb < windows.bands; ++g) {
            for (unsigned end = windows.bands; end > e.max_sfb; --end) {
                const auto i = g * windows.bands + end - 1;
                if (p.channels[e.route.left].bands[i].book || p.channels[e.route.right].bands[i].book) {
                    e.max_sfb = end;
                    break;
                }
            }
        }
        if (e.route.type == channel_pair) e.ms_mode = e.max_sfb <= e.first_ms ? 0 : e.max_sfb <= e.first_lr ? 2 : 1;
    }
}

struct Counter {
    unsigned count{};
    void put(unsigned, unsigned width) { count += width; }
};

template <class Writer> void window_info(Writer& w, const Windows& p, unsigned max_sfb) {
    w.put(0, 1);
    w.put(static_cast<unsigned>(p.sequence), 2);
    w.put(0, 1);
    if (p.sequence == WindowSequence::eight_short) {
        w.put(max_sfb, 4);
        unsigned grouping = 0;
        for (auto g : p.groups)
            for (unsigned k = 1; k < g.length; ++k) grouping |= 1u << (7 - g.start - k);
        w.put(grouping, 7);
    } else {
        w.put(max_sfb, 6);
        w.put(0, 1);
    }
}

template <bool Write, class Writer>
void individual(Writer& w, const Windows& p, const Channel& ch, unsigned max_sfb, bool common) {
    w.put(ch.gain, 8);
    if (!common) window_info(w, p, max_sfb);
    const unsigned length_bits = p.sequence == WindowSequence::eight_short ? 3 : 5;
    const unsigned escape = (1u << length_bits) - 1;
    for (unsigned g = 0; g < p.groups.size(); ++g) {
        const unsigned base = g * p.bands;
        unsigned b = 0;
        while (b < max_sfb) {
            const auto book = ch.bands[base + b].book;
            const unsigned start = b++;
            while (b < max_sfb && ch.bands[base + b].book == book) ++b;
            w.put(book, 4);
            unsigned length = b - start;
            while (length >= escape) {
                w.put(escape, length_bits);
                length -= escape;
            }
            w.put(length, length_bits);
        }
    }
    int previous = static_cast<int>(ch.gain);
    int noise_scale = previous - 90;
    bool first_noise = true;
    const auto sf = scalefactor_codes();
    for (unsigned g = 0; g < p.groups.size(); ++g)
        for (unsigned b = 0; b < max_sfb; ++b) {
            const auto& band = ch.bands[g * p.bands + b];
            if constexpr (!Write) w.count += band.spectral_bits;
            if (!band.book) continue;
            if (band.book == noise_book) {
                // 雑音の振幅は量子化係数の利得と独立に差分符号化する。
                if (first_noise) {
                    const int difference = std::clamp(band.scale - noise_scale, -256, 255);
                    w.put(static_cast<unsigned>(difference + 256), 9);
                    noise_scale += difference;
                    first_noise = false;
                } else {
                    const int difference = std::clamp(band.scale - noise_scale, -60, 60);
                    const auto code = sf[difference + 60];
                    w.put(code.bits, code.length);
                    noise_scale += difference;
                }
                continue;
            }
            const auto code = sf[band.scale - previous + 60];
            w.put(code.bits, code.length);
            previous = band.scale;
        }
    w.put(0, 3);
    if constexpr (Write) {
        for (unsigned g = 0; g < p.groups.size(); ++g)
            for (unsigned b = 0; b < max_sfb; ++b) {
                const auto& band = ch.bands[g * p.bands + b];
                if (band.book)
                    code_band(std::span(ch.quantized).subspan(band.begin, band.end - band.begin), band.book, w);
            }
    }
}

template <bool Write, class Writer> void elements(Writer& w, const Packet& p) {
    for (const auto& e : p.elements) {
        w.put(e.route.type, 3);
        w.put(e.route.tag, 4);
        const bool pair = e.route.type == channel_pair;
        if (pair) {
            w.put(1, 1);
            window_info(w, p, e.max_sfb);
            w.put(e.ms_mode, 2);
            if (e.ms_mode == 1) {
                if constexpr (Write) {
                    for (unsigned g = 0; g < p.groups.size(); ++g)
                        for (unsigned b = 0; b < e.max_sfb; ++b) w.put(e.ms[g * p.bands + b], 1);
                } else
                    w.count += static_cast<unsigned>(p.groups.size()) * e.max_sfb;
            }
        }
        const auto& windows = e.route.type == low_frequency ? p.lfe : static_cast<const Windows&>(p);
        individual<Write>(w, windows, p.channels[e.route.left], e.max_sfb, pair);
        if (pair) individual<Write>(w, p, p.channels[e.route.right], e.max_sfb, true);
    }
    // 拡張データは直前の音声要素に対応する。符号量の見積もりにも同じ長さを加える。
    if (!p.extension.empty()) {
        const auto length = static_cast<unsigned>(p.extension.size());
        if (length > max_fill_bytes) throw std::length_error("SBR payload too large");
        w.put(6, 3);
        w.put(std::min(15u, length), 4);
        if (length >= 15) w.put(length - 14, 8);
        if constexpr (Write) {
            for (auto byte : p.extension) w.put(byte, 8);
        } else
            w.count += length * 8;
    }
}

struct PriceRange {
    double lower = std::numeric_limits<double>::max();
    double upper = 0;
};

// 一ビット当たりの誤差改善量を帯域間で比較できるようにする。
PriceRange prepare_choices(Packet& packet, unsigned rate, unsigned limit) {
    const double channel_kbps = double(limit) * rate / (1024.0 * 1000.0 * packet.channels.size());
    // 低レートでは音色の欠落を防ぎ，高レートでは波形の再現精度に重みを戻す。
    const double mix = 0.6 * std::pow(std::min(1.0, 32.0 / std::max(1.0, channel_kbps)), 2.4) *
                       std::clamp((160.0 - channel_kbps) / 64.0, 0.0, 1.0);
    // 波形の保護を優先し，中レートで雑音に置き換えるのは消えやすい高域に限定する。
    const double cutoff_kbps = rate >= 64000 ? 132.0 : 90.0;
    const bool allow_noise = channel_kbps < cutoff_kbps;
    const double noise_cost = channel_kbps < 52 ? 0.27 : 1.10;
    const unsigned noise_start = channel_kbps < 52 ? 0u : 11500u;
    PriceRange prices;
    // スケールが四段下がると量子化幅は半分になる。全帯域に使える平均量をもとに
    // 探索の中心を求める。予測は候補密度だけを変え，採用時は実際の符号長で判定する。
    double total = 0, reference = 0, active = 0;
    for (const auto& ch : packet.channels)
        for (const auto& b : ch.bands) total += b.energy;
    for (const auto& ch : packet.channels)
        for (const auto& b : ch.bands) {
            if (b.omit || b.energy <= total * 1e-9) continue;
            reference += b.zero_scale * double(b.end - b.begin);
            active += b.end - b.begin;
        }
    const double center = std::clamp(5.0 + 3.8 * limit / std::max(1.0, active), 6.0, 60.0);
    const double average = reference / std::max(1.0, active);
    for (auto& ch : packet.channels) {
        double energy = 0;
        for (const auto& b : ch.bands) energy += b.energy;
        for (auto& b : ch.bands) {
            const double baseline = energy * (b.end - b.begin) / 1024.0;
            b.activity = b.energy / (b.energy + 0.0001 * baseline + 1e-30);
            b.envelope = std::sqrt(b.energy * baseline);
            b.compare_envelope = mix > 0;
            b.noise_like = b.noise_like && allow_noise && b.end * rate >= noise_start * 2048;
            const int predicted = int(std::lround(center + 0.70 * (b.zero_scale - average)));
            alternatives(ch, b, predicted, noise_cost);
            prune(b, mix);
            // 凸包の傾きは単調なので，両端だけで探索範囲を決められる。
            if (b.choices.size() >= 2) {
                const auto slope = [&](std::size_t i) {
                    const auto& a = b.choices[i - 1];
                    const auto& d = b.choices[i];
                    return (a.loss - d.loss) / (d.rate - a.rate);
                };
                prices.lower = std::min(prices.lower, slope(b.choices.size() - 1));
                prices.upper = std::max(prices.upper, slope(1));
            }
        }
    }
    return prices;
}

// 係数の概算符号長で候補を選び，窓やセクションも含む正確なビット数で制限を守る。
unsigned allocate_bits(Packet& packet, unsigned limit, PriceRange prices) {
    unsigned previous_bits = 0;
    auto cost = [&](double price) {
        bool changed = false;
        for (auto& ch : packet.channels) changed |= choose(ch, price);
        // 探索が同じ候補に留まったときは，セクション長も差分符号長も変わらない。
        if (!changed && previous_bits) return previous_bits;
        find_limits(packet);
        Counter writer;
        elements<false>(writer, packet);
        previous_bits = byte_aligned(writer.count + 3);
        return previous_bits;
    };
    double best = 0;
    if (prices.upper > 0 && cost(0) > limit) {
        double lower = std::log2(prices.lower) - 1, upper = std::log2(prices.upper) + 1;
        best = std::exp2(upper);
        for (unsigned iteration = 0; iteration < 14; ++iteration) {
            const double mid = (lower + upper) * 0.5;
            const double price = std::exp2(mid);
            if (cost(price) <= limit) {
                upper = mid;
                best = price;
            } else
                lower = mid;
        }
    }
    return cost(best);
}

void fill_packet(BitWriter& writer, unsigned limit) {
    // 終端識別子とバイト境界を含め，指定されたバイト数まで充填要素で埋める。
    unsigned room = limit - writer.count - 3;
    while (room >= 8) {
        const bool extended = room >= 15 + 15 * 8;
        const unsigned length =
            extended ? std::min(max_fill_bytes, (room - 15) / 8) : std::min(14u, (room - 7) / 8);
        writer.put(6, 3);
        writer.put(extended ? 15 : length, 4);
        if (extended) writer.put(length - 14, 8);
        for (unsigned i = 0; i < length; ++i) writer.put(0, 8);
        room -= 7 + (extended ? 8 : 0) + 8 * length;
    }
}
}

unsigned minimum_packet_bits(unsigned channels, bool quad, bool short_window, unsigned extension_bytes) {
    if (extension_bytes > max_fill_bytes) throw std::length_error("SBR payload too large");
    unsigned bits = 3; // 終端識別子
    for (const auto& route : layout(channels, quad)) {
        // 識別子とタグ，窓情報，各チャンネルの利得と付加情報の有無。左右組では窓を共有する。
        const unsigned window_bits = short_window && route.type != low_frequency ? 15 : 11;
        constexpr unsigned channel_bits = 8 + 3;
        bits += 3 + 4 + window_bits;
        bits += route.type == channel_pair ? 1 + 2 + 2 * channel_bits : channel_bits;
    }
    if (extension_bytes) bits += (extension_bytes < 15 ? 7 : 15) + 8 * extension_bytes;
    return byte_aligned(bits);
}

struct AccessUnit::State {
    Packet packet;
    unsigned bits{};
    bool pad{};
};

AccessUnit::AccessUnit() : state_(std::make_unique<State>()) {
}
AccessUnit::~AccessUnit() = default;

void AccessUnit::encode(const AnalysisFrame& frame, unsigned rate, unsigned target_bits, bool pad_to_target) {
    auto& packet = state_->packet;
    group_bands(packet, frame, rate);
    // 残高が負のときも，必須の要素と高域情報は落とせない。超過分は後続の配分に戻す。
    const unsigned channels = static_cast<unsigned>(packet.channels.size());
    const auto extra_bytes = static_cast<unsigned>(packet.extension.size());
    const auto minimum =
        minimum_packet_bits(channels, frame.quad, packet.sequence == WindowSequence::eight_short, extra_bytes);
    if (pad_to_target && target_bits < minimum)
        throw std::runtime_error("AAC frame bit budget exceeded. Raise the bitrate.");
    const unsigned reserve = !pad_to_target && extra_bytes ? 64 * channels + 16 + 8 * extra_bytes : minimum;
    const unsigned limit = std::min(std::max(target_bits / 8 * 8, reserve), channels * 6144);
    const auto prices = prepare_choices(packet, rate, limit);
    const auto size = allocate_bits(packet, limit, prices);
    if (size > limit) throw std::runtime_error("AAC frame bit budget exceeded. Raise the bitrate.");
    state_->pad = pad_to_target;
    state_->bits = pad_to_target ? limit : size;
}

std::vector<std::uint8_t> AccessUnit::write() {
    auto& packet = state_->packet;
    for (auto& ch : packet.channels)
        for (const auto& b : ch.bands)
            if (b.book && b.book != noise_book) reconstruct(ch, b, b.scale);
    BitWriter writer;
    writer.data.reserve(state_->bits / 8);
    elements<true>(writer, packet);
    if (writer.count + 3 > state_->bits) throw std::runtime_error("AAC bit count mismatch");
    if (state_->pad) fill_packet(writer, state_->bits);
    writer.put(7, 3);
    if (byte_aligned(writer.count) != state_->bits) throw std::runtime_error("AAC packet size mismatch");
    return writer.finish();
}
}
