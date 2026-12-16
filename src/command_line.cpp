#include "command_line.hpp"
#include "aac_tables.hpp"
#include "usage.hpp"
#include "version.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cwchar>
#include <stdexcept>
#include <utility>

namespace mmAAC {
namespace {
enum class Key {
    help,
    lc,
    he,
    hev2,
    two_pass,
    ignore_length,
    stream,
    adts,
    mp4,
    input,
    output,
    quality,
    bitrate,
    constant,
    period,
    profile,
    raw,
    sample_rate,
    channels
};

struct OptionSpec {
    std::wstring_view name;
    Key key;
    bool takes_value{};
};

// 値を取り忘れたときに，次のオプションを出力先や数値として解釈しない。
const OptionSpec* option(std::wstring_view name) {
    static constexpr OptionSpec specs[]{{L"-help", Key::help},
                                        {L"-?", Key::help},
                                        {L"-lc", Key::lc},
                                        {L"-he", Key::he},
                                        {L"-hev2", Key::hev2},
                                        {L"-2pass", Key::two_pass},
                                        {L"-ignorelength", Key::ignore_length},
                                        {L"-stream", Key::stream},
                                        {L"-adts", Key::adts},
                                        {L"-mp4", Key::mp4},
                                        {L"-if", Key::input, true},
                                        {L"-of", Key::output, true},
                                        {L"-q", Key::quality, true},
                                        {L"-br", Key::bitrate, true},
                                        {L"-cbr", Key::constant, true},
                                        {L"-2passperiod", Key::period, true},
                                        {L"-profile", Key::profile, true},
                                        {L"-raw", Key::raw, true},
                                        {L"-ar", Key::sample_rate, true},
                                        {L"-ac", Key::channels, true}};
    for (const auto& spec : specs)
        if (name == spec.name) return &spec;
    return nullptr;
}

std::string diagnostic_text(std::wstring_view value) {
    // 診断用の引数だけを変換し，ファイル名は常にワイド文字列で扱う。
    std::string text;
    text.reserve(value.size());
    for (const wchar_t c : value) text.push_back(c <= 0xff ? static_cast<char>(c) : '?');
    return text;
}
void warn_suffix(std::wstring_view key, const wchar_t* suffix) {
    if (suffix[std::wcsspn(suffix, L" \t\n\r\f\v")])
        std::fprintf(stderr, "mmAAC warning: ignoring trailing text in %s\n", diagnostic_text(key).c_str());
}

std::int32_t integer_value(std::wstring_view key, const wchar_t* value) {
    wchar_t* end = nullptr;
    errno = 0;
    const auto n = std::wcstoll(value, &end, 10);
    if (end == value || errno == ERANGE || !std::in_range<std::int32_t>(n))
        throw std::runtime_error("Invalid integer for " + diagnostic_text(key));
    warn_suffix(key, end);
    return static_cast<std::int32_t>(n);
}

float quality_value(const wchar_t* value) {
    // 元の数値変換は十進の接頭部を読む。後続の文字はここで打ち切る。
    const wchar_t* start = value;
    while (*start && std::wcschr(L" \t\n\r\f\v", *start)) ++start;
    const wchar_t* p = start;
    if (*p == L'+' || *p == L'-') ++p;
    auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    const wchar_t* integer = p;
    while (digit(*p)) ++p;
    bool any = p != integer;
    if (*p == L'.') {
        const wchar_t* fraction = ++p;
        while (digit(*p)) ++p;
        any = any || p != fraction;
    }
    if (!any) throw std::runtime_error("Invalid quality (-q)");
    if (*p == L'e' || *p == L'E' || *p == L'd' || *p == L'D') {
        const wchar_t* exp = p++;
        if (*p == L'+' || *p == L'-') ++p;
        const wchar_t* digits = p;
        while (digit(*p)) ++p;
        if (digits == p) p = exp;
    }
    warn_suffix(L"-q", p);
    std::wstring decimal(start, p);
    const auto exponent = decimal.find_first_of(L"dD");
    if (exponent != std::wstring::npos) decimal[exponent] = L'e';
    const auto q = std::wcstod(decimal.c_str(), nullptr);
    // 従来の範囲補正を保ち，浮動小数点数への縮小変換は補正の後に行う。
    if (q < 0.0 || q > 1.0) std::fputs("mmAAC warning: clamping quality to 0..1\n", stderr);
    return static_cast<float>(std::clamp(q, 0.0, 1.0));
}

unsigned pcm_number(std::wstring_view text, unsigned limit, const char* error) {
    // ヘッダーのない入力では単位付きの値や桁あふれを誤って解釈しない。
    unsigned value = 0;
    for (const wchar_t c : text) {
        if (c < L'0' || c > L'9') throw std::runtime_error(error);
        value = value * 10 + static_cast<unsigned>(c - L'0');
        if (value > limit) throw std::runtime_error(error);
    }
    if (!value) throw std::runtime_error(error);
    return value;
}

void pcm_option(WaveFormat& pcm, Key key, std::wstring_view value) {
    if (key == Key::sample_rate) {
        pcm.sample_rate = pcm_number(value, 96000, "Invalid PCM sample rate (-ar)");
    } else if (key == Key::channels) {
        pcm.channels = static_cast<std::uint16_t>(pcm_number(value, 8, "Invalid PCM channel count (-ac)"));
    } else {
        pcm.tag = value == L"f32le" ? 3 : 1;
        if (value == L"u8")
            pcm.bits = 8;
        else if (value == L"s16le")
            pcm.bits = 16;
        else if (value == L"s24le")
            pcm.bits = 24;
        else if (value == L"s32le" || value == L"f32le")
            pcm.bits = 32;
        else
            throw std::runtime_error("Use -raw u8, s16le, s24le, s32le or f32le");
    }
}

void device_profile(Options& o, std::wstring_view name) {
    if (name == L"home")
        o.device = DeviceProfile::home;
    else if (name == L"ipod")
        o.device = DeviceProfile::ipod;
    else if (name == L"mobile")
        o.device = DeviceProfile::mobile;
    else if (name == L"audiophile")
        o.device = DeviceProfile::audiophile;
    else {
        std::fprintf(stderr, "mmAAC warning: unknown profile %s\n", diagnostic_text(name).c_str());
        return;
    }
    o.device_specified = true;
}
}

void banner() {
    std::fprintf(stderr, "mmAAC %s (x64)\n", MMAAC_VERSION_STRING);
}

bool parse_options(std::span<wchar_t* const> args, Options& o) {
    for (std::size_t i = 1; i < args.size(); ++i) {
        const auto* spec = option(args[i]);
        if (!spec) {
            std::fprintf(stderr, "mmAAC warning: unknown option %s (ignored)\n", diagnostic_text(args[i]).c_str());
            continue;
        }
        // 二個目の出力指定では値を消費しないため，次の語も独立した引数として読む。
        if (spec->key == Key::output && o.output_specified) {
            std::fputs("mmAAC warning: using first -of\n", stderr);
            continue;
        }
        const wchar_t* value = L"";
        if (spec->takes_value) {
            if (++i == args.size() || !*args[i] || option(args[i]))
                throw std::runtime_error(diagnostic_text(spec->name) + " needs a value");
            value = args[i];
        }
        switch (spec->key) {
        case Key::help: std::fprintf(stderr, "%s\n\n%s", MMAAC_AUTHOR, usage); return false;
        case Key::lc: o.profile = AacProfile::lc; break;
        case Key::he: o.profile = AacProfile::he; break;
        case Key::hev2: o.profile = AacProfile::hev2; break;
        case Key::two_pass: o.two_pass = true; break;
        case Key::ignore_length: o.ignore_length = true; break;
        case Key::stream: o.stream = true; break;
        case Key::adts: o.output_format = OutputFormat::adts; break;
        case Key::mp4: o.output_format = OutputFormat::mp4; break;
        case Key::input: o.inputs.emplace_back(value); break;
        case Key::output:
            o.output = value;
            o.output_specified = true;
            break;
        case Key::quality:
            o.rate_mode = RateMode::quality;
            o.quality = quality_value(value);
            break;
        case Key::bitrate:
        case Key::constant:
            o.rate_mode = spec->key == Key::bitrate ? RateMode::target : RateMode::streaming;
            o.bitrate = integer_value(spec->name, value);
            break;
        case Key::period:
            o.period = integer_value(spec->name, value);
            if (o.period < 0) throw std::runtime_error("Invalid interval (-2passperiod)");
            break;
        case Key::profile: device_profile(o, value); break;
        case Key::raw:
        case Key::sample_rate:
        case Key::channels:
            if (!o.pcm) o.pcm.emplace();
            pcm_option(*o.pcm, spec->key, value);
            break;
        }
    }
    return true;
}

bool adts_output(const Options& o) {
    if (o.stream || o.output == L"-") return true;
    if (o.output_format != OutputFormat::automatic) return o.output_format == OutputFormat::adts;
    const auto dot = o.output.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    const auto* ext = o.output.c_str() + dot;
    return _wcsicmp(ext, L".aac") == 0 || _wcsicmp(ext, L".adts") == 0;
}
void validate(const Options& o) {
    if (o.inputs.empty()) throw std::runtime_error("Missing input (-if input.wav)");
    if (!o.output_specified) throw std::runtime_error("Missing output (-of output.m4a)");
    if (o.rate_mode != RateMode::quality && o.bitrate <= 0) throw std::runtime_error("Bitrate must be positive");
    if (o.two_pass && o.rate_mode != RateMode::target) throw std::runtime_error("-2pass requires -br");
    if (o.pcm) {
        if (!o.pcm->bits || !o.pcm->sample_rate || !o.pcm->channels)
            throw std::runtime_error("Raw PCM requires -raw FORMAT -ar HZ -ac CHANNELS");
        if (codec::sampling_index(o.pcm->sample_rate) == 15)
            throw std::runtime_error("Unsupported PCM sample rate (-ar)");
        if (o.pcm->channels == 7) throw std::runtime_error("Unsupported PCM channel count (-ac)");
    }
    if (o.output_format == OutputFormat::mp4) {
        if (o.stream) throw std::runtime_error("Cannot combine -stream and -mp4");
        if (o.output == L"-") throw std::runtime_error("MP4 requires a file. Use ADTS for stdout");
    }
    if (o.stream && o.two_pass) throw std::runtime_error("Cannot combine -stream and -2pass");
    if ((o.two_pass || o.inputs.size() > 1) &&
        std::find(o.inputs.begin(), o.inputs.end(), L"-") != o.inputs.end()) {
        throw std::runtime_error(o.two_pass ? "-2pass requires file input" : "Use stdin as the only input");
    }
}
}
