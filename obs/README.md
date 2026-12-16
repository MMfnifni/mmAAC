# mmAAC 1.6.0 for OBS Studio

Windows x64 版 OBS Studio 33 向けの音声エンコーダーである。作者は mmKreutzef(Daiki.NIIMI.) である。
OBS Studio 33.0.3 で自動検出，音声入力，パケット出力を確認した。OBS Project 公式の製品ではない。

## 導入

1. OBS Studio を終了する。
2. `mmaac-encoder` フォルダーを，起動方法に応じて下表の位置へコピーする。フォルダー名と DLL の名前は変更しない。
3. OBS Studio を起動し，「設定」→「出力」で出力モードを「詳細」にする。
4. 「配信」または「録画」の音声エンコーダで `mmAAC AAC-LC` を選択する。「音声」で対象トラックのビットレートを設定する。まずは 48 kHz，ステレオ，160 kbps を推奨する。

| 起動方法   | コピー後の DLL の位置                                              |
| ---------- | ------------------------------------------------------------------ |
| 通常       | `%ProgramData%\obs-studio\plugins\mmaac-encoder\mmaac-encoder.dll` |
| ポータブル | `<OBS のルート>\plugins\mmaac-encoder\mmaac-encoder.dll`           |

通常起動では OBS 本体のインストール先によらず ProgramData を使用する。ポータブル起動では本体の `bin` と同じ階層に `plugins` を置く。
削除する場合は別のエンコーダーに切り替え，OBS Studio を終了してから追加したフォルダーを削除する。

## 形式の選択

OBS 版はトラック単位の固定ビットレートで動作する。表の数値は kbps である。

| 表示名          | 対応する配置                      |    範囲 | 刻み | 既定値 |
| --------------- | --------------------------------- | ------: | ---: | -----: |
| mmAAC AAC-LC    | モノラル，ステレオ，4.0，5.1，7.1 | 64～320 |   16 |    160 |
| mmAAC HE-AAC    | モノラル，ステレオ                | 48～128 |   16 |     64 |
| mmAAC HE-AAC v2 | ステレオ                          |  24～64 |    8 |     32 |

AAC-LC のモノラルでは 48 kHz で最大 288 kbps，44.1 kHz で最大 256 kbps とする。2.1 と 4.1 はチャンネル配置を維持できないため受け付けない。
OBS は配信と録画で共通して使えるビットレートを表示する。目的の値がない場合は，両方で同じ形式を選択する。
HE 系を使う場合は，配信先と再生側の対応を確認する。低遅延を優先する場合には AAC-LC が適する。

## ビルド

`mmAAC.sln` で `Release | x64` を選び，`mmAAC.OBS` をビルドする。出力先は `build\x64\Release\mmaac-encoder\mmaac-encoder.dll` である。
エンコーダーは `mmAAC.Stream` に集約し，プラグインからは公開ヘッダー `stream_encoder.hpp` を使用する。
CLI だけが必要な場合は `mmAAC` プロジェクトをビルドする。

CMake ではプラグインのビルドは既定で無効である。次の例は Visual Studio の複数構成ジェネレーターを使う。

```powershell
cmake -S . -B build/cmake -A x64 -DMMAAC_BUILD_OBS=ON
cmake --build build/cmake --config Release --target mmAAC_obs
```

