"""標準ライブラリだけで実行する。起動例は python tests/stream_io.py build/x64/Release/mmAAC.exe である。"""
import io
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import wave


RATE = 48000
FRAMES = 20 * 1024 + 317
LC = ["-lc", "-cbr", "128000"]
STDIO = ["-if", "-", "-of", "-"]
ENV = os.environ.copy()
ENV.pop("MMAAC_THREADS", None)


def pcm_args(fmt):
    return ["-raw", fmt, "-ar", str(RATE), "-ac", "2"]


def pcm(fmt):
    # 全形式で同じ値を正確に表せるよう，8 ビット相当の振幅にそろえる。
    x = [(i * 17 % 243) - 121 for i in range(2 * FRAMES)]
    if fmt == "u8":
        return bytes(v + 128 for v in x)
    if fmt == "f32le":
        return struct.pack(f"<{len(x)}f", *(v / 128 for v in x))
    width = {"s16le": 2, "s24le": 3, "s32le": 4}[fmt]
    return b"".join((v << (8 * (width - 1))).to_bytes(width, "little", signed=True) for v in x)


def wav(data):
    out = io.BytesIO()
    with wave.open(out, "wb") as w:
        w.setparams((2, 2, RATE, 0, "NONE", ""))
        w.writeframes(data)
    return out.getvalue()


PCM = pcm("s16le")
WAV = wav(PCM)


def frame_length(header):
    return ((header[3] & 3) << 11) | (header[4] << 3) | (header[5] >> 5)


def box(data, wanted):
    # mdat は拡張サイズを使う。音声データ内に偶然現れた文字列を拾わない。
    i = 0
    while i < len(data):
        size, name = struct.unpack_from(">I4s", data, i)
        header = 8
        if size == 1:
            size, = struct.unpack_from(">Q", data, i + 8)
            header = 16
        if not header <= size <= len(data) - i:
            raise ValueError("MP4 ボックスのサイズが不正")
        if name == wanted:
            return data[i + header:i + size]
        i += size
    raise ValueError(f"{wanted!r} が見つからない")


