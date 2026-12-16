"""CLI の引数と WAV ヘッダーの境界条件を検証する。引数は mmAAC.exe のパスである。"""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


def chunk(name, data):
    return struct.pack("<4sI", name, len(data)) + data + bytes(len(data) % 2)


def riff(*chunks):
    return chunk(b"RIFF", b"WAVE" + b"".join(chunks))


def fmt(tag=1, bits=16, channels=2, rate=48000, align=None, byte_rate=None, extension=b""):
    if align is None:
        align = channels * (bits // 8)
    if byte_rate is None:
        byte_rate = rate * align
    return chunk(b"fmt ", struct.pack("<HHIIHH", tag, channels, rate, byte_rate, align, bits) + extension)


def extended(tag=1, valid=24, mask=3, size=22):
    guid = struct.pack("<IHH", tag, 0, 0x10) + bytes.fromhex("800000aa00389b71")
    return fmt(0xfffe, 32, extension=struct.pack("<HHI", size, valid, mask) + guid)


SAMPLES = [i * 137 % 65536 - 32768 for i in range(9216)]
PCM = struct.pack(f"<{len(SAMPLES)}h", *SAMPLES)
DATA = chunk(b"data", PCM)
WAV = riff(fmt(), DATA)
IO = ["-if", "-", "-of", "-"]


class InputValidation(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name)

    def invoke(self, args=IO, data=WAV, expected=0):
        result = subprocess.run([EXE, *args], input=data, capture_output=True, cwd=self.work,
                                timeout=10, env=dict(os.environ, MMAAC_THREADS="1"))
        self.assertEqual(result.returncode, expected, result.stderr)
        if expected:
            self.assertEqual(result.stdout, b"")
            self.assertIn(b"error", result.stderr)
        return result

    def test_missing_and_malformed_values_keep_existing_output(self):
        target = self.work / "音声.aac"
        target.write_bytes(b"saved")
        for options in (["-q"], ["-if"], ["-profile"], ["-if", ""], ["-q", "-lc"],
                        ["-q", "abc"], ["-q", "."], ["-br", "0"], ["-cbr", "-1"],
                        ["-2passperiod", "1" * 32], ["-2passperiod", "-1"], ["-profile", "-he"],
                        ["-2pass"], ["-ar", "48000Hz"], ["-ac", "0"], ["-raw", "f64le"]):
            with self.subTest(options=options):
                self.invoke(["-if", "-", "-of", target.name, *options], expected=1)
                self.assertEqual(target.read_bytes(), b"saved")
        self.invoke(["-if", "-", "-of", "-lc"], expected=1)
        self.assertFalse((self.work / "-lc").exists())
        self.invoke(["-if", "-", "-of", ""], expected=1)

    def test_compatible_numbers_and_option_priority(self):
        # 十進の接頭部，D 指数，後勝ちのレート指定，先勝ちの出力指定を維持する。
        ref = self.invoke(["-lc", "-q", "0.5", *IO]).stdout
        for q in (" .5", "+5D-1", "0.5extra"):
            with self.subTest(q=q):
                args = ["-unknown", "-br", "96000", "-q", q, "-he", "-lc", *IO, "-of", "ignored"]
                result = self.invoke(args)
                self.assertEqual(result.stdout, ref)
                self.assertIn(b"warning", result.stderr)
                self.assertFalse((self.work / "ignored").exists())
        self.assertEqual(self.invoke(["-q", "2", *IO]).stdout, self.invoke(["-q", "1", *IO]).stdout)
        self.assertEqual(self.invoke(["-br", "128000bps", *IO]).stdout,
                         self.invoke(["-br", "128000", *IO]).stdout)

    def test_valid_chunk_layouts(self):
        ref = self.invoke().stdout
        # 奇数長の未知チャンクと末尾のメタデータを音声として解釈しない。
        padded = riff(chunk(b"JUNK", b"x"), fmt(), chunk(b"LIST", b"abc"), DATA, chunk(b"JUNK", b"1234"))
        self.assertEqual(self.invoke(data=padded).stdout, ref)
        integers = struct.pack(f"<{len(SAMPLES)}i", *(x << 16 for x in SAMPLES))
        floats = struct.pack(f"<{len(SAMPLES)}f", *(x / 32768 for x in SAMPLES))
        for header, samples in ((extended(), integers), (extended(3, 32), floats),
                                (fmt(3, 32), floats), (fmt(3, 32, extension=b"\0\0"), floats)):
            self.assertEqual(self.invoke(data=riff(header, chunk(b"data", samples))).stdout, ref)

    def test_bad_headers_fail_before_first_packet(self):
        for header in (fmt(align=2), fmt(align=0), fmt(byte_rate=1), fmt(channels=0),
                       extended(valid=33), extended(3, 24), extended(mask=4), extended(size=24),
                       fmt(3, 32, extension=b"\1\0"), fmt(bits=24, align=8)):
            with self.subTest(header=header):
                self.invoke(data=riff(header, DATA), expected=1)
        for malformed in (riff(DATA), riff(fmt(), fmt(), DATA), riff(fmt(), chunk(b"data", PCM[:-2])),
                          WAV[:4] + struct.pack("<I", len(WAV) - 9) + WAV[8:]):
            with self.subTest(size=len(malformed)):
                self.invoke(data=malformed, expected=1)

    def test_truncated_input_and_ignore_length(self):
        target = self.work / "out.aac"
        target.write_bytes(b"saved")
        self.invoke(["-if", "-", "-of", target.name], data=WAV[:-4], expected=1)
        self.assertEqual(target.read_bytes(), b"saved")
        # -ignorelength は長さのみを無視する。ヘッダーの形式や標本境界は検証する。
        unknown = WAV[:4] + bytes(4) + WAV[8:40] + bytes(4) + PCM
        args = ["-ignorelength", *IO]
        self.assertEqual(self.invoke(args, unknown).stdout, self.invoke().stdout)
        self.invoke(args, riff(fmt(align=2), DATA), expected=1)
        self.invoke(args, unknown[:45], expected=1)
        self.invoke(args, unknown[:46], expected=1)


if __name__ == "__main__":
    EXE = str(Path(sys.argv.pop(1)).resolve(strict=True))
    unittest.main()
