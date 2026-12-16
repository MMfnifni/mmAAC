"""M4A の時刻，符号量，チャプター，出力の確定処理を検査する。"""
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import unittest

from stream_io import box


def child(data, path):
    for name in path.split():
        data = box(data, name)
    return data


class Mp4Output(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.output = self.work / "出力.m4a"

    def encode(self, *args, samples=1024, rate=48000, sources=("-",), expected=0):
        inputs = [arg for src in sources for arg in ("-if", src)]
        cmd = [EXE, "-raw", "s16le", "-ar", str(rate), "-ac", "2", *args, *inputs, "-of", self.output]
        result = subprocess.run(cmd, input=bytes(samples * 4) if "-" in sources else b"",
                                capture_output=True, cwd=self.work, timeout=30)
        self.assertEqual(result.returncode, expected, result.stderr)
        self.assertEqual(list(self.work.glob(".aac-*.tmp")), [])
        return result.stderr

    def test_timeline(self):
        for mode, hop, delay, bitrate in [("-lc", 1024, 1024, 160000),
                                          ("-he", 2048, 4096, 64000),
                                          ("-hev2", 2048, 4096, 32000)]:
            for samples in (1, hop, 3 * hop + 117):
                with self.subTest(mode=mode, samples=samples):
                    self.encode(mode, "-cbr", str(bitrate), samples=samples)
                    data = self.output.read_bytes()
                    track = child(data, b"moov trak")
                    table = child(track, b"mdia minf stbl")
                    count = (samples + delay + hop - 1) // hop
                    padding = count * hop - delay - samples
                    self.assertEqual(struct.unpack_from(">IQ", child(data, b"moov mvhd"), 20), (48000, samples))
                    self.assertEqual(struct.unpack_from(">Q", box(track, b"tkhd"), 28), (samples,))
                    self.assertEqual(struct.unpack_from(">IQ", child(track, b"mdia mdhd"), 20),
                                     (48000, samples + delay))
                    self.assertEqual(struct.unpack(">IIQqI", child(track, b"edts elst")),
                                     (1 << 24, 1, samples, delay, 1 << 16))
                    # 先頭補正と復号前に必要なパケット数を混同しない。
                    self.assertEqual(struct.unpack(">I4sIIh", box(table, b"sgpd")), (1 << 24, b"roll", 2, 1, -1))
                    self.assertEqual(struct.unpack(">I4sIII", box(table, b"sbgp")), (0, b"roll", 1, count, 1))
                    stts = box(table, b"stts")
                    durations = list(struct.iter_unpack(">II", stts[8:]))
                    wanted = [(count - 1, hop), (1, hop - padding)] if padding else [(count, hop)]
                    self.assertEqual(durations, wanted)
                    self.assertEqual(struct.unpack_from(">II", stts), (0, len(wanted)))
                    meta = child(data, b"moov udta meta")[4:]
                    item = child(meta, b"ilst ----")
                    self.assertEqual(box(item, b"name")[4:], b"iTunSMPB")
                    values = box(item, b"data")[8:].split()
                    self.assertEqual([int(x, 16) for x in values[1:4]], [delay, padding, samples])

    def test_payload_and_rate(self):
        # 96 kHz の場合も実際の時刻と構成情報を検査する。可変レートで平均欄を埋めない。
        pcm = self.work / "音声.raw"
        rate = 96000
        count = 2 * rate + 7
        pcm.write_bytes(bytes((n * 37) % 256 for n in range(count * 4)))
        for args, fixed in [(("-q", "1"), 0), (("-br", "192000"), 0),
                            (("-br", "192000", "-2pass"), 0), (("-cbr", "960000"), 960000)]:
            with self.subTest(args=args):
                self.encode("-lc", *args, rate=rate, sources=(pcm,))
                data = self.output.read_bytes()
                self.assertEqual(struct.unpack_from(">IQ", child(data, b"moov mvhd"), 20), (rate, count))
                table = child(data, b"moov trak mdia minf stbl")
                sizes = box(table, b"stsz")
                n = (count + 1023) // 1024 + 1
                self.assertEqual(struct.unpack_from(">III", sizes), (0, 0, n))
                packets = struct.unpack(f">{n}I", sizes[12:])
                mdat = box(data, b"mdat")
                self.assertEqual(len(mdat), sum(packets))
                self.assertEqual(struct.unpack(">IIIII", box(table, b"stsc")), (0, 1, 1, n, 1))
                offset = struct.unpack(">III", box(table, b"stco"))[2]
                self.assertEqual(data[offset:offset + len(mdat)], mdat)
                self.assertEqual(struct.unpack_from(">I4sQ", data, offset - 16), (1, b"mdat", len(mdat) + 16))
                mp4a = box(box(table, b"stsd")[8:], b"mp4a")
                esds = box(mp4a[28:], b"esds")
                self.assertEqual(esds[24:28], b"\x05\x02\x10\x10")
                self.assertEqual(int.from_bytes(esds[13:16], "big"), max(packets))
                window = (rate + 1023) // 1024
                peak = 8 * max(sum(packets[i:i + window]) for i in range(n))
                self.assertEqual(struct.unpack_from(">II", esds, 16), (fixed or peak, fixed))

    def test_chapters(self):
        sound = self.work / "音.raw"
        empty = self.work / "空.raw"
        sound.write_bytes(bytes(4 * 13))
        empty.touch()
        self.encode(sources=(empty, sound, empty, sound, empty))
        marks = child(self.output.read_bytes(), b"moov udta chpl")
        self.assertEqual(marks, struct.pack(">IIBQBQB", 1 << 24, 0, 2, 0, 0, 13 * 10000000 // 48000, 0))
        # 章数が上限を超えた場合も音声は全て出力する。
        stderr = self.encode(sources=(sound.name,) * 256)
        self.assertIn(b"255", stderr)
        data = self.output.read_bytes()
        self.assertEqual(child(data, b"moov udta chpl")[8], 255)
        self.assertEqual(struct.unpack_from(">Q", child(data, b"moov mvhd"), 24), (256 * 13,))

    def test_preserve_existing_file(self):
        # 一時ファイルが複数回書き出された後で二つ目の入力が失敗する場合を含む。
        sentinel = b"original"
        first = self.work / "入力.raw"
        first.write_bytes(bytes(48000 * 4 * 3))
        for suffix in (".m4a", ".aac"):
            self.output = self.output.with_suffix(suffix)
            self.output.write_bytes(sentinel)
            self.encode(samples=0, expected=1)
            self.assertEqual(self.output.read_bytes(), sentinel)
            self.encode("-lc", "-cbr", "320000", sources=(first, "missing.raw"), expected=1)
            self.assertEqual(self.output.read_bytes(), sentinel)
            if os.name == "nt":
                self.output.chmod(stat.S_IREAD)
                try:
                    self.encode(expected=1)
                finally:
                    self.output.chmod(stat.S_IWRITE)
                self.assertEqual(self.output.read_bytes(), sentinel)
                with self.output.open("rb"):
                    self.encode(expected=1)
                self.assertEqual(self.output.read_bytes(), sentinel)
            self.encode()
            self.assertNotEqual(self.output.read_bytes(), sentinel)

    def test_input_alias(self):
        # 連結入力の途中に別の表記で同じファイルを指定した場合も，元データを保つ。
        sentinel = bytes(4096)
        self.output.write_bytes(sentinel)
        self.encode(sources=(self.output,), expected=1)
        self.assertEqual(self.output.read_bytes(), sentinel)
        (self.work / "作業").mkdir()
        (self.work / "先頭.raw").write_bytes(sentinel)
        self.encode(sources=("先頭.raw", "作業/../出力.m4a"), expected=1)
        self.assertEqual(self.output.read_bytes(), sentinel)


if __name__ == "__main__":
    EXE = str(Path(sys.argv.pop(1)).resolve(strict=True))
    unittest.main()