class StreamIO(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)

    def invoke(self, args, data=WAV, expected=0, env=ENV):
        result = subprocess.run([EXE, *args], input=data, capture_output=True,
                                cwd=self.work, env=env, timeout=15)
        self.assertEqual(result.returncode, expected, result.stderr)
        return result.stdout

    def packets(self, data, index=3, channels=2):
        i = 0
        units = []
        while i < len(data):
            h = data[i:i + 7]
            self.assertEqual(len(h), 7)
            self.assertEqual(h[:2], b"\xff\xf1")  # MPEG-4，CRC なし
            self.assertEqual(h[2] >> 6, 1)  # AAC-LC のコア
            self.assertEqual((h[2] >> 2) & 15, index)
            self.assertEqual(((h[2] & 1) << 2) | (h[3] >> 6), channels)
            self.assertEqual(h[6] & 3, 0)  # 1 ヘッダーに 1 フレーム
            size = frame_length(h)
            self.assertGreater(size, 7)
            self.assertLessEqual(i + size, len(data))
            units.append(data[i + 7:i + size])
            i += size
        self.assertTrue(units)
        return units

    def test_adts_matches_mp4(self):
        for args, index, channels in [
            (LC, 3, 2), (["-q", "0.63"], 3, 2), (["-br", "128000"], 3, 2),
            (["-he", "-cbr", "64000"], 6, 2), (["-hev2", "-cbr", "32000"], 6, 1)
        ]:
            with self.subTest(args=args):
                units = self.packets(self.invoke(args + STDIO), index, channels)
                hop, delay = (1024, 1024) if index == 3 else (2048, 4096)
                self.assertEqual(len(units), (FRAMES + delay + hop - 1) // hop)
                self.assertEqual(self.invoke(args + ["-if", "-", "-of", "基準.m4a"],
                                             env=dict(ENV, MMAAC_THREADS="4")), b"")
                mp4 = (self.work / "基準.m4a").read_bytes()
                self.assertEqual(box(mp4, b"mdat"), b"".join(units))
                table = mp4
                for name in b"moov trak mdia minf stbl stsz".split():
                    table = box(table, name)
                self.assertEqual(table[8:], struct.pack(f">{len(units)+1}I",
                                                        len(units), *map(len, units)))

    def test_raw_formats(self):
        expected = self.invoke(LC + STDIO)
        for fmt in ("u8", "s16le", "s24le", "s32le", "f32le"):
            with self.subTest(fmt=fmt):
                self.assertEqual(self.invoke(LC + pcm_args(fmt) + STDIO, pcm(fmt)), expected)

    def test_channel_layout(self):
        for channels in (1, 2, 3, 4, 5, 6, 8):
            with self.subTest(channels=channels):
                args = ["-lc", "-raw", "s16le", "-ar", "44100", "-ac", str(channels)]
                data = self.invoke(args + STDIO, bytes(2 * channels * 2048))
                config = 0 if channels in (4, 8) else channels
                units = self.packets(data, 4, config)
                if not config:
                    self.assertEqual(units[0][0] >> 5, 5)  # 先頭要素は配置情報

    def test_named_outputs(self):
        (self.work / "音源.wav").write_bytes(WAV)
        expected = self.invoke(LC + STDIO)
        for name, options in [("音声.AAC", []), ("音声.adts", []), ("音声.bin", ["-adts"])]:
            args = LC + options + ["-if", "音源.wav", "-of", name]
            self.assertEqual(self.invoke(args, b""), b"")
            self.assertEqual((self.work / name).read_bytes(), expected)
        self.invoke(LC + ["-mp4", "-if", "-", "-of", "音声.AAC"])
        self.assertTrue(box((self.work / "音声.AAC").read_bytes(), b"ftyp"))

    def test_live_before_eof(self):
        # 標準入力を開いたまま最初の 1 フレームと先読み分だけ送り，完全な 1 パケットを受け取る。
        # Windows の匿名パイプには select が使えないので，停止時は別スレッドから終了させる。
        expected = self.invoke(LC + STDIO)
        header = WAV[:-len(PCM)]
        unknown = header[:4] + b"\xff" * 4 + header[8:-4] + b"\xff" * 4
        for args, prefix, env in [([], unknown, ENV), (["-ignorelength"], unknown, ENV),
                                  (["-stream"] + pcm_args("s16le"), b"", dict(ENV, MMAAC_THREADS="8"))]:
            with self.subTest(args=args), subprocess.Popen(
                [EXE, *LC, *args, *STDIO], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, cwd=self.work, env=env
            ) as p:
                end = 4 * (1600 if "-stream" in args else 2048)
                timer = threading.Timer(15, p.kill)
                timer.start()
                try:
                    for part in (prefix, PCM[:3], PCM[3:4099], PCM[4099:end]):
                        p.stdin.write(part)
                        p.stdin.flush()
                    h = p.stdout.read(7)
                    self.assertEqual(h, expected[:7])
                    first = h + p.stdout.read(frame_length(h) - 7)
                    self.assertIsNone(p.poll())
                    rest, errors = p.communicate(PCM[end:])
                    self.assertEqual(p.returncode, 0, errors)
                    self.assertEqual(first + rest, expected)
                finally:
                    timer.cancel()
                    if p.poll() is None:
                        p.kill()

    def test_short_input(self):
        # 無入力のときは配信用の無音パケットを追加しない。
        self.assertEqual(self.invoke(LC + pcm_args("s16le") + STDIO, b""), b"")
        for size in (1, 576, 1024, 1600, 2048):
            with self.subTest(size=size):
                units = self.packets(self.invoke(LC + STDIO, wav(PCM[:4 * size])))
                self.assertEqual(len(units), 1 + (size + 1023) // 1024)

    def test_invalid_input(self):
        for args in [["-mp4"], ["-stream", "-mp4"], ["-br", "128000", "-2pass"],
                     ["-raw", "s16le"], ["-raw", "s16le", "-ar", "48000"],
                     ["-raw", "s16le", "-ac", "2"], pcm_args("s16be")]:
            with self.subTest(args=args):
                self.assertEqual(self.invoke(args + STDIO, expected=1), b"")
        # 片側のチャンネルだけの入力と，標本途中の切断をそれぞれ検査する。
        for size in (2, 3):
            self.assertEqual(self.invoke(LC + pcm_args("s16le") + STDIO, PCM[:size], 1), b"")

    def test_broken_output_pipe(self):
        reader, writer = os.pipe()
        os.close(reader)
        with os.fdopen(writer, "wb") as sink:
            p = subprocess.run([EXE, *LC, *STDIO], input=wav(PCM[:2048]), stdout=sink,
                               stderr=subprocess.PIPE, cwd=self.work, env=ENV, timeout=10)
        self.assertEqual(p.returncode, 1, p.stderr)


if __name__ == "__main__":
    EXE = str(Path(sys.argv.pop(1)).resolve(strict=True))
    unittest.main()
