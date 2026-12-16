#include "obs33.hpp"
#include "stream_encoder.hpp"
#include "version.hpp"
#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mmAAC::obs33 {
namespace {
Api api{};
Module* module{};

struct Profile {
    AacProfile kind;
    const char* id;
    const char* name;
    int minimum, maximum, step, initial;
};

constexpr Profile lc{AacProfile::lc, "mmaac_lc", "mmAAC AAC-LC", 64, 320, 16, 160};
constexpr Profile he{AacProfile::he, "mmaac_he", "mmAAC HE-AAC", 48, 128, 16, 64};
constexpr Profile hev2{AacProfile::hev2, "mmaac_hev2", "mmAAC HE-AAC v2", 24, 64, 8, 32};

int bitrate_limit(const Profile& profile) noexcept {
    AudioSettings audio{};
    if (!api.get_audio_settings(&audio) || !audio.samples_per_sec || audio.speakers <= 0) return profile.maximum;
    // 低域の一チャンネルにつき 1,024 標本に対して最大 6,144 ビットである。
    // HE 系は半分の標本周波数，HE-AAC v2 は単音声で低域を符号化する。
    const auto rate = profile.kind == AacProfile::lc ? audio.samples_per_sec : audio.samples_per_sec / 2;
    const int channels = profile.kind == AacProfile::hev2 ? 1 : audio.speakers;
    const auto limit = std::int64_t(rate) * channels * 6 / 1000;
    const auto maximum = std::clamp<std::int64_t>(limit, profile.minimum, profile.maximum);
    return profile.minimum + int(maximum - profile.minimum) / profile.step * profile.step;
}

StreamConfig configuration(const Profile& profile, Settings* settings, Encoder* owner) {
    const auto audio = api.encoder_audio(owner);
    const auto info = audio ? api.audio_info(audio) : nullptr;
    if (!info) throw std::runtime_error("mmAAC requires an audio output.");
    const auto kbps = api.get_int(settings, "bitrate");
    if (kbps < profile.minimum || kbps > profile.maximum)
        throw std::runtime_error("Select a supported track bitrate for this mmAAC profile.");
    StreamConfig config;
    config.sample_rate = info->samples_per_sec;
    config.bitrate = static_cast<int>(kbps) * 1000;
    config.profile = profile.kind;
    config.rate_mode = RateMode::streaming;
    // OBS の 2.1 と 4.1 は AAC の 3.0 と 5.0 とは配列が異なる。
    switch (info->speakers) {
    case 1:
        config.channels = 1;
        config.channel_mask = 0x4;
        break;
    case 2:
        config.channels = 2;
        config.channel_mask = 0x3;
        break;
    case 4:
        config.channels = 4;
        config.channel_mask = 0x107;
        break;
    case 6:
        config.channels = 6;
        config.channel_mask = 0x3f;
        break;
    case 8:
        config.channels = 8;
        config.channel_mask = 0x63f;
        break;
    default: throw std::runtime_error("Unsupported speaker layout. Select mono or stereo for mmAAC.");
    }
    return config;
}

struct AccessUnit {
    std::vector<std::uint8_t> bytes;
    std::int64_t pts{};
};

class Session {
    Encoder* owner_;
    unsigned channels_, sample_rate_;
    std::optional<std::int64_t> origin_;
    AccessUnit current_;
    bool finishing_{};
    std::vector<AccessUnit> tail_;
    std::size_t next_{};
    StreamEncoder stream_;
    std::vector<std::uint8_t> config_;

    void receive(std::span<const std::uint8_t> data, std::int64_t pts) {
        // 通常は一回の入力につき最大一個である。終了処理のときだけ複数個を保持する。
        if (!finishing_ && !current_.bytes.empty()) throw std::logic_error("Unexpected extra AAC packet.");
        const auto origin = origin_.value_or(0);
        if ((pts < 0 && origin < std::numeric_limits<std::int64_t>::min() - pts) ||
            (pts > 0 && origin > std::numeric_limits<std::int64_t>::max() - pts))
            throw std::overflow_error("Invalid audio timestamp for mmAAC.");
        auto& unit = finishing_ ? tail_.emplace_back() : current_;
        unit.bytes.assign(data.begin(), data.end());
        unit.pts = origin + pts;
    }

