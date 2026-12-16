#pragma once
#include "aac_bits.hpp"
#include "rate_control.hpp"
#include "analysis.hpp"
#include "encoding_plan.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <functional>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace mmAAC::detail {
inline constexpr unsigned max_threads = 16;

// 窓の履歴を持つ解析とファイルの入出力は呼出側が担当する。
// 各作業スレッドに一フレーム分の場所を割り当て，入力順に循環させる。
class FramePipeline {
    struct Slot {
        std::binary_semaphore start{0}, done{0};
        codec::AnalysisFrame frame{};
        codec::AccessUnit unit;
        std::size_t receipt{};
        std::vector<std::uint8_t> bytes;
        std::exception_ptr error;
        unsigned budget{}, reserved{};
        bool stop{};
    };

public:
    using Sink = std::function<void(std::span<const std::uint8_t>)>;
    FramePipeline(Sink output, RateMode mode, unsigned rate, const Plan& plan, unsigned count,
                  unsigned layout_bits = 0)
        : output_(std::move(output)), layout_bits_(layout_bits), mode_(mode), sample_rate_(plan.core.sample_rate),
          control_(mode, rate, plan.core), slots_(worker_slots(count)) {
        // 必須の構文すら収まらない指定は，入力に打音が現れる前に拒否する。
        const auto minimum =
            layout_bits_ + codec::minimum_packet_bits(
                               plan.core.channels, channel_config(plan.core) == 0 && plan.core.channels == 4, true);
        if (std::uint64_t(rate) * hop < std::uint64_t(sample_rate_) * minimum)
            throw std::invalid_argument("Bitrate too low for this channel layout");
        if (mode == RateMode::quality && plan.profile == AacProfile::lc) {
            // 可聴域を占める係数の割合が下がるとき，広帯域の曲を過度に低く見積もらない。
            const double density = std::pow(std::min(1.45, 44100.0 / sample_rate_), 0.6);
            quality_scale_ = 1.0 / std::sqrt(3.3 * density);
        }
        if (count == 1) return;
        workers_.reserve(slots_.size());
        try {
            for (std::size_t i = 0; i < slots_.size(); ++i) workers_.emplace_back([this, i] { run(i); });
        } catch (...) {
            stop_workers();
            throw;
        }
    }

    ~FramePipeline() {
        // 入出力が途中で失敗した場合も，処理中のスロットが返るまで待つ。
        while (queued_) wait_oldest();
        stop_workers();
    }

    void submit(codec::AnalysisFrame frame, std::optional<double> normalized) {
        if (queued_ == slots_.size()) commit(wait_oldest());
        auto& slot = slots_[(head_ + queued_) % slots_.size()];
        slot.frame = std::move(frame);
        // 並列数によらず一定の遅れで予約量と実消費量の差を反映する。
        // 同じ番号の差額は，スロット数が履歴長より少ないので必ず確定済みである。
        if (mode_ == RateMode::target) {
            control_.settle(balance_[cursor_]);
            slot.receipt = cursor_;
            cursor_ = (cursor_ + 1) % balance_.size();
        }
        double weight = 1.0;
        if (mode_ != RateMode::streaming && !normalized) {
            weight = complexity(slot.frame, sample_rate_, quality_scale_ > 0);
            if (quality_scale_ > 0)
                weight *= quality_scale_;
            else if (mode_ == RateMode::quality)
                weight = std::max(0.75, weight / 3.0);
        }
        slot.budget = control_.budget(weight, normalized);
        // 配置情報を音声内に付ける場合，その分を先に確保して固定レートを保つ。
        // 可変配分の不足時には音声側で必須構文を確保し，配置情報を含む実消費を後で精算する。
        slot.reserved = slot.budget;
        slot.budget = std::max(slot.budget, layout_bits_) - layout_bits_;
        if (workers_.empty()) {
            process(slot);
            commit(slot);
        } else {
            ++queued_;
            slot.start.release();
        }
    }

    void finish() {
        while (queued_) commit(wait_oldest());
    }

private:
    static unsigned worker_slots(unsigned count) {
        if (!count || count > max_threads) throw std::invalid_argument("Invalid thread count");
        return count == 1 ? 1 : count - 1;
    }

    void run(std::size_t index) {
        auto& slot = slots_[index];
        for (;;) {
            slot.start.acquire();
            if (slot.stop) return;
            process(slot);
            slot.done.release();
        }
    }

    void process(Slot& slot) noexcept {
        try {
            slot.unit.encode(slot.frame, sample_rate_, slot.budget, mode_ == RateMode::streaming);
            slot.bytes = slot.unit.write();
        } catch (...) {
            slot.error = std::current_exception();
        }
    }

    Slot& wait_oldest() {
        auto& slot = slots_[head_];
        slot.done.acquire();
        head_ = (head_ + 1) % slots_.size();
        --queued_;
        return slot;
    }

    void commit(const Slot& slot) {
        if (slot.error) std::rethrow_exception(slot.error);
        if (mode_ == RateMode::target)
            balance_[slot.receipt] = double(slot.reserved) - layout_bits_ - 8.0 * slot.bytes.size();
        output_(slot.bytes);
    }

    void stop_workers() {
        for (std::size_t i = 0; i < workers_.size(); ++i) {
            slots_[i].stop = true;
            slots_[i].start.release();
        }
        workers_.clear();
    }

    Sink output_;
    unsigned layout_bits_;
    RateMode mode_;
    unsigned sample_rate_;
    double quality_scale_{};
    RateControl control_;
    std::vector<Slot> slots_;
    std::vector<std::jthread> workers_;
    // 配分補正の遅れは出力の再現性に関わるので，並列数の上限とは独立して固定する。
    static constexpr std::size_t correction_delay = 16;
    static_assert(max_threads <= correction_delay);
    std::array<double, correction_delay> balance_{};
    std::size_t head_{}, queued_{}, cursor_{};
};
}
