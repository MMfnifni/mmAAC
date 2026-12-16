"""並列度，二パス，入力の分割に依存しないことと，入力ファイルの保護を検証する。"""
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest

from stream_io import box, wav


def surround(mask):
    # 5.1 の後方配置と側方配置を，チャンネル数を変えずに切り替える。
    pcm = bytes(6 * 2 * 1024)
    guid = bytes.fromhex("0100000000001000800000aa00389b71")
    fmt = struct.pack("<HHIIHHHHI", 65534, 6, 48000, 48000 * 12, 12, 16, 22, 16, mask) + guid
    body = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(pcm)) + pcm
    return b"RIFF" + struct.pack("<I", len(body)) + body


class Pipeline(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.path = Path(work.name)
        # 補正周期・解析窓・ファイル境界が重ならないように，無音と不規則な打音を連結する。
        rng = random.Random(160)
        raw = b"".join(bytes(777 * 4) + rng.randbytes(1403 * 4) for _ in range(34))
        for name, data in (("全体.wav", raw), ("前.wav", raw[:4100]), ("後.wav", raw[4100:])):
            (self.path / name).write_bytes(wav(data))

    def invoke(self, args, threads, sources=("全体.wav",), out="結果.m4a", expected=0):
        inputs = [v for name in sources for v in ("-if", name)]
        run = subprocess.run([EXE, *args, *inputs, "-of", out], cwd=self.path, capture_output=True,
                             timeout=45, env=dict(os.environ, MMAAC_THREADS=str(threads)))
        self.assertEqual(run.returncode, expected, run.stderr)
        return (self.path / out).read_bytes()

    def test_parallel_output(self):
        for options in (["-lc", "-q", "0.6"], ["-lc", "-cbr", "128000"], ["-lc", "-br", "160000"],
                        ["-lc", "-br", "128000", "-2pass", "-2passperiod", "117"],
                        ["-he", "-br", "64000", "-2pass"], ["-hev2", "-cbr", "32000"]):
            reference = self.invoke(options, 1)
            for threads in (2, 7, 16):
                with self.subTest(options=options, threads=threads):
                    self.assertEqual(self.invoke(options, threads), reference)
            # 連結時には章の情報だけが変化し，音声データは変わらない。
            split = self.invoke(options, 5, ("前.wav", "後.wav"))
            self.assertEqual(box(split, b"mdat"), box(reference, b"mdat"))

    def test_input_alias(self):
        original = self.path / "全体.wav"
        before = original.read_bytes()
        for target in ("全体.wav", "全体.WAV"):
            self.invoke(["-lc"], 8, ("前.wav", "全体.wav"), target, 1)
            self.assertEqual(original.read_bytes(), before)
        try:
            os.link(original, self.path / "別名.wav")
        except OSError:
            # ハードリンクを作れない環境では上記の別名検査のみとする。
            return
        self.assertEqual(self.invoke(["-lc"], 8, out="別名.wav", expected=1), before)

    def test_incompatible_layout(self):
        for name, mask in (("後方.wav", 0x3F), ("側方.wav", 0x60F)):
            (self.path / name).write_bytes(surround(mask))
        original = b"keep existing output"
        (self.path / "結果.m4a").write_bytes(original)
        actual = self.invoke(["-lc"], 8, ("後方.wav", "側方.wav"), expected=1)
        self.assertEqual(actual, original)


if __name__ == "__main__":
    EXE = str(Path(sys.argv.pop(1)).resolve(strict=True))
    unittest.main()
