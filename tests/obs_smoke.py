"""Windows x64 版 OBS の実際の音声経路を使う。録画や配信は行わない。

python tests/obs_smoke.py --obs OBS-Studio --plugin mmaac-encoder/mmaac-encoder.dll
比較時には --compare --packets 508 --pcm music.f32 を追加する。
"""
import argparse
from array import array
from contextlib import ExitStack
import ctypes as c
from dataclasses import dataclass, field
import math
import os
from pathlib import Path
import statistics
import tempfile
import threading
import time
from typing import NamedTuple


RATE = 48000
BLOCK = 1024
SINK = b"mmaac_test_sink"


class Profile(NamedTuple):
    bitrate: int
    frame: int
    delay: int
    asc: str
    element: int
    limits: tuple


PROFILES = {
    "mmaac_lc": Profile(160, 1024, 1024, "1190", 1, (64, 320, 16)),
    "mmaac_he": Profile(64, 2048, 4096, "2b118800", 1, (48, 128, 16)),
    "mmaac_hev2": Profile(32, 2048, 4096, "eb098800", 0, (24, 64, 8)),
}


class Observation(NamedTuple):
    inputs: int
    pts: int
    dts: int
    timebase: tuple
    element: int
    size: int
    elapsed_ms: float
    end_ns: int


@dataclass
class Track:
    name: str
    encoder: int
    bitrate: int
    rows: list = field(default_factory=list)

# libobs の公開構造体は，サイズを指定できるものと読み取り専用のものを先頭の必要部分に限る。
Ptr, Str, Size = c.c_void_p, c.c_char_p, c.c_size_t
Bool, U32, U64, I64 = c.c_bool, c.c_uint32, c.c_uint64, c.c_int64
Callback = c.CFUNCTYPE


class Packet(c.Structure):
    _fields_ = [("data", Ptr), ("size", Size), ("pts", I64), ("dts", I64),
                ("num", c.c_int), ("den", c.c_int), ("kind", c.c_int), ("keyframe", Bool),
                ("usec", I64), ("sys_usec", I64), ("priority", c.c_int), ("drop_priority", c.c_int),
                ("track", Size), ("encoder", Ptr)]


class OutputInfo(c.Structure):
    _fields_ = [("id", Str), ("flags", U32), ("name", Callback(Ptr, Ptr)),
                ("create", Callback(Ptr, Ptr, Ptr)), ("destroy", Callback(None, Ptr)),
                ("start", Callback(Bool, Ptr)), ("stop", Callback(None, Ptr, U64)),
                ("video", Ptr), ("audio", Ptr), ("packet", Callback(None, Ptr, c.POINTER(Packet)))]


class Format(c.Structure):
    _fields_ = [("sample_rate", U32), ("speakers", c.c_int)]


class ModuleInfo(c.Structure):
    _fields_ = [("binary", Str), ("data", Str)]


class Mix(c.Structure):
    _fields_ = [("planes", Ptr * 8)]


Input = Callback(Bool, Ptr, U64, U64, c.POINTER(U64), U32, c.POINTER(Mix))


class AudioInfo(c.Structure):
    _fields_ = [("name", Str), ("sample_rate", U32), ("format", c.c_int),
                ("speakers", c.c_int), ("input", Input), ("param", Ptr)]


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


def pcm(path, packets):
    if path is None:
        return [array("f", (0.4 * math.sin(math.tau * hz * i / RATE)
                            for i in range(BLOCK * 32))) for hz in (375, 750)]
    # 長い音源からは必要な部分だけを読み，短ければ完全なブロックを繰り返す。
    data = array("f")
    with path.open("rb") as f:
        data.frombytes(f.read((packets + 8) * BLOCK * 2 * 2 * 4))
    check(len(data) >= 2 * BLOCK and len(data) % 2 == 0, "ステレオ PCM の長さが不正")
    return data[::2], data[1::2]


