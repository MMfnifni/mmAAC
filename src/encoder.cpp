#include "command_line.hpp"
#include "adts.hpp"
#include "frame_analysis.hpp"
#include "frame_pipeline.hpp"
#include "mp4.hpp"
#include "wave_reader.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <fcntl.h>
#include <io.h>

namespace mmAAC {
using namespace detail;
namespace {
constexpr auto unlimited = std::numeric_limits<std::uint64_t>::max();
// Windows のコンソール制御通知は，符号化とは別のスレッドから届く。
std::atomic_flag interrupted{};
void interrupt_handler(int) {
    interrupted.test_and_set(std::memory_order_relaxed);
}

bool stop_requested() noexcept {
    return interrupted.test(std::memory_order_relaxed);
}

struct InterruptScope {
    using Handler = void (*)(int);
    Handler previous;

    InterruptScope() {
        interrupted.clear();
        previous = std::signal(SIGINT, interrupt_handler);
    }
    ~InterruptScope() {
        if (previous != SIG_ERR) std::signal(SIGINT, previous);
    }
};

struct FileCloser {
    void operator()(FILE* f) const noexcept {
        if (f != stdin) std::fclose(f);
    }
};
using InputFile = std::unique_ptr<FILE, FileCloser>;

InputFile open_input(const std::wstring& name, std::size_t number) {
    if (name == L"-") {
        const int descriptor = _fileno(stdin);
        if (descriptor < 0 || _setmode(descriptor, _O_BINARY) == -1) throw std::runtime_error("No stdin");
        return InputFile(stdin);
    }
    FILE* file = nullptr;
    const auto error = _wfopen_s(&file, name.c_str(), L"rb");
    if (error || !file) {
        const std::string input = number > 1 ? "Input " + std::to_string(number) : "Input file";
        if (error == ENOENT) throw std::runtime_error(input + " not found");
        if (error == EACCES) throw std::runtime_error(input + " access denied");
        throw std::runtime_error(input + " could not be opened");
    }
    return InputFile(file);
}

class TrackInput {
public:
    explicit TrackInput(const Options& options) : options_(options) {
        next_file();
        format_ = reader_->format();
        if (!supported(format_)) throw std::runtime_error("Unsupported input rate or channel layout");
    }
    const WaveFormat& format() const { return format_; }
    const std::vector<Chapter>& chapters() const { return chapters_; }
    std::uint64_t source_samples() const { return source_samples_; }

