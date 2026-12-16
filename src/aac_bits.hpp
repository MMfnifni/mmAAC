#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace mmAAC::codec {
struct AnalysisFrame;

// 音声係数をすべて省いた場合の最小ビット数。終端とバイト境界を含み，外付けの配置情報は含まない。
unsigned minimum_packet_bits(unsigned channels, bool quad, bool short_window, unsigned extension_bytes = 0);

// 各スレッドは，担当フレームの量子化候補とビット列の作業領域を再利用する。
class AccessUnit {
public:
    AccessUnit();
    ~AccessUnit();
    void encode(const AnalysisFrame& frame, unsigned sample_rate, unsigned target_bits, bool pad_to_target);
    std::vector<std::uint8_t> write();

private:
    struct State;
    std::unique_ptr<State> state_;
};
}
