#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <windows.h>

// OBS Studio 33 の公開 C インターフェースのうち，Windows x64 の音声処理で使う部分。
// libobs/obs-encoder.h と libobs/media-io/audio-io.h の配置に合わせる。
// OBS 本体が読み込んだモジュールだけを参照し，別の obs.dll は探索しない。
namespace mmAAC::obs33 {
struct Module;
struct Encoder;
struct Audio;
struct Settings;
struct Properties;
struct Property;

constexpr std::uint32_t version = 33u << 24;
constexpr int audio_encoder = 0;
constexpr int float_interleaved = 4;

struct AudioSettings {
    std::uint32_t samples_per_sec;
    int speakers;
};

struct AudioInfo {
    const char* name;
    std::uint32_t samples_per_sec;
    int format;
    int speakers;
    void (*input_callback)();
    void* input_param;
};

struct Conversion {
    std::uint32_t samples_per_sec;
    int format;
    int speakers;
    bool allow_clipping;
};

struct Frame {
    std::uint8_t* data[8];
    std::uint32_t linesize[8];
    std::uint32_t frames;
    std::int64_t pts;
};

struct Packet {
    std::uint8_t* data;
    std::size_t size;
    std::int64_t pts, dts;
    std::int32_t timebase_num, timebase_den;
    int type;
    bool keyframe;
    std::int64_t dts_usec, sys_dts_usec;
    int priority, drop_priority;
    std::size_t track_idx;
    Encoder* encoder;
};

// 未使用の任意コールバックは登録しない。位置を保持するために空の関数ポインターを置く。
using Unused = void (*)();
struct EncoderInfo {
    const char* id;
    int type;
    const char* codec;
    const char* (*get_name)(void*);
    void* (*create)(Settings*, Encoder*);
    void (*destroy)(void*);
    bool (*encode)(void*, Frame*, Packet*, bool*);
    std::size_t (*get_frame_size)(void*);
    void (*get_defaults)(Settings*);
    Properties* (*get_properties)(void*);
    Unused update;
    bool (*get_extra_data)(void*, std::uint8_t**, std::size_t*);
    Unused get_sei_data;
    void (*get_audio_info)(void*, Conversion*);
    Unused get_video_info;
    void* type_data;
    Unused free_type_data;
    std::uint32_t caps;
    Unused get_defaults2, get_properties2, encode_texture, encode_texture2;
    std::uint32_t (*get_priming_samples)(void*);
};

static_assert(sizeof(void*) == 8 && sizeof(AudioInfo) == 40 && sizeof(Conversion) == 16);
static_assert(sizeof(Frame) == 112 && offsetof(Frame, pts) == 104);
static_assert(sizeof(Packet) == 88 && offsetof(Packet, type) == 40);
static_assert(sizeof(EncoderInfo) == 184 && offsetof(EncoderInfo, get_audio_info) == 104 &&
              offsetof(EncoderInfo, get_priming_samples) == 176);

struct Api {
    void (*register_encoder)(const EncoderInfo*, std::size_t);
    std::int64_t (*get_int)(Settings*, const char*);
    void (*set_default_int)(Settings*, const char*, std::int64_t);
    Properties* (*properties_create)();
    Property* (*add_int)(Properties*, const char*, const char*, int, int, int);
    bool (*get_audio_settings)(AudioSettings*);
    Audio* (*encoder_audio)(const Encoder*);
    const AudioInfo* (*audio_info)(const Audio*);
    void (*set_error)(Encoder*, const char*);

    bool bind() noexcept {
        const auto host = GetModuleHandleW(L"obs.dll");
        if (!host) return false;
        auto resolve = [host]<class T>(T& dest, const char* name) {
            dest = std::bit_cast<T>(GetProcAddress(host, name));
            return dest != nullptr;
        };
        std::uint32_t (*get_version)() = nullptr;
        return resolve(get_version, "obs_get_version") && (get_version() >> 24) == (version >> 24) &&
               resolve(register_encoder, "obs_register_encoder_s") && resolve(get_int, "obs_data_get_int") &&
               resolve(set_default_int, "obs_data_set_default_int") &&
               resolve(properties_create, "obs_properties_create") && resolve(add_int, "obs_properties_add_int") &&
               resolve(get_audio_settings, "obs_get_audio_info") && resolve(encoder_audio, "obs_encoder_audio") &&
               resolve(audio_info, "audio_output_get_info") && resolve(set_error, "obs_encoder_set_last_error");
    }
};
}