    std::size_t read(std::span<float> output) {
        std::size_t filled = 0;
        while (filled < output.size() && reader_) {
            const auto count = reader_->read(std::as_writable_bytes(output.subspan(filled)));
            if (std::ferror(file_.get())) throw std::runtime_error("Input read failed");
            if (count % format_.channels) throw std::runtime_error("Incomplete PCM frame");
            filled += count;
            source_samples_ += count / format_.channels;
            if (filled < output.size()) next_file();
        }
        return filled / format_.channels;
    }

private:
    void next_file() {
        reader_.reset();
        file_.reset();
        if (index_ == options_.inputs.size()) return;
        file_ = open_input(options_.inputs[index_], index_ + 1);
        ++index_;
        if (options_.pcm)
            reader_.emplace(file_.get(), *options_.pcm);
        else
            reader_.emplace(file_.get(), options_.ignore_length);
        const auto current = reader_->format();
        if (index_ > 1) {
            // 連結に失敗した入力の順番と，最初の入力に合わせるべき値を表示する。
            const auto mismatch = [this](unsigned actual, unsigned expected, const char* unit) {
                return std::runtime_error("Input " + std::to_string(index_) + " is " + std::to_string(actual) +
                                          unit + " (expected " + std::to_string(expected) + unit + ")");
            };
            if (current.channels != format_.channels) throw mismatch(current.channels, format_.channels, " ch");
            if (current.sample_rate != format_.sample_rate)
                throw mismatch(current.sample_rate, format_.sample_rate, " Hz");
            if (!supported(current) || !same_layout(current, format_))
                throw std::runtime_error("Channel layout differs in input " + std::to_string(index_));
        }
        chapters_.push_back({source_samples_, {}});
    }
    const Options& options_;
    InputFile file_;
    std::optional<WaveReader> reader_;
    std::vector<Chapter> chapters_;
    WaveFormat format_{};
    std::size_t index_{};
    std::uint64_t source_samples_{};
};

unsigned thread_count(bool adts) {
    // 複数ファイルを同時に処理する場合は，環境変数で一プロセスの並列数を制限できる。
    if (const char* value = std::getenv("MMAAC_THREADS")) {
        const std::string_view text(value);
        unsigned n{};
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, n);
        if (result.ec == std::errc{} && result.ptr == end && n >= 1 && n <= max_threads) return n;
    }
    return adts ? 1u : std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
}

std::uint64_t analyze_track(TrackInput& track, const Plan& plan, unsigned rate, std::uint64_t limit,
                            const char* progress, FrameAnalysis::Sink sink) {
    FrameAnalysis analysis(track.format(), plan, rate, std::move(sink));
    const auto hz = track.format().sample_rate;
    const auto channels = track.format().channels;
    std::uint64_t notices = 0;
    const auto notify = [&](std::uint64_t position) {
        // パイプの受け手が診断を蓄積しても長時間の配信が止まらないよう，逐次表示を控える。
        if (!progress) return;
        while (position >= notices * hz + (hz + 9) / 10) {
            std::fprintf(stderr, progress, static_cast<unsigned long long>(notices));
            ++notices;
        }
    };
    while (!stop_requested() && analysis.samples() < limit) {
        auto space = analysis.writable();
        const auto wanted = std::min<std::uint64_t>(space.size() / channels, limit - analysis.samples());
        std::size_t got;
        try {
            got = track.read(space.first(static_cast<std::size_t>(wanted) * channels));
        } catch (const std::exception&) {
            notify(track.source_samples());
            throw;
        }
        if (!got) break;
        analysis.advance(got * channels);
        notify(analysis.samples());
        if (got < wanted) break;
    }
    if (analysis.samples()) analysis.finish();
    if (notices) std::fputc('\n', stderr);
    return analysis.samples();
}

void normalize_weights(std::vector<float>& weights, int period_ms, unsigned rate) {
    if (weights.empty()) return;
    const std::size_t period =
        period_ms > 0
            ? static_cast<std::size_t>(std::max(1.0, std::round(double(period_ms) * rate / (1000.0 * hop))))
            : weights.size();
    for (std::size_t start = 0; start < weights.size(); start += period) {
        const auto count = std::min(period, weights.size() - start);
        auto range = std::span(weights).subspan(start, count);
        const double mean = std::accumulate(range.begin(), range.end(), 0.0) / count;
        for (auto& value : range) value = static_cast<float>(value / mean);
    }
}

void report_settings(const Options& options, const WaveFormat& format, const Plan& plan, unsigned rate) {
    const char* codec_name = plan.profile == AacProfile::lc   ? "AAC-LC"
                             : plan.profile == AacProfile::he ? "HE-AAC"
                                                              : "HE-AAC v2";
    std::fprintf(stderr, "%s  %u Hz  %u ch  ", codec_name, format.sample_rate, unsigned(format.channels));
    // 品質指定では，曲ごとに変わる平均ビットレートの代わりに有効な品質値を表示する。
    if (options.rate_mode == RateMode::quality)
        std::fprintf(stderr, "VBR q=%g\n", std::clamp(options.quality, 0.0f, 1.0f));
    else
        std::fprintf(stderr, "%s %.7g kb/s\n", options.rate_mode == RateMode::target ? "ABR" : "CBR",
                     rate / 1000.0);
    if (options.device_specified) {
        constexpr const char* names[]{"home", "ipod", "mobile", "audiophile"};
        std::fprintf(stderr, "Profile %s (shared settings)\n", names[static_cast<unsigned>(options.device)]);
    }
}

void check_paths(const Options& options) {
    for (const auto& name : options.inputs) {
        std::error_code error;
        if (name != L"-" && options.output != L"-" && std::filesystem::equivalent(name, options.output, error))
            throw std::runtime_error("Output must differ from input");
    }
}

// 二パス目では一パス目の各フレームと入力標本数を対応させる。
// 一パス目で中断した場合は，その時点までに読み終えた範囲だけを符号化する。
struct FirstPass {
    std::vector<float> weights;
    std::uint64_t samples = unlimited;
    bool stopped{};

