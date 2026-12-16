# mmAAC 1.6.0

© 2026 mmKreutzef (aka Daiki.NIIMI)  
CLI and encoder library · BSD 3-Clause / [OBS Studio plugin](obs/README.md) · GPL-2.0-or-later

mmAAC は，C++20 で開発した x64 向け AAC エンコーダーである。  
mmAAC is a standalone AAC encoder for x64, written in C++20.

外部の音声コーデックに依存せず，独自設計の音響心理モデルによる解析から量子化，符号化までを単一の実行ファイルで行う。
M4A ファイルへの保存と，配信用の AAC ストリーム出力に対応する。
低ビットレートでの符号化効率と高ビットレートでの原音再現性を重視し，AAC-LC，HE-AAC，HE-AAC v2 に対応する。
また，Nero AAC Encoder のコマンドライン引数形式に対応し，既存の変換環境への導入を容易にしている。

It combines a custom psychoacoustic model, quantization, and encoding in a single executable with no external audio codec dependencies. It can save M4A files or stream AAC frames over a pipe.
Designed for efficient compression at low bitrates and high fidelity at higher bitrates, mmAAC supports AAC-LC, HE-AAC, and HE-AAC v2.
Compatibility with Nero AAC Encoder's command-line syntax allows easy integration into existing encoding workflows.

## フレーム単位の並列符号化 / Frame-parallel encoding

mmAAC は，**1 曲の変換にも複数の CPU コアを活用する**。例えば，ドラムの打音に合わせて解析窓を短くするには，直前の窓の形と，これから鳴る音の両方を考慮する必要がある。
そこで，窓の切り替えや音響心理モデルによる解析は曲の先頭から順に進め，音の変化を連続して追う。

各フレームに割り当てるビット数が決まると，計算負荷の大きい量子化とビット列の生成を複数のスレッドで並行して行う。
処理が先に終わったフレームも元の順序で出力する。
平均ビットレート指定時は，割り当てたビット数と実際に使ったビット数の差を常に 16 フレーム後に反映する。
これにより，スレッド数や処理の完了順に左右されずに符号量を調整できる。

**mmAAC uses multiple CPU cores even when encoding a single track.** To choose a shorter analysis window for a drum hit, the encoder needs both the previous window shape and a short look ahead.
It therefore tracks transients and updates the psychoacoustic model in playback order.

Once each frame has a bit budget, worker threads quantize its spectrum and generate its bitstream in parallel with other frames.
The encoder writes the results in the original order.
In average bitrate mode, it applies the difference between allocated and actual bits exactly 16 frames later, keeping rate control independent of thread count and completion order.

M4A 出力の既定値は論理プロセッサー数（上限 8），ADTS 出力は 1 である。環境変数 `MMAAC_THREADS` で 1～16 を指定できる。
配信用の `-stream` は，後続フレームを待たずに出力するため，この設定にかかわらず 1 スレッドで動作する。

M4A output defaults to the logical processor count, capped at eight. ADTS defaults to one thread. Set `MMAAC_THREADS` to a value from 1 to 16 to override the default.
For live use, `-stream` always uses one thread so the encoder can deliver each packet without waiting for later frames to enter the queue.

## 使い方 / How to Use

通常の音楽ファイルには `-q 0.5`，配信には `-stream -lc -cbr 160000` が出発点になる。
以下の `studio.wav` は 96 kHz ステレオを想定する。入力の標本周波数は変更しない。

Start with `-q 0.5` for music or `-stream -lc -cbr 160000` for streaming.
The `studio.wav` example assumes 96 kHz stereo. The encoder retains the input sample rate.

```bat
mmAAC.exe -q 0.5 -if input.wav -of output.m4a
mmAAC.exe -lc -br 960000 -if studio.wav -of studio.m4a
mmAAC.exe -he -br 64000 -if input.wav -of compact.m4a
mmAAC.exe -hev2 -cbr 32000 -if input.wav -of stream.m4a
mmAAC.exe -br 192000 -2pass -2passperiod 30000 -if part1.wav -if part2.wav -of album.m4a
```

入力には WAV またはヘッダーなしの PCM を指定する。FLAC などの圧縮音源は，FFmpeg で復号して標準入力に渡せる。

The encoder accepts WAV or raw PCM. FFmpeg can decode compressed sources such as FLAC and pipe the result to mmAAC.

```bat
ffmpeg -v error -i "input.flac" -map 0:a:0 -c:a pcm_s24le -f wav pipe:1 | mmAAC.exe -ignorelength -if - -lc -br 192000 -of "output.m4a"
```

