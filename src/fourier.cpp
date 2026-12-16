#include "fourier.hpp"
#include <bit>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace mmAAC {
ForwardFft::ForwardFft(std::size_t length) : length_(length) {
    if (!std::has_single_bit(length) || length > roots_.max_size())
        throw std::invalid_argument("Invalid FFT length");
    // ビット反転添字を上位から繰り上げ，各交換対を一度だけ記録する。
    swaps_.reserve(length / 2);
    for (std::size_t i = 1, reversed = 0; i < length; ++i) {
        std::size_t bit = length / 2;
        while (reversed & bit) {
            reversed ^= bit;
            bit >>= 1;
        }
        reversed |= bit;
        if (i < reversed) swaps_.emplace_back(i, reversed);
    }
    roots_.resize(length / 2);
    for (std::size_t i = 0; i < roots_.size(); ++i) {
        const double angle = -2.0 * std::numbers::pi * double(i) / double(length);
        roots_[i] = {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
    }
}

void ForwardFft::apply(std::span<std::complex<float>> values) const {
    const auto n = values.size();
    if (n != length_) throw std::invalid_argument("Invalid FFT buffer");
    for (const auto& [i, j] : swaps_) std::swap(values[i], values[j]);

    for (std::size_t half = 1; half < n; half *= 2) {
        const auto width = 2 * half;
        const auto stride = n / width;
        for (std::size_t start = 0; start < n; start += width) {
            for (std::size_t j = 0; j < half; ++j) {
                const auto even = values[start + j];
                const auto odd = roots_[j * stride] * values[start + j + half];
                values[start + j] = even + odd;
                values[start + j + half] = even - odd;
            }
        }
    }
}
}