    void analyze(TrackInput& input, const Options& options, const Plan& plan, unsigned rate) {
        const auto progress = options.output == L"-" ? nullptr : "[1/2] Analyzing  %llu s\r";
        samples = analyze_track(input, plan, rate, unlimited, progress, [&](const codec::AnalysisFrame& frame) {
            weights.push_back(static_cast<float>(complexity(frame, plan.core.sample_rate)));
        });
        normalize_weights(weights, options.period, plan.core.sample_rate);
        stopped = stop_requested();
        interrupted.clear();
    }

    std::optional<double> weight(std::size_t index) const {
        if (samples == unlimited) return std::nullopt;
        if (index >= weights.size()) throw std::runtime_error("Input length changed on pass 2");
        return weights[index];
    }

    void verify(TrackInput& input, std::uint64_t encoded, std::size_t frames) const {
        if (samples == unlimited || stop_requested()) return;
        std::array<float, 8> extra{};
        if (encoded != samples || frames != weights.size() ||
            (!stopped && input.read(std::span(extra).first(input.format().channels))))
            throw std::runtime_error("Input length changed on pass 2");
    }
};
}

int encode(const Options& options) {
    InterruptScope interrupt_scope;
    check_paths(options);
    std::optional<TrackInput> input(std::in_place, options);
    const auto format = input->format();
    const bool adts = adts_output(options);
    const StreamConfig config{format.sample_rate, format.channels, format.channel_mask, options.profile,
                              options.rate_mode,  options.bitrate, options.quality};
    const auto plan = select_plan(config, format);
    const unsigned rate = nominal_rate(config, plan);
    report_settings(options, format, plan, rate);

    FirstPass first;
    if (options.two_pass) {
        first.analyze(*input, options, plan, rate);
        input.emplace(options);
        if (input->format().sample_rate != format.sample_rate || !same_layout(input->format(), format))
            throw std::runtime_error("Input format changed on pass 2");
    }

    const unsigned constant_bitrate = options.rate_mode == RateMode::streaming ? rate : 0;
    std::optional<Mp4Writer> mp4;
    std::optional<AdtsWriter> stream;
    if (adts) {
        stream.emplace(options.output, plan.core.sample_rate, plan.core.channels, channel_config(plan.core));
    } else {
        mp4.emplace(options.output, format.sample_rate, format.channels, channel_config(format), plan.profile,
                    constant_bitrate);
    }
    const unsigned threads = options.stream ? 1u : thread_count(adts);
    FramePipeline pipeline(
        [&](std::span<const std::uint8_t> bytes) {
            if (stream)
                stream->packet(bytes);
            else
                mp4->packet(bytes);
        },
        options.rate_mode, rate, plan, threads, stream ? stream->layout_bits() : 0);
    std::size_t index = 0;
    const char* progress = options.two_pass ? "[2/2] Encoding   %llu s\r" : "Encoding   %llu s\r";
    if (options.stream || options.output == L"-") progress = nullptr;
    const auto samples =
        analyze_track(*input, plan, rate, first.samples, progress, [&](codec::AnalysisFrame frame) {
            pipeline.submit(std::move(frame), first.weight(index));
            ++index;
        });
    pipeline.finish();
    first.verify(*input, samples, index);
    // 上流の復号器が出力を返さなかった場合や，中断された変換で元の成果物を消さない。
    const bool stopped = first.stopped || stop_requested();
    if (options.output != L"-") {
        if (!samples) throw std::runtime_error("No audio samples in input");
        if (stopped && std::filesystem::exists(options.output))
            throw std::runtime_error("Stopped, existing output kept");
    }
    auto chapters = std::span(input->chapters());
    while (!chapters.empty() && chapters.back().sample > samples) chapters = chapters.first(chapters.size() - 1);
    if (stream)
        stream->finish();
    else
        mp4->finish(samples, plan.delay, chapters);
    std::fprintf(stderr, "%s  %.3f s\n", stopped ? "Stopped, saved" : "Done", double(samples) / format.sample_rate);
    return 0;
}
}