| 引数                  | 動作                                                                                                                   |
| --------------------- | ---------------------------------------------------------------------------------------------------------------------- |
| `-if FILE`            | WAV または PCM を指定する。複数入力は順に連結し，M4A には空の入力を除き先頭 255 章まで記録する。`-` は標準入力である。 |
| `-of FILE`            | 通常は M4A または MP4 に出力する。`.aac`，`.adts`，`-`（標準出力）は ADTS 形式になる。                                 |
| `-raw FORMAT`         | ヘッダーなしの PCM を指定する。`u8`，`s16le`，`s24le`，`s32le`，`f32le` に対応する。                                   |
| `-ar HZ`，`-ac N`     | PCM の標本周波数とチャンネル数である。`-raw` と組み合わせて三つとも指定する。                                          |
| `-adts`，`-mp4`       | 拡張子にかかわらず出力形式を指定する。`-mp4` はファイル出力専用である。                                                |
| `-stream`             | 低遅延の ADTS 出力。1 スレッド，1 パスで処理する。`-mp4` とは併用できない。                                            |
| `-q Q`                | 品質基準の可変レートを選ぶ。範囲は 0～1，既定は 0.5 である。                                                           |
| `-br BPS`             | 平均符号量を指定する。静かな区間では配分を使い切らない場合がある。                                                     |
| `-cbr BPS`            | 固定レートを選ぶ。端数は次のフレームに繰り越し，余りは充填要素で埋める。                                               |
| `-lc`，`-he`，`-hev2` | 符号化形式を明示する。指定の組合せを実現できないときはエラーで終了する。                                               |
| `-2pass`              | `-br` と共に指定する。全体の複雑さを先に測り，二回目の読み込みで符号化する。                                           |
| `-2passperiod MS`     | 2 パス時に配分を正規化する区間をミリ秒で指定する。省略時は曲全体が対象である。                                         |
| `-ignorelength`       | WAV ヘッダーの長さを無視し，データの末尾まで読む。後続チャンクのないストリーム向けである。                             |
| `-profile NAME`       | `home`，`ipod`，`mobile`，`audiophile` を受理する。現在は四者で同じ符号化設定を使う。                                  |
| `-help`，`-?`         | 使い方を表示する。                                                                                                     |

レート指定と形式指定は，それぞれ最後の指定が有効である。ビットレートは全チャンネル合計の bit/s で指定する。
未認識のオプションは警告して読み飛ばす。
進行状況と診断は標準エラー出力に表示する。
正常終了の終了コードは 0，エラーは 1 である。
標準入力と 2 パス，標準入力と複数ファイルの併用はできない。
連結する入力は標本周波数とチャンネル配置をそろえる。後方と側方の配置が異なる入力は連結できない。
引数の値が欠けた場合や，ファイルに保存する音声が空の場合はエラーとし，既存の出力を保持する。
Ctrl+C で中断した場合，既存の出力は上書きしない。新規ファイルには取得済みの音声を保存する。

The last rate control option and the last profile option take effect. Bitrates are totals across all channels in bit/s.
Unrecognized options are ignored with a warning.
Progress and diagnostics are displayed on standard error output.
The exit code is 0 on success and 1 on error.
Standard input cannot be used in combination with two-pass processing or multiple files.
Concatenated files must share the same sample rate and channel layout. M4A keeps the first 255 nonempty chapters.
Missing option values and empty audio for a named output are errors. On Ctrl+C, existing files are preserved.
For a new destination, the encoder saves the audio received so far.

## ストリーム入出力 / Streaming I/O

配信先へ順次送る場合は `-stream -of -` を指定する。
標準出力には ADTS ヘッダー付きの AAC を 1 フレームずつ書き込み，診断は標準エラー出力に分ける。
入力の終了を待たずに後段の処理を始められる。ファイル名を指定した場合は，ADTS でも一時ファイルを使い，終了時に出力先を置き換える。

Use `-stream -of -` to send one ADTS frame at a time to stdout.
Diagnostics go to stderr. A downstream process can start reading before the input ends.
Named output files, including ADTS files, are committed only when encoding finishes.

### パイプでの利用例 / Pipeline examples

以下は Windows のコマンドプロンプト用である。最初の例では WAV を入力し，次の例では FFmpeg が実時間で供給する PCM を受け取り，後段の FFmpeg で再符号化せずに MPEG-TS に格納する。