この場合の出力先は `build/cmake/Release/mmaac-encoder/mmaac-encoder.dll` である。
OBS のインポートライブラリを必要としない。公開 C API のうち使用する宣言と構造体の配置は `obs33.hpp` にまとめた。
読み込み時にはホストの `obs.dll` から関数を取得し，メジャーバージョンが 33 以外の場合や必要な関数が欠ける場合は登録を中止する。
他のメジャーバージョンに移植する際は [obs-encoder.h](https://github.com/obsproject/obs-studio/blob/master/libobs/obs-encoder.h) と
[audio-io.h](https://github.com/obsproject/obs-studio/blob/master/libobs/media-io/audio-io.h) の構造体，列挙値，コールバックの型を再確認する。

## 音声の時刻と実測値

OBS が渡す浮動小数点の PCM をトラックごとに同期処理する。ファイル変換用の並列キューは使用しない。
音声が十分にそろうまではパケットなしで成功を返す。圧縮データには ADTS ヘッダーを付けず，復号用の AudioSpecificConfig を別途渡す。
PTS と DTS には `StreamEncoder` の標本時刻を用い，先頭で読み飛ばす標本数も OBS に通知する。
先頭の負の時刻を 0 に丸めたり，遅延量を二重に引いたりしない。映像との多重化や機器の同期オフセットは OBS が扱う。

OBS Studio 33.0.3，Core i7-9800X，Windows 11，48 kHz ステレオの音楽信号を用いた。
実時間で同じ入力を供給し，各形式の先頭 8 パケットを除いた 500 パケットを測定した。時間の単位は ms である。

| エンコーダー    | kbps | 処理時間の中央値 | 処理時間の P95 | 対応する入力からの中央値 |
| --------------- | ---: | ---------------: | -------------: | -----------------------: |
| mmAAC AAC-LC    |  160 |            0.611 |          0.801 |                    43.25 |
| FFmpeg AAC      |  160 |            0.766 |          1.391 |                    43.48 |
| CoreAudio AAC   |  160 |            0.446 |          0.673 |                    43.14 |
| mmAAC HE-AAC    |   64 |            0.744 |          0.948 |                   150.04 |
| mmAAC HE-AAC v2 |   32 |            0.486 |          0.678 |                   149.86 |

- **処理時間**は，最後に必要な入力ブロックを渡した時点から出力コールバックの開始までである。フォーマット変換や OBS と Python の呼び出し時間を含む。
- **対応する入力からの時間**は，パケットの再生区間に先頭標本が含まれる最初の入力ブロックを渡してから，そのパケットを受け取るまでである。先読みとブロック待ちを含む。入力機器でブロックを収集する時間，映像との多重化，配信網，視聴側の遅延は含まない。
- 48 kHz では 1,024 標本が 21.33 ms に相当する。mmAAC AAC-LC では 2 ブロック目に PTS が −1,024 のパケット，3 ブロック目に PTS が 0 のパケットが届く。したがって，最初のブロックを収集し始めてから時刻 0 の音声を得るには，64 ms 分の入力と処理時間を要する。
- 同一の入力でも，CPU の動作周波数や他の処理によって結果は変動する。表は音質の比較を目的としない。

### 映像との比較

同じ PC で，OBS の D3D11 描画から同じ PTS の H.264 パケットを受け取るまでの時間を測定した。
GeForce RTX 3090，NVENC，1920 × 1080，60 fps，NV12，P5，CBR 6 Mbps，キーフレーム間隔 2 秒の無地映像である。
各条件で 67 パケットのうち先頭の 7 パケットを除いた。GPU の演算時間に加え，OBS のフレーム待ちや並べ替えを含む。
音声とは別々に測定したため，表の差は音ずれの量を表さない。

| チューニング | B フレーム |     先読み | 出力までの中央値 |
| ------------ | ---------: | ---------: | ---------------: |
| 低遅延       |          0 |       無効 |         67.50 ms |
| 高品質       |          2 |       無効 |        217.36 ms |
| 高品質       |          2 | 8 フレーム |        284.24 ms |

別途，無地映像と無音のステレオ音声を使い，NVENC と mmAAC AAC-LC による 3.15 秒の Hybrid MP4 録画と全区間の復号を確認した。

## 配布

`obs/` のプラグインと，エンコーダーを静的にリンクしたプラグイン DLL には GNU GPL バージョン 2 以降を適用する。
本体ライブラリおよび CLI のライセンスは BSD 3-Clause である。配布 ZIP には GPL 本文，BSD の著作権表示・免責条項，対応するソースとビルド用ファイルを含める。
OBS 本体は同梱しない。開発と動作試験のコード作成には生成 AI を使用した。

- [OBS Studio 33 のプラグイン配置](https://obsproject.com/kb/legacy-plugin-developer-info)
- [OBS Studio のエンコーダー API](https://docs.obsproject.com/reference-encoders)
- [OBS のリソース配布方針](https://obsproject.com/forum/threads/forum-resource-and-ip-policy.178569/)