class Host:
    def __init__(self, dll, planes):
        self.lib = dll
        self.planes = planes
        self.done = threading.Event()
        self.title = c.create_string_buffer(b"mmAAC test")
        # OBS_OUTPUT_AUDIO | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK_AUDIO
        self.output = OutputInfo(SINK, 2 | 4 | 16, Callback(Ptr, Ptr)(lambda _: c.addressof(self.title)),
                                 Callback(Ptr, Ptr, Ptr)(lambda _, out: out),
                                 Callback(None, Ptr)(lambda _: None), Callback(Bool, Ptr)(self.start),
                                 Callback(None, Ptr, U64)(self.stop), None, None,
                                 Callback(None, Ptr, c.POINTER(Packet))(self.receive))
        # AUDIO_FORMAT_FLOAT_PLANAR，SPEAKERS_STEREO
        self.audio = AudioInfo(b"test_audio", RATE, 8, 2, Input(self.feed), None)

    def api(self, name, result, *args):
        fn = getattr(self.lib, name)
        fn.restype, fn.argtypes = result, args
        return fn

    def load(self, dll, data):
        module = Ptr()
        status = self.api("obs_open_module", c.c_int, c.POINTER(Ptr), Str, Str)(
            c.byref(module), str(dll).encode(), str(data).encode())
        check(status == 0 and self.api("obs_init_module", Bool, Ptr)(module),
              f"{dll} を読み込めない ({status})")

    def discover(self, dll):
        # 直接指定で読み込めても，フォルダー名の拡張子処理などで通常起動時に見つからない場合がある。
        paths = []

        @Callback(None, Ptr, c.POINTER(ModuleInfo))
        def found(_, info):
            paths.append((Path(info.contents.binary.decode()), Path(info.contents.data.decode())))

        template = dll.parent.parent / "%module%"
        self.api("obs_add_module_path", None, Str, Str)(
            template.as_posix().encode(), (template / "data").as_posix().encode())
        self.api("obs_find_modules2", None, type(found), Ptr)(found, None)
        for binary, data in paths:
            if binary == dll:
                self.load(binary, data)
                return
        raise RuntimeError(f"プラグインを自動検出できない {dll}")

    def start(self, out):
        return all(self.api(fn, Bool, Ptr, U32)(out, 0) for fn in (
            "obs_output_can_begin_data_capture", "obs_output_initialize_encoders",
            "obs_output_begin_data_capture"))

    def check_settings(self, name):
        # 詳細出力の設定画面は，エンコーダー作成前に既定値と範囲を問い合わせる。
        api, key = self.api, name.encode()
        title = api("obs_encoder_get_display_name", Str, Str)(key)
        check(title and title.startswith(b"mmAAC "), f"{name} の表示名が不正")
        with ExitStack() as stack:
            settings = api("obs_encoder_defaults", Ptr, Str)(key)
            check(settings, f"{name} の既定値なし")
            stack.callback(api("obs_data_release", None, Ptr), settings)
            bitrate = api("obs_data_get_int", I64, Ptr, Str)(settings, b"bitrate")
            props = api("obs_get_encoder_properties", Ptr, Str)(key)
            check(props, f"{name} の設定項目なし")
            stack.callback(api("obs_properties_destroy", None, Ptr), props)
            prop = api("obs_properties_get", Ptr, Ptr, Str)(props, b"bitrate")
            check(prop, f"{name} のビットレート設定なし")
            low, high, step = (api("obs_property_int_" + part, c.c_int, Ptr)(prop)
                               for part in ("min", "max", "step"))
            profile = PROFILES[name]
            check(bitrate == profile.bitrate and (low, high, step) == profile.limits
                  and bitrate in range(low, high + 1, step),
                  f"{name} のビットレート候補が不正")

    def stop(self, out, timestamp):
        self.api("obs_output_end_data_capture", None, Ptr)(out)

    def feed(self, param, start, end, timestamp, active, mixes):
        if not active:
            return False
        index = len(self.submitted) % (len(self.planes[0]) // BLOCK)
        for track in range(len(self.tracks)):
            if active & (1 << track):
                for ch, samples in enumerate(self.planes):
                    c.memmove(mixes[track].planes[ch], samples.buffer_info()[0] + index * BLOCK * 4, BLOCK * 4)
        timestamp[0] = start
        self.submitted.append(time.perf_counter_ns())
        return True

    def receive(self, param, packet):
        # 入力がそろってから出力に届くまでを測る。OBS と Python の呼び出し時間を含む。
        end = time.perf_counter_ns()
        p = packet.contents if packet else None
        if (not p or not p.size or not p.data or not self.submitted or p.track >= len(self.tracks)
                or p.encoder != self.tracks[p.track].encoder):
            self.failed = True
            self.done.set()
            return
        elapsed = (end - self.submitted[-1]) / 1e6
        element = c.c_ubyte.from_address(p.data).value >> 5
        self.tracks[p.track].rows.append(Observation(
            len(self.submitted), p.pts, p.dts, (p.num, p.den), element, p.size, elapsed, end))
        if all(len(t.rows) >= self.count for t in self.tracks):
            self.done.set()

    def attach(self, stack, audio, out, index, name):
        api = self.api
        profile = PROFILES.get(name)
        bitrate = profile.bitrate if profile else 160
        settings = api("obs_data_create", Ptr)()
        stack.callback(api("obs_data_release", None, Ptr), settings)
        api("obs_data_set_int", None, Ptr, Str, I64)(settings, b"bitrate", bitrate)
        encoder = api("obs_audio_encoder_create", Ptr, Str, Str, Ptr, Size, Ptr)(
            name.encode(), name.encode(), settings, index, None)
        check(encoder, f"{name} を作成できない")
        stack.callback(api("obs_encoder_release", None, Ptr), encoder)
        api("obs_encoder_set_audio", None, Ptr, Ptr)(encoder, audio)
        api("obs_output_set_audio_encoder", None, Ptr, Ptr, Size)(out, encoder, index)
        return Track(name, encoder, bitrate)

    def check_inactive(self):
        # OBS 33 は符号化セッションが存在しなくても遅延の問い合わせをプラグインに転送する。
        for track in self.tracks:
            if track.name in PROFILES:
                delay = self.api("obs_encoder_get_priming_samples", U32, Ptr)(track.encoder)
                check(delay == 0, f"{track.name} の停止中の遅延量が不正")

    def run(self, names, count, repeats=1):
        api = self.api
        with ExitStack() as stack:
            audio = Ptr()
            result = api("audio_output_open", c.c_int, c.POINTER(Ptr), c.POINTER(AudioInfo))(
                c.byref(audio), c.byref(self.audio))
            check(result == 0, "音声入力を開けない")
            stack.callback(api("audio_output_close", None, Ptr), audio)
            stack.callback(api("obs_wait_for_destroy_queue", None))
            out = api("obs_output_create", Ptr, Str, Str, Ptr, Ptr)(SINK, b"test_out", None, None)
            check(out, "出力を作成できない")
            stack.callback(api("obs_output_release", None, Ptr), out)
            self.tracks = [self.attach(stack, audio, out, i, name) for i, name in enumerate(names)]
            self.check_inactive()
            for _ in range(repeats):
                self.done.clear()
                self.count, self.submitted, self.failed = count, [], False
                for track in self.tracks:
                    track.rows.clear()
                check(api("obs_output_start", Bool, Ptr)(out), f"{names} を開始できない")
                try:
                    check(self.done.wait(count * 2048 / RATE * 2 + 3) and not self.failed,
                          f"{names} の出力が不正")
                    for track in self.tracks:
                        self.verify(track, count)
                finally:
                    api("obs_output_stop", None, Ptr)(out)
                limit = time.monotonic() + 2
                while api("obs_output_active", Bool, Ptr)(out):
                    check(time.monotonic() < limit, "出力を停止できない")
                    time.sleep(0.01)
                self.check_inactive()

    def verify(self, track, count):
        name, encoder, rows = track.name, track.encoder, track.rows[:]
        profile = PROFILES.get(name)
        frame = self.api("obs_encoder_get_frame_size", Size, Ptr)(encoder)
        delay = self.api("obs_encoder_get_priming_samples", U32, Ptr)(encoder)
        data, size = Ptr(), Size()
        extra = self.api("obs_encoder_get_extra_data", Bool, Ptr, c.POINTER(Ptr), c.POINTER(Size))
        check(extra(encoder, c.byref(data), c.byref(size)) and data and size.value, "構成情報なし")
        asc = c.string_at(data, size.value).hex()
        if profile:
            check(not extra(encoder, None, c.byref(size)) and not extra(encoder, c.byref(data), None),
                  f"{name} の構成情報の引数検査が不正")
            check((frame, delay, asc) == (profile.frame, profile.delay, profile.asc),
                  f"{name} の構成が不正 {frame} {delay} {asc}")
            # 最初のフレームに続き，先読み用のもう一フレームがそろった時点で届く。
            check(rows[0].inputs * BLOCK == 2 * frame, f"{name} の初回出力時期が不正")
        size_sum = 0
        for i, row in enumerate(rows):
            check(row.pts == row.dts == i * frame - delay and row.timebase == (1, RATE),
                  f"{name} の時刻が不正 {i=} {row.pts=} {row.dts=}")
            if profile:
                check(row.element == profile.element, f"{name} の AAC 構文要素が不正 {i=}")
                # 端数バイトを各トラックで独立に繰り越し，再開時にはゼロに戻す。
                size_sum += row.size
                check(size_sum == (i + 1) * track.bitrate * 1000 * frame // (8 * RATE),
                      f"{name} の累積符号量が不正 {i=} {size_sum=}")
            check((row.inputs - rows[0].inputs) * BLOCK == i * frame, f"{name} の出力間隔が不正")
        if len(self.tracks) > 1:
            return
        measured = rows[8 if count > 8 else 0:count]
        times = sorted(r.elapsed_ms for r in measured)
        # パケット内に先頭標本を含む最初の入力ブロックから測る。時刻が境界からずれる形式も扱う。
        latencies = []
        for row in measured:
            index = (row.pts + BLOCK - 1) // BLOCK
            if 0 <= index < row.inputs and index * BLOCK < row.pts + frame:
                latencies.append((row.end_ns - self.submitted[index]) / 1e6)
        latency = f"{statistics.median(latencies):.4f} ms" if latencies else "未到達"
        # 最初のパケットは負の時刻で始まる。時刻ゼロを含むパケットを別に調べる。
        first_audio = next((r.inputs for r in rows if r.pts <= 0 < r.pts + frame), None)
        print(f"{name} {track.bitrate} kb/s  frame={frame} priming={delay} ASC={asc} "
              f"初回入力ブロック数={rows[0].inputs} 時刻ゼロまでの入力ブロック数={first_audio} 測定数={len(times)} "
              f"中央値={statistics.median(times):.4f} ms P95={times[math.ceil(.95 * len(times))-1]:.4f} ms "
              f"最大={times[-1]:.4f} ms 対応する入力からの中央値={latency}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--obs", type=Path, required=True, help="OBS Studio のルート")
    parser.add_argument("--plugin", type=Path, required=True, help="ビルド済みのプラグイン DLL")
    parser.add_argument("--compare", action="store_true", help="OBS 同梱の AAC エンコーダーも比較する")
    parser.add_argument("--pcm", type=Path, help="48 kHz ステレオ，左右交互の f32le")
    parser.add_argument("--packets", type=int, default=24, help="各形式の出力パケット数")
    args = parser.parse_args()
    if args.packets < 1 or os.name != "nt" or c.sizeof(Ptr) != 8:
        parser.error("Windows x64 と正のパケット数が必要")
    root, plugin = args.obs.resolve(strict=True), args.plugin.resolve(strict=True)
    binary = root / "bin/64bit"
    with os.add_dll_directory(str(binary)), tempfile.TemporaryDirectory() as temp, ExitStack() as stack:
        host = Host(c.CDLL(str(binary / "obs.dll")), pcm(args.pcm, args.packets))
        api = host.api
        check(api("obs_startup", Bool, Str, Str, Ptr)(b"en-US", temp.encode(), None), "OBS 起動失敗")
        stack.callback(api("obs_shutdown", None))
        check(api("obs_reset_audio", Bool, c.POINTER(Format))(c.byref(Format(RATE, 2))), "音声初期化失敗")
        api("obs_register_output_s", None, c.POINTER(OutputInfo), Size)(
            c.byref(host.output), c.sizeof(host.output))
        host.discover(plugin)
        if args.compare:
            for module, name in (("obs-ffmpeg", "ffmpeg_aac"), ("coreaudio-encoder", "CoreAudio_AAC")):
                dll = root / "core" / module / (module + ".dll")
                data = dll.parent / "data"
                if not dll.exists():
                    dll = root / "obs-plugins/64bit" / (module + ".dll")
                    data = root / "data/obs-plugins" / module
                if dll.exists():
                    host.load(dll, data)
                if api("obs_get_encoder_codec", Str, Str)(name.encode()) == b"aac":
                    host.run([name], args.packets)
                else:
                    print(f"{name} は未登録のため比較を省略")
        for name in PROFILES:
            check(api("obs_get_encoder_codec", Str, Str)(name.encode()) == b"aac", f"{name} 未登録")
            host.check_settings(name)
            host.run([name], args.packets)
        # 同じ出力を再開しても全トラックの先頭時刻と符号化状態が独立していることを確認する。
        host.run(list(PROFILES), 5, repeats=2)
        print("3 トラックの同時符号化と再開を確認")


if __name__ == "__main__":
    main()