The first example streams a WAV file. The second uses FFmpeg to supply PCM at playback speed and to package the encoded audio in MPEG-TS without re-encoding. Run these commands in `cmd.exe`.

```bat
mmAAC.exe -stream -lc -cbr 128000 -if - -of - < input.wav > output.aac

ffmpeg -v error -re -i input.flac -map 0:a:0 -ar 48000 -ac 2 -f s16le pipe:1 ^
  | mmAAC.exe -stream -raw s16le -ar 48000 -ac 2 -lc -cbr 128000 -if - -of - ^
  | ffmpeg -v error -f aac -i pipe:0 -c:a copy -f mpegts stream.ts
```

- ヘッダーなしの PCM は，標本ごとに各チャンネルの値を交互に並べる。WAV の場合，標準入力の `data` サイズが `0xffffffff` なら自動で終端まで読む。その他の長さ未定の WAV には `-ignorelength` を指定する。
- `-cbr` は AAC の符号量を指定する。ADTS ヘッダーは 1 フレームにつき別途 7 バイトを要する。ADTS には M4A のチャプターや先頭と末尾の無音を除くための再生範囲を記録しない。
- 出力を受け取る側は入力と並行して読み続ける。入力を閉じると，残りの音声とフィルターの末尾を出力して終了する。

Raw PCM must be interleaved. On stdin, a WAV `data` size of `0xffffffff` automatically selects reading to EOF. Use `-ignorelength` for other unknown lengths. The seven-byte ADTS header is additional to the AAC bitrate. ADTS does not carry M4A chapters or gapless trim metadata. Drain stdout while feeding stdin, then close stdin and read the remaining packets to EOF.

### 最初のパケットまでの時間 / Time to first packet

48 kHz のステレオ音声を AAC-LC 128 kb/s で符号化する場合，最初の 1,024 標本と打音判定に必要な次の 576 標本がそろうと符号化を始める。
必要な入力は計 1,600 標本，時間にして約 33.3 ms である。以後は 1,024 標本（約 21.3 ms）ごとに 1 フレームを出力する。

Intel Core i7-9800X で 24 bit PCM を実時間に合わせて約 1 ms ずつ供給したところ，供給開始から標準出力で最初の 1 フレームを受信し終えるまで **34.5 ms** であった（5 回の中央値）。プロセスの起動，復号，ネットワーク伝送，受信側の再生待ちは含まない。

At 48 kHz stereo and 128 kb/s AAC-LC, the encoder needs 1,024 samples per channel plus 576 samples of lookahead for transient detection. This amounts to 33.3 ms of input. Subsequent frames each cover 21.3 ms. With 24-bit PCM supplied in roughly 1 ms chunks at playback speed on Intel Core i7-9800X, the median time to receive the first complete ADTS frame was **34.5 ms** over five runs. This excludes process startup, decoding, network transport, and playback buffering.

### C++20 からの利用 / C++20 API

`mmAAC.sln` をビルドすると，実行ファイルと同じ場所に静的ライブラリ `mmAAC.Stream.lib` が生成される。利用側では `src` をインクルードパスに加え，ランタイムを Release では `/MT`，Debug では `/MTd` にそろえる。CMake では `mmAAC_stream` ターゲットにリンクする。

Build `mmAAC.sln` to produce `mmAAC.Stream.lib` alongside the executable. Add `src` to the include path and use the matching MSVC runtime (`/MT` for Release or `/MTd` for Debug). With CMake, link to `mmAAC_stream`.

```cpp
#include "stream_encoder.hpp"

// 既定の入力は 48 kHz ステレオ，出力は AAC-LC 128 kb/s の固定レートである。
void encode_live(auto read_pcm, auto set_decoder_config, auto send_packet) {
    mmAAC::StreamEncoder encoder({}, send_packet);
    set_decoder_config(encoder.info().audio_specific_config);
    while (auto block = read_pcm()) {
        encoder.push(*block);
    }
    encoder.finish();
}
```

利用側で三つの関数を用意する。`read_pcm()` は正規化済みの `float` 列を `std::optional<std::span<const float>>` で返し，終端を `std::nullopt` で示す。各列の要素数はチャンネル数の倍数とする。`set_decoder_config` には復号器の初期化に使う AudioSpecificConfig を渡す。

`send_packet(data, pts)` には ADTS ヘッダーを含まない AAC と，入力の標本数を単位とする時刻を渡す。先頭時刻は `encoder.info().delay` の符号を反転した負の値である。データを保持する場合はコールバック内でコピーする。最後に `finish()` を呼んで残りのフレームを受け取る。

