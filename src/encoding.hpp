#pragma once
#include <cstdint>

namespace mmAAC {
enum class RateMode : std::uint32_t { quality, target, streaming };
enum class AacProfile : std::uint32_t { automatic, lc, he, hev2 };
}
