#pragma once
#include "encoding.hpp"
#include <cstdint>
#include <vector>

namespace mmAAC {
// 構成番号 0 の場合は明示的な配置を用いる。無効な組合せはヘッダー作成前に拒否する。
unsigned checked_sampling_index(unsigned rate, unsigned channels, unsigned config);
std::vector<std::uint8_t> audio_config(unsigned rate, unsigned channels, unsigned config, AacProfile profile);
std::vector<std::uint8_t> adts_program_config(unsigned rate, unsigned channels);
}
