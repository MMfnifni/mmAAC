#pragma once
#include <complex>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace mmAAC {
class ForwardFft {
public:
    explicit ForwardFft(std::size_t length);
    // 複素数列をその場で変換する。順変換時の正規化は行わない。
    void apply(std::span<std::complex<float>> values) const;

private:
    std::size_t length_;
    std::vector<std::pair<std::size_t, std::size_t>> swaps_;
    std::vector<std::complex<float>> roots_;
};
}