The application provides the three helper functions. Pass interleaved, normalized floats to `push` in whole sample frames. The synchronous callback receives a raw AAC access unit and a timestamp in samples per channel, starting at the negative encoder delay. Copy the bytes before returning if they are needed later. Call `finish()` to drain the encoder. See [tests/stream_api.cpp](tests/stream_api.cpp) for a complete example.

同じインスタンスの `push()` と `finish()` は一つのスレッドから順に呼ぶ。パケットの受信中にこれらを呼び返すことはできない。コールバックが例外を送出すると，例外は呼出側に伝わり，そのインスタンスでの符号化は終了する。別の音声を符号化する場合は新しいインスタンスを作る。

Call `push()` and `finish()` sequentially on one thread. Neither can be called from the packet callback. If the callback throws, the exception propagates to the caller and the encoder cannot resume. Create a new instance for the next stream.

## ビルドと検証 / Build and test

Visual Studio 2022 または 2026 の C++ デスクトップ開発環境で `mmAAC.sln` を開き，`Release | x64` を選ぶ。
出力は `build/x64/Release/` に集約される。CLI のみが必要な場合は `mmAAC` プロジェクトを選択する。
Release の静的ライブラリを他のアプリケーションに組み込む場合は，リンク時最適化のため同じ MSVC ツールセットを使う。

CMake 3.21 以降でもビルドできる。次の例はリポジトリのルートで実行する。試験には Python 3.9 以降を使用する。

```powershell
cmake -S . -B build/cmake -A x64 -DMMAAC_BUILD_TESTS=ON -DMMAAC_BUILD_OBS=ON
cmake --build build/cmake --config Release
ctest --test-dir build/cmake -C Release --output-on-failure
```

| CMake の追加指定                    | 検証内容                                                         |
| ----------------------------------- | ---------------------------------------------------------------- |
| `-DMMAAC_FULL_TESTS=ON`             | 各標本周波数，チャンネル配置，レート境界，M4A と ADTS の照合     |
| `-DMMAAC_FFMPEG=実行ファイルのパス` | 外部デコーダーによる復号，標本数，有限値，高域の持続音           |
| `-DMMAAC_OBS_ROOT=OBSのルート`      | OBS 33 のプラグイン自動検出，同時 3 トラック，再開時の時刻と設定 |

OBS 本体を使う試験には `MMAAC_BUILD_OBS=ON` が必要である。通常のビルドには Python，FFmpeg，OBS 本体は不要である。
試験の音源は実行時に合成する。ライブラリ利用時の完全な例は [stream_api.cpp](tests/stream_api.cpp) にある。

Open `mmAAC.sln` and build Release x64, or use the CMake commands above.
Enable `MMAAC_FULL_TESTS` to cover the entire format matrix. Set `MMAAC_FFMPEG` to the decoder executable
and `MMAAC_OBS_ROOT` to the OBS Studio 33 installation directory to enable integration checks.
The default CMake build includes the encoder library and CLI. Tests require Python 3.9 or later.

## OBS Studio 33

Windows x64 版 OBS Studio 33 では，配信・録画の音声エンコーダーとして mmAAC を選択できる。
`mmAAC.sln` 内の `mmAAC.OBS` プロジェクトは `mmAAC.Stream` を静的にリンクし，外部プロセスを起動せずに音声を符号化する。
トラックごとに独立した状態を持ち，先読みと先頭の遅延を標本単位で管理する。
導入方法と実測値は [OBS Studio 用プラグイン](obs/README.md) に記載した。

The optional [OBS Studio plugin](obs/README.md) for Windows x64 links the streaming library directly.
It provides AAC-LC, HE-AAC and HE-AAC v2 with independent timing and state for each track.
Build `mmAAC.OBS` in Visual Studio or set `MMAAC_BUILD_OBS=ON` in CMake.

## 入力と符号化形式

