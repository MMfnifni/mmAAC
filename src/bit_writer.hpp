#pragma once
#include <cassert>
#include <cstdint>
#include <vector>
#include <utility>

namespace mmAAC::codec {
class BitWriter {
    std::uint64_t pending_{};
    unsigned used_{};

public:
    unsigned count{};
    std::vector<std::uint8_t> data;

    void put(unsigned value, unsigned width) {
        // 符号語は右詰めで最大 32 ビット。確定した上位四バイトをまとめて送る。
        assert(width <= 32 && (std::uint64_t{value} >> width) == 0);
        pending_ = (pending_ << width) | value;
        count += width;
        used_ += width;
        if (used_ >= 32) {
            used_ -= 32;
            const auto word = static_cast<std::uint32_t>(pending_ >> used_);
            data.push_back(static_cast<std::uint8_t>(word >> 24));
            data.push_back(static_cast<std::uint8_t>(word >> 16));
            data.push_back(static_cast<std::uint8_t>(word >> 8));
            data.push_back(static_cast<std::uint8_t>(word));
        }
    }

    std::vector<std::uint8_t> finish() {
        put(0, (8 - used_ % 8) % 8);
        while (used_ != 0) {
            used_ -= 8;
            data.push_back(static_cast<std::uint8_t>(pending_ >> used_));
        }
        return std::move(data);
    }
};
}