    void process(const Frame* frame) {
        // 直前のパケットは次の呼び出しまで有効であり，通常の出力領域は再利用する。
        current_.bytes.clear();
        if (!frame) {
            if (!finishing_) {
                finishing_ = true;
                stream_.finish();
            }
            if (next_ < tail_.size()) current_ = std::move(tail_[next_++]);
            return;
        }
        if (finishing_ || !frame->data[0] || frame->frames != info().frame_samples)
            throw std::invalid_argument("Invalid audio frame for mmAAC.");
        const auto count = std::size_t(frame->frames) * channels_;
        if (frame->linesize[0] && frame->linesize[0] < count * sizeof(float))
            throw std::invalid_argument("Incomplete audio frame for mmAAC.");
        if (!origin_) origin_ = frame->pts;
        const auto pcm = reinterpret_cast<const float*>(frame->data[0]);
        stream_.push({pcm, count});
    }

public:
    Session(Encoder* owner, const StreamConfig& cfg)
        : owner_(owner), channels_(cfg.channels), sample_rate_(cfg.sample_rate),
          stream_(cfg, [this](auto bytes, auto pts) { receive(bytes, pts); }),
          config_(info().audio_specific_config) {
        current_.bytes.reserve(768 * channels_);
    }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    const StreamInfo& info() const noexcept { return stream_.info(); }

    bool extra(std::uint8_t** data, std::size_t* size) noexcept {
        *data = config_.data();
        *size = config_.size();
        return *size != 0;
    }

    bool encode(const Frame* frame, Packet& packet, bool& ready) noexcept {
        ready = false;
        try {
            process(frame);
            if (current_.bytes.empty()) return true;
            packet.data = current_.bytes.data();
            packet.size = current_.bytes.size();
            // 先頭の遅延は既に標本時刻に含まれる。OBS が付けるトラック情報は維持する。
            packet.pts = packet.dts = current_.pts;
            packet.timebase_num = 1;
            packet.timebase_den = static_cast<std::int32_t>(sample_rate_);
            packet.type = audio_encoder;
            packet.keyframe = true;
            ready = true;
            return true;
        } catch (const std::exception& e) {
            api.set_error(owner_, e.what());
        } catch (...) {
            api.set_error(owner_, "mmAAC encoding failed.");
        }
        return false;
    }
};

template <const Profile& profile> void register_profile() noexcept {
    EncoderInfo desc{};
    desc.id = profile.id;
    desc.type = audio_encoder;
    desc.codec = "aac";
    desc.get_name = [](void*) { return profile.name; };
    desc.get_defaults = [](Settings* settings) {
        api.set_default_int(settings, "bitrate", std::min(profile.initial, bitrate_limit(profile)));
    };
    desc.get_properties = [](void*) {
        auto props = api.properties_create();
        if (props)
            api.add_int(props, "bitrate", "Bitrate (kbps)", profile.minimum, bitrate_limit(profile), profile.step);
        return props;
    };
    desc.create = [](Settings* settings, Encoder* owner) -> void* {
        try {
            return new Session(owner, configuration(profile, settings, owner));
        } catch (const std::exception& e) {
            api.set_error(owner, e.what());
        } catch (...) {
            api.set_error(owner, "Could not initialize mmAAC.");
        }
        return nullptr;
    };
    desc.destroy = [](void* data) { delete static_cast<Session*>(data); };
    desc.encode = [](void* data, Frame* frame, Packet* packet, bool* ready) {
        if (!data || !packet || !ready) return false;
        return static_cast<Session*>(data)->encode(frame, *packet, *ready);
    };
    desc.get_audio_info = [](void*, Conversion* info) { info->format = float_interleaved; };
    // OBS は初期化前や停止後にも遅延量を問い合わせる。この間はセッションが存在しない。
    desc.get_frame_size = [](void* data) -> std::size_t {
        return data ? static_cast<Session*>(data)->info().frame_samples : 0;
    };
    desc.get_priming_samples = [](void* data) { return data ? static_cast<Session*>(data)->info().delay : 0u; };
    desc.get_extra_data = [](void* data, std::uint8_t** bytes, std::size_t* size) {
        if (!data || !bytes || !size) return false;
        return static_cast<Session*>(data)->extra(bytes, size);
    };
    api.register_encoder(&desc, sizeof(desc));
}
}

extern "C" {
__declspec(dllexport) void obs_module_set_pointer(Module* value) {
    module = value;
}
__declspec(dllexport) std::uint32_t obs_module_ver() {
    return version;
}
__declspec(dllexport) const char* obs_module_name() {
    return "mmAAC";
}
__declspec(dllexport) const char* obs_module_author() {
    return MMAAC_AUTHOR;
}
__declspec(dllexport) const char* obs_module_description() {
    return "mmAAC " MMAAC_VERSION_STRING " AAC audio encoders";
}
__declspec(dllexport) bool obs_module_load() {
    if (!module || !api.bind()) return false;
    register_profile<lc>();
    register_profile<he>();
    register_profile<hev2>();
    return true;
}
}
}