- 入力は RIFF/WAVE の整数 PCM（8，16，24，32 bit）および 32 bit 浮動小数点である。WAVE_FORMAT_EXTENSIBLE にも対応する。
- AAC-LC の標本周波数は 7350，8000，11025，12000，16000，22050，24000，32000，44100，48000，64000，88200，96000 Hz である。対応チャンネル数は 1，2，3，4，5，6，8 である。配置情報のない 4 チャンネルは前後左右の配置とする。4 チャンネルの中央前後配置はマスク `0x107` で指定する。通常の 7.1 と前後左右の 4 チャンネルは構成要素の位置を明記する。
- HE-AAC は 16～96 kHz の対応周波数で単音声またはステレオを受け付ける。HE-AAC v2 は同じ範囲のステレオ専用である。HE-AAC のモノラルを ADTS に出力すると，復号器によっては左右同一のステレオになる。モノラルを明示する場合は M4A を選ぶ。
- 自動選択では，高域再現が使える入力のうち，`-q` が 0.31 未満または指定レートが 1 チャンネル当たり 42 kb/s 未満なら HE-AAC を選ぶ。さらにステレオで `-q` が 0.15 以下または合計 38 kb/s 以下なら HE-AAC v2 を選ぶ。適用する条件は有効なレート指定の種類に従う。その他は AAC-LC である。
- 1 フレームの上限は低域側の 1 チャンネルにつき 6144 bit である。AAC-LC のステレオでは 44.1 kHz 時に 529200 bit/s，96 kHz 時に 1152000 bit/s となる。短窓や配置情報などの必須データが収まらないレートは，パケット出力前に拒否する。
- 形式とレートの自動選択は独自の設定である。元のエンコーダーと音質値の対応，出力データ，機器固有の挙動は異なり得る。

- Input formats include RIFF/WAVE integer PCM (8, 16, 24, 32-bit) and 32-bit floating-point. It also supports WAVE_FORMAT_EXTENSIBLE.
- The sample rates for AAC-LC are 7350, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 64000, 88200, and 96000 Hz. The supported number of channels is 1, 2, 3, 4, 5, 6, or 8. For 4-channel configurations without positioning information, the channels are positioned as front, rear, left, and right. A center-front/rear configuration for 4 channels is specified using the mask `0x107`. For standard 7.1 configurations and 4-channel front-rear-left-right configurations, the positions of the components must be explicitly specified.
- HE-AAC supports mono or stereo at frequencies ranging from 16 to 96 kHz. HE-AAC v2 is stereo-only within the same range. Some decoders interpret mono HE-AAC in ADTS as dual mono. Use M4A for explicit mono signaling.
- In automatic selection, among inputs capable of high-frequency reproduction, HE-AAC is selected if `-q` is less than 0.31 or the specified bitrate is less than 42 kb/s per channel. Furthermore, for stereo inputs where `-q` is 0.15 or lower, or the total bitrate is 38 kb/s or lower, HE-AAC v2 is selected. The conditions applied depend on the type of valid bitrate specification. In all other cases, AAC-LC is used.
- The upper limit per frame is 6,144 bits per channel on the lower end of the frequency range. For AAC-LC stereo, this equates to 529,200 bits/s at 44.1 kHz and 1,152,000 bits/s at 96 kHz. The encoder rejects rates too low for mandatory frame data before emitting audio.
- Automatic selection of format and bitrate is a custom setting. The correspondence between the original encoder and sound quality values, the output data, and device-specific behavior may vary.

## 実装

| ソース                                             | 処理                                                               |
| -------------------------------------------------- | ------------------------------------------------------------------ |
| `command_line.cpp`，`wave_reader.cpp`              | 引数解析，WAV の判定と正規化，標準入力                             |
| `encoder.cpp`                                      | ファイルの連結，2 パス処理，出力形式と並列数の選択                 |
| `stream_encoder.cpp`，`frame_analysis.cpp`         | C++20 API，先読み，入力の分割，終端処理                            |
| `encoding_plan.cpp`，`rate_control.hpp`            | 配置と符号化形式の選択，符号量の配分，固定レートの端数管理         |
| `frame_pipeline.hpp`                               | 量子化とビット列生成の並列処理，出力順の管理                       |
| `adts.cpp`，`audio_config.cpp`                     | ADTS の逐次出力，復号器の構成情報，チャンネル配置                  |
| `analysis.cpp`，`fourier.cpp`                      | 過渡音の検出，長窓と短窓の切替，MDCT，帯域別の許容誤差             |
| `band_extension.cpp`                               | 高域の包絡と雑音床の推定，左右の音量比と相関の推定，低域への間引き |
| `aac_bits.cpp`，`aac_tables.cpp`，`bit_writer.hpp` | 量子化候補の評価，符号表の選択，音声要素と拡張情報の出力           |
| `mp4.cpp`                                          | 音声構成，時間表，編集リスト，チャプター，iTunSMPB，出力の確定     |

