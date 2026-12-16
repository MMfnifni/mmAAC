#include "adts.hpp"
#include "atomic_output.hpp"
#include "audio_config.hpp"
#include <stdexcept>

namespace mmAAC {
namespace {
constexpr unsigned header_bytes = 7;
constexpr unsigned bytes_per_channel = 6144 / 8;
static_assert(header_bytes + 8 * bytes_per_channel <= 0x1fff);
}

AdtsWriter::AdtsWriter(const std::filesystem::path& path, unsigned core_rate, unsigned channels, unsigned config)
    : index_(checked_sampling_index(core_rate, channels, config)), config_(config),
      packet_limit_(bytes_per_channel * channels) {
    // 途中から受信する場合にも配置が分かるように，必要な場合は各フレームに配置を含める。
    if (!config) layout_ = adts_program_config(core_rate, channels);
    frame_.reserve(header_bytes + packet_limit_);
    packet_limit_ -= static_cast<unsigned>(layout_.size());
    if (path != L"-") {
        file_ = std::make_unique<detail::AtomicOutput>(path);
    } else {
        const auto handle = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode{};
        if (!handle || handle == INVALID_HANDLE_VALUE) throw std::runtime_error("No stdout");
        if (GetConsoleMode(handle, &mode)) throw std::runtime_error("Pipe or redirect ADTS output");
    }
}

AdtsWriter::~AdtsWriter() = default;

void AdtsWriter::packet(std::span<const std::uint8_t> bytes) {
    // MPEG-4，保護用の検査符号なし，音声ブロックは一つ。拡張情報は音声側で伝える。
    if (bytes.empty() || bytes.size() > packet_limit_) throw std::length_error("Invalid ADTS frame size");
    // 上の境界検査により長さは ADTS の 13 ビット以内に収まる。
    const auto size = static_cast<unsigned>(header_bytes + layout_.size() + bytes.size());
    frame_.resize(header_bytes);
    frame_[0] = 0xff;
    frame_[1] = 0xf1;
    frame_[2] = static_cast<std::uint8_t>(0x40 | (index_ << 2) | (config_ >> 2));
    frame_[3] = static_cast<std::uint8_t>(((config_ & 3) << 6) | (size >> 11));
    frame_[4] = static_cast<std::uint8_t>(size >> 3);
    frame_[5] = static_cast<std::uint8_t>(((size & 7) << 5) | 0x1f);
    frame_[6] = 0xfc;
    frame_.insert(frame_.end(), layout_.begin(), layout_.end());
    frame_.insert(frame_.end(), bytes.begin(), bytes.end());
    // 標準出力はテキスト変換とファイル用の蓄積を通さず，一フレームずつ渡す。
    if (file_)
        file_->write(frame_);
    else
        detail::write_all(GetStdHandle(STD_OUTPUT_HANDLE), frame_);
}

void AdtsWriter::finish() {
    if (file_) file_->commit();
}
}
