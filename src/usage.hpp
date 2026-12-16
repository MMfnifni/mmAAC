#pragma once

namespace mmAAC {
inline constexpr char usage[] = R"(Usage: mmAAC [options] -if INPUT [-if NEXT ...] -of OUTPUT

Input and output
  -if FILE             WAV or raw PCM. Use - for stdin.
  -of FILE             M4A/MP4 by default. Use .aac, .adts or - (stdout) for ADTS.
  -ignorelength        Read WAV data to EOF. Automatic for stdin with data size 0xffffffff.
  -raw FORMAT          Interleaved PCM: u8, s16le, s24le, s32le or f32le.
  -ar HZ -ac CHANNELS  Sample rate and channel count, both required with -raw.
  -adts | -mp4         Override the output format. MP4 requires a file.
  -stream              Low-latency ADTS, single-threaded, one pass.

Rate control
  -q QUALITY           VBR quality, 0 to 1 (default 0.5).
  -br BPS              Average bitrate (bit/s).
  -cbr BPS             Constant bitrate (bit/s).
  -2pass               Two-pass encoding with -br (file input only).
  -2passperiod MS      Two-pass interval in ms.

Coding
  -lc | -he | -hev2    AAC-LC, HE-AAC or HE-AAC v2.
  -profile NAME        home, ipod, mobile or audiophile (shared settings).
  -help | -?           Show help.

Examples
  mmAAC -q 0.65 -if album.wav -of album.m4a
  mmAAC -lc -br 768000 -if studio.wav -of studio.m4a
  mmAAC -hev2 -br 32000 -if - -of stream.m4a
  mmAAC -lc -cbr 128000 -if input.wav -of output.aac
  mmAAC -stream -raw s16le -ar 48000 -ac 2 -lc -cbr 128000 -if - -of -
)";
}
