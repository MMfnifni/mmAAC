#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace mmAAC {
namespace detail {
class AtomicOutput;
}

class AdtsWriter {
public:
    // 周波数とチャンネル数には，帯域複製やステレオ再構成を行う前の値を渡す。
    AdtsWriter(const std::filesystem::path& path, unsigned core_rate, unsigned channels, unsigned config);
    ~AdtsWriter();
    unsigned layout_bits() const { return static_cast<unsigned>(layout_.size() * 8); }
    void packet(std::span<const std::uint8_t> bytes);
    void finish();

private:
    std::unique_ptr<detail::AtomicOutput> file_;
    std::vector<std::uint8_t> layout_, frame_;
    unsigned index_, config_, packet_limit_;
};
}
