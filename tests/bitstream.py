"""AAC-LC の符号量と境界値を検査する。--ffmpeg で復号試験，--full で全標本周波数を追加する。"""
import argparse
from array import array
from functools import lru_cache
import math
from pathlib import Path
import random
import subprocess


RATES = (96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350)
CHANNELS = (1, 2, 3, 4, 5, 6, 8)
# 短窓で全帯域がゼロの場合の最小バイト数。四隅と 7.1 配置は配置情報も含む。
MIN_BYTES = {1: 5, 2: 7, 3: 11, 4: 20, 5: 17, 6: 20, 8: 35}
SAMPLES = 14315
PACKETS = (SAMPLES + 1023) // 1024 + 1


@lru_cache(maxsize=None)
def pcm(channels):
    # 無音，急な立ち上がり，過大入力，非数，非正規化数，微小な残響を連結する。
    rng = random.Random(2026)
    data = array("f", [0.0]) * (SAMPLES * channels)
    for start, end, peak in ((1024, 2048, 1), (4096, 7168, 8), (11000, 11234, 1e-7)):
        for i in range(start * channels, end * channels):
            data[i] = rng.uniform(-peak, peak)
    special = (2**-130, math.inf, -math.inf, math.nan, 8, -8, 1, -1, 0)
    for i in range(7460, 10007):
        for ch in range(channels):
            data[i * channels + ch] = special[i % len(special)]
    data[13288 * channels:] = array("f", [1.0]) * ((SAMPLES - 13288) * channels)
    return data.tobytes()


def cases(full):
    # 低レートの可変配分では，音声以外に各フレームの配置情報も必要になる。
    for rate in (88200, 96000):
        for channels in (4, 8):
            yield rate, channels, "-br", 8000 * channels
    # バイトに割り切れない固定レートと，充填要素を複数使う最大レートを検査する。
    for channels in CHANNELS:
        yield 44100, channels, "-cbr", 64000 * channels + 1
        yield 48000, channels, "-cbr", 48000 * 6 * channels
        yield 48000, channels, "-cbr", MIN_BYTES[channels] * 375
        yield 48000, channels, "-cbr", MIN_BYTES[channels] * 375 - 1
    if full:
        for rate in RATES:
            for channels in CHANNELS:
                ceiling = rate * 6 * channels
                for mode, value in (("-cbr", ceiling), ("-cbr", ceiling - 1000),
                                    ("-cbr", 8000 * channels), ("-br", 8000 * channels),
                                    ("-q", 0), ("-q", 1)):
                    yield rate, channels, mode, value


def check(encoder, ffmpeg, rate, channels, mode, value):
    command = [encoder, "-stream", "-raw", "f32le", "-ar", str(rate), "-ac", str(channels),
               "-lc", mode, str(value), "-if", "-", "-of", "-"]
    process = subprocess.run(command, input=pcm(channels), capture_output=True, timeout=30)
    if mode == "-cbr" and value * 128 < MIN_BYTES[channels] * rate:
        # 書き出し後の短窓への切替時に初めて失敗することを防ぐ。
        if process.returncode != 1 or process.stdout:
            raise ValueError("固定レートの下限未満で出力開始前に失敗しなかった")
        return
    if process.returncode:
        raise RuntimeError(process.stderr)
    data = process.stdout
    start = 0
    payload = 0
    for packet in range(1, PACKETS + 1):
        header = data[start:start + 7]
        if len(header) != 7 or header[:2] != b"\xff\xf1" or (header[2] >> 2) != 16 + RATES.index(rate):
            raise ValueError(f"ADTS ヘッダーが不正 {packet=}")
        size = (int.from_bytes(header[3:6], "big") >> 5) & 8191
        if not 7 < size <= 7 + channels * 768 or start + size > len(data):
            raise ValueError(f"フレーム長が不正 {packet=} {size=}")
        payload += size - 7
        if mode == "-cbr" and payload != packet * value * 128 // rate:
            raise ValueError(f"固定ビットレートの累積バイト数が不正 {packet=} {payload=}")
        start += size
    if start != len(data):
        raise ValueError("末尾に余分なデータがある")
    if ffmpeg:
        command = [ffmpeg, "-nostdin", "-v", "error", "-xerror", "-f", "aac", "-i", "pipe:0",
                   "-f", "f32le", "pipe:1"]
        process = subprocess.run(command, input=data, capture_output=True, timeout=30)
        if process.returncode or process.stderr:
            raise RuntimeError(process.stderr)
        samples = array("f", process.stdout)
        if len(samples) != PACKETS * 1024 * channels or not all(map(math.isfinite, samples)):
            raise ValueError("復号標本数または浮動小数点値が不正")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("encoder", type=Path)
    parser.add_argument("--ffmpeg", type=Path)
    parser.add_argument("--full", action="store_true")
    args = parser.parse_args()
    matrix = dict.fromkeys(cases(args.full))
    for case in matrix:
        try:
            check(args.encoder, args.ffmpeg, *case)
        except Exception as error:
            raise RuntimeError(f"AAC-LC の検査に失敗 {case}") from error
    print(f"AAC-LC {len(matrix)} 条件で正常終了")


if __name__ == "__main__":
    main()
