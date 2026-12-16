"""HE-AAC の構成・予算・復号を検査する。引数は mmAAC の実行ファイルである。

--full で全対応周波数のコンテナ比較，--ffmpeg で FFmpeg を使用する復号試験を追加する。
"""
import argparse
from array import array
from itertools import product
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from stream_io import box

FULL = False
FFMPEG = None
RATES = (96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000)
PROFILES = (("-he", 1), ("-he", 2), ("-hev2", 2))
BLOCK = 2048


def pulses(channels):
    # 無音，打音，逆相，片側だけの音を繰り返し，短窓と左右差の符号量が変わるようにする。
    data = array("f")
    for i in range(8 * BLOCK + 11):
        tone = 0.6 * math.sin(math.tau * i / 41)
        left = tone if i % BLOCK < 223 else 0
        data.append(left)
        if channels == 2:
            data.append(-left if i % 4096 < BLOCK else tone * 0.25)
    return data.tobytes()


class ExtendedProfiles(unittest.TestCase):
    def encode(self, profile, channels, rate, pcm, *options, output="-", accept=True):
        command = [EXE, "-raw", "f32le", "-ar", str(rate), "-ac", str(channels),
                   profile, *options, "-if", "-", "-of", output]
        result = subprocess.run(command, input=pcm, capture_output=True, timeout=15)
        if accept:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(result.stdout, "失敗前にパケットが出力された")
        return result.stdout

    def check_adts(self, data, profile, channels, rate, block_count):
        offset = 0
        units = []
        for _ in range(block_count):
            header = data[offset:offset + 7]
            self.assertEqual(len(header), 7)
            self.assertEqual(header[:2], b"\xff\xf1")
            self.assertEqual(header[2] >> 6, 1)
            self.assertEqual((header[2] >> 2) & 15, RATES.index(rate // 2))
            core_channels = ((header[2] & 1) << 2) | (header[3] >> 6)
            self.assertEqual(core_channels, 1 if profile == "-hev2" else channels)
            size = ((header[3] & 3) << 11) | (header[4] << 3) | (header[5] >> 5)
            self.assertGreater(size, 7)
            self.assertLessEqual(size, 7 + 768 * core_channels)
            self.assertEqual(header[6] & 3, 0)
            units.append(data[offset+7:offset+size])
            offset += size
        self.assertEqual(offset, len(data))
        return b"".join(units)

    def decode(self, path, *options):
        result = subprocess.run([FFMPEG, "-nostdin", "-loglevel", "error", "-xerror",
                                 "-i", path, *options, "-f", "f32le", "-"],
                                capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stderr)
        decoded = array("f")
        decoded.frombytes(result.stdout)
        self.assertTrue(all(math.isfinite(x) for x in decoded))
        return decoded

    def test_all_containers(self):
        if not FULL:
            self.skipTest("全周波数の比較には --full を指定する")
        with tempfile.TemporaryDirectory() as temp:
            adts = Path(temp) / "sample.aac"
            m4a = Path(temp) / "sample.m4a"
            for profile, channels in PROFILES:
                pcm = pulses(channels)[:8 * BLOCK * 4 * channels]
                bitrate = "64000" if profile == "-he" and channels == 2 else "32000"
                controls = (("-cbr", bitrate), ("-br", bitrate), ("-q", "0"), ("-q", "1"))
                for rate, control in product(RATES[:9], controls):
                    with self.subTest(profile=profile, channels=channels, rate=rate, control=control):
                        args = (profile, channels, rate, pcm, *control)
                        self.encode(*args, output=adts)
                        self.encode(*args, output=m4a)
                        units = self.check_adts(adts.read_bytes(), profile, channels, rate, 10)
                        data = m4a.read_bytes()
                        self.assertEqual(box(data, b"mdat"), units)
                        table = data
                        for name in b"moov trak mdia minf stbl stsd".split():
                            table = box(table, name)
                        mp4a = box(table[8:], b"mp4a")
                        esds = box(mp4a[28:], b"esds")
                        self.assertEqual(esds[24], 5)
                        config = esds[26:26+esds[25]]
                        core, output = RATES.index(rate // 2), RATES.index(rate)
                        if channels == 1:
                            # モノラルでは同期拡張で SBR を有効にし，PS を明示的に無効とする。
                            expected = f"00010{core:04b}0001000{0x2b7:011b}001011{output:04b}{0x548:011b}0"
                        else:
                            kind, count = (29, 1) if profile == "-hev2" else (5, 2)
                            expected = f"{kind:05b}{core:04b}{count:04b}{output:04b}00010000"
                        self.assertEqual("".join(f"{x:08b}" for x in config),
                                         expected.ljust((len(expected) + 7) // 8 * 8, "0"))
                        if FFMPEG:
                            self.assertEqual(len(self.decode(m4a)), 8 * BLOCK * channels)
                            # ADTS のモノラルは復号器によって左右同一の二音として扱われる。
                            self.assertEqual(len(self.decode(adts, "-ac", str(channels))), 10 * BLOCK * channels)

    def test_lowest_quality(self):
        for profile, channels in PROFILES:
            pcm = pulses(channels)
            for rate in RATES[:9]:
                with self.subTest(profile=profile, channels=channels, rate=rate):
                    data = self.encode(profile, channels, rate, pcm, "-q", "0")
                    self.check_adts(data, profile, channels, rate, 9 + 2)

    def test_short_window_budget(self):
        # 先頭の無音だけでは収まる設定でも，短窓と最小限の左右差が入らなければ開始前に拒否する。
        for (profile, channels), minimum in zip(PROFILES, (14, 21, 23)):
            pcm = pulses(channels)
            bitrate = math.ceil(minimum * 8 * 48000 / BLOCK)
            with self.subTest(profile=profile, channels=channels):
                self.encode(profile, channels, 48000, pcm, "-cbr", str(bitrate - 1), accept=False)
                data = self.encode(profile, channels, 48000, pcm, "-cbr", str(bitrate))
                self.check_adts(data, profile, channels, 48000, 9 + 2)
                self.assertEqual(len(data), 11 * 7 + 11 * BLOCK * bitrate // (48000 * 8))

    def test_isolated_high_band(self):
        if not FFMPEG:
            self.skipTest("復号試験には --ffmpeg を指定する")
        # 低域がほぼ無音でも，高域の強い持続音のエネルギーを失わないことを調べる。
        # 合成時は近い帯域の周波数になるので，波形の標本単位での一致は要求しない。
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "tone.m4a"
            for profile, channels in PROFILES:
                with self.subTest(profile=profile, channels=channels):
                    tone = array("f", (0.2 * math.sin(math.tau * 8400 * i / 48000)
                                       for i in range(24 * BLOCK) for _ in range(channels)))
                    bitrate = 64000 if profile == "-he" and channels == 2 else 32000
                    self.encode(profile, channels, 48000, tone.tobytes(), "-cbr", str(bitrate), output=path)
                    decoded = self.decode(path, "-af", "highpass=f=6000")
                    self.assertEqual(len(decoded), len(tone))
                    middle = decoded[5 * BLOCK * channels:-5 * BLOCK * channels]
                    level = math.sqrt(sum(x * x for x in middle) / len(middle))
                    self.assertGreater(level, 0.06)
                    self.assertLess(level, 0.25)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("encoder", type=Path)
    parser.add_argument("--ffmpeg", type=Path)
    parser.add_argument("--full", action="store_true")
    args, extra = parser.parse_known_args()
    EXE = args.encoder.resolve(strict=True)
    FULL = args.full
    FFMPEG = args.ffmpeg
    unittest.main(argv=[sys.argv[0], *extra])
