#pragma once
#include "encoding.hpp"
#include "pcm_format.hpp"
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mmAAC {
enum class DeviceProfile : std::uint32_t { home, ipod, mobile, audiophile };
enum class OutputFormat { automatic, adts, mp4 };
struct Options {
    std::vector<std::wstring> inputs;
    std::wstring output;
    bool output_specified{};
    OutputFormat output_format{OutputFormat::automatic};
    std::optional<WaveFormat> pcm;
    bool stream{};
    RateMode rate_mode{RateMode::quality};
    float quality{0.5f};
    std::int32_t bitrate{};
    AacProfile profile{};
    DeviceProfile device{};
    bool device_specified{}, two_pass{}, ignore_length{};
    std::int32_t period{};
};
void banner();
bool parse_options(std::span<wchar_t* const> arguments, Options& options);
bool adts_output(const Options& options);
void validate(const Options& options);
int encode(const Options& options);
}