AAC-LC では，打音の位置を次の窓の重なりまで先読みし，短窓に切り替える。
長窓では，音量と周波数に応じた聴覚上の閾値や，近隣の周波数にマスクされる量を求める。
帯域のエネルギーと使用可能なビット数から量子化幅を予測し，予測値の近くは一段ずつ，離れた領域は間隔を広げて調べる。
低レートでは帯域の強さを，高レートでは波形の再現を重視する。
雑音の性質を持つ帯域は，量子化して送る方法と雑音の強さを送る方法を比較する。
中レートで後者を使う範囲は高域に限る。

HE-AAC は 2048 標本の原音を解析し，半分の標本周波数で符号化した低域に帯域複製情報（SBR）を添える。
高域の急な変化に応じ，包絡を 1，2，4 区間，雑音の強さを 1，2 区間に分ける。
合成時の遅れを考慮し，高域を測る位置を補正する。狭い帯域に強い音が持続する場合は，符号量の範囲で調波情報を加える。

HE-AAC v2 は低域をモノラルにまとめ，左右の強さと相関をパラメトリックステレオ情報（PS）として送る。
左右の強さを最大 20 帯域，相関を 10 帯域で分析し，定位が急変するときはフレームを前後二つに分ける。
強い逆相では左右を混ぜるときの打ち消しを抑え，低域の位相情報を送る。
符号量が不足するときは時間分割や定位の細かさを順に減らす。
複雑な位相関係や高域の波形を保つ用途には AAC-LC を推奨する。

先頭の遅延は AAC-LC が 1024 標本，HE-AAC 系が出力側で 4096 標本である。
後者は間引きと合成に伴う遅延を含み，冒頭に無音を加えてフレーム境界に合わせている。
末尾の余分な標本と合わせ，MP4 の時間情報で再生範囲を指定する。

`-q` の AAC-LC では品質値から決まる許容誤差の倍率を複雑さの推定時に打ち消し，標本周波数に応じて可聴帯域の占める割合を補正する。

AAC-LC looks ahead for transients and switches to short windows when needed.
In the long window, the system calculates the auditory threshold based on volume and frequency, as well as the degree to which the sound is masked by neighboring frequencies.
It predicts the quantization step size based on the energy in the frequency band and the number of available bits, then examines areas close to the predicted value one step at a time, while widening the intervals for more distant regions.
At low bit rates, emphasis is placed on the strength of the frequency band, while at high bit rates, emphasis is placed on waveform fidelity.
For frequency bands with noise-like characteristics, the method of transmitting quantized data is compared with the method of transmitting the noise level.
At medium bit rates, the use of the latter method is limited to the high-frequency range.

HE-AAC analyzes the original audio at 2048 samples and appends band replication information (SBR) to the low-frequency band, which is encoded at half the sample frequency.
In response to rapid changes in the high-frequency band, the envelope is divided into 1, 2, or 4 intervals, and the noise level is divided into 1 or 2 intervals.
The measurement position for the high-frequency band is corrected to account for delay during synthesis.

HE-AAC v2 consolidates the low-frequency range into a single channel and transmits the left and right amplitudes and their correlation as parametric stereo information (PS).
It analyzes the left and right amplitudes across up to 20 bands and the correlation across 10 bands. When the stereo image changes abruptly, the encoder splits the frame into two time intervals.
In cases of strong out-of-phase signals, it suppresses cancellation when mixing the left and right channels and transmits the low-frequency phase information.
When there is insufficient coding capacity, time division and the level of localization detail are reduced sequentially.
AAC-LC is recommended for applications requiring the preservation of complex phase relationships or high-frequency waveforms.

The initial delay is 1,024 samples for AAC-LC and 4,096 samples on the output side for HE-AAC-based formats.
The latter includes delays associated with sampling and synthesis, and silent data is added at the beginning to align with the frame boundary.
Combined with the extra samples at the end, the playback range is specified using MP4 timestamps.

For AAC-LC with the `-q` option, the tolerance multiplier determined by the quality value is canceled out when estimating complexity, and the proportion of the audible band is corrected according to the reference frequency.

## 謝辞など

本プログラムは，Nero AAC Encoder とのコマンドライン互換性を目的として開発した，C++20 による独自の AAC エンコーダーである。
実装および実行には原本の実行ファイルを要しない。

WAVE と AAC の規格処理，実装の整理，回帰試験の作成に生成 AI を使用した。

This program is a custom AAC encoder written in C++20, developed with the goal of achieving command-line compatibility with Nero AAC Encoder.
It does not require the original executable file for implementation or execution.

Generative AI assisted with WAVE and AAC format handling, refactoring and regression tests.
