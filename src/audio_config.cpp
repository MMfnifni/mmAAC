#include "audio_config.hpp"
#include "bit_writer.hpp"
#include "aac_tables.hpp"
#include <stdexcept>

namespace mmAAC {
unsigned checked_sampling_index(unsigned rate, unsigned channels, unsigned config) {
    const auto index = codec::sampling_index(rate);
    if (index == 15) throw std::invalid_argument("Invalid AAC sample rate.");
    const bool layout = config ? channels == config && config <= 6 : channels == 4 || channels == 8;
    if (!layout) throw std::invalid_argument("Invalid AAC channel configuration.");
    return index;
}

static void program_config(codec::BitWriter& bits, unsigned channels, unsigned index) {
    // 四隅の四音と通常の七・一配置は明示する。中央前方の有無を暗黙に推定させない。
    const bool surround = channels == 8;
    bits.put(0, 4);
    bits.put(1, 2);
    bits.put(index, 4);
    bits.put(surround ? 2 : 1, 4);
    bits.put(surround, 4);
    bits.put(1, 4);
    bits.put(surround, 2);
    bits.put(0, 10);
    if (surround) bits.put(0, 5);
    bits.put(16, 5);
    bits.put(17, 5);
    if (surround) {
        bits.put(18, 5);
        bits.put(0, 4);
    }
    bits.put(0, (8 - bits.count % 8) % 8);
    bits.put(0, 8);
}

std::vector<std::uint8_t> adts_program_config(unsigned rate, unsigned channels) {
    // 配置を音声の先頭に置くときは，識別子の三ビットも含めてバイト境界をそろえる。
    codec::BitWriter bits;
    bits.put(5, 3);
    program_config(bits, channels, checked_sampling_index(rate, channels, 0));
    return bits.finish();
}

// 拡張形式では低域の周波数と復号後の周波数を別々に記録する。
std::vector<std::uint8_t> audio_config(unsigned rate, unsigned channels, unsigned config, AacProfile profile) {
    codec::BitWriter bits;
    const bool sbr = profile != AacProfile::lc;
    const bool ps = profile == AacProfile::hev2;
    const unsigned index = checked_sampling_index(rate, channels, config);
    if (profile < AacProfile::lc || profile > AacProfile::hev2 || (sbr && channels > 2) || (ps && channels != 2))
        throw std::invalid_argument("Invalid AAC profile or channel count.");
    const auto core_index = sbr ? checked_sampling_index(rate / 2, channels, config) : index;
    if (sbr && channels == 1) {
        // 単音声の SBR では PS が無効なことを同期拡張で明示する。
        bits.put(2, 5);
        bits.put(core_index, 4);
        bits.put(1, 4);
        bits.put(0, 3);
        bits.put(0x2b7, 11);
        bits.put(5, 5);
        bits.put(1, 1);
        bits.put(index, 4);
        bits.put(0x548, 11);
        bits.put(0, 1);
        return bits.finish();
    }
    bits.put(sbr ? (ps ? 29 : 5) : 2, 5);
    bits.put(core_index, 4);
    bits.put(ps ? 1 : config, 4);
    if (sbr) {
        bits.put(index, 4);
        bits.put(2, 5);
    }
    bits.put(0, 3);
    if (!config) program_config(bits, channels, index);
    return bits.finish();
}
}
