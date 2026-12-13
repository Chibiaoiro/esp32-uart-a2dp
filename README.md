# ESP32 UART A2DP ブリッジ

Linux ホストの音声を USB-UART 経由で ESP32 に送り、Bluetooth A2DP スピーカーで鳴らすブリッジ。ホスト側で AirPlay / Spotify を受けて Opus に圧縮し、ESP32 側でデコードして A2DP（SBC）で出力します。ESP32 側では Wi-Fi を使いません。

v0.2.1 で実機確認済み: リリースの結合イメージを書き込み、`--set-speaker` で NVS にスピーカーを設定し、Spotify 再生を耳で確認（プツプツなし）。そのときのリング残量は約 10〜19 KB で回復方向、ペーシングレートは 1.004〜1.009 でした。

## 5 分クイックスタート

必要なもの:

- **ESP32-WROOM-32**（Bluetooth Classic / A2DP Source 対応）。ESP32-S3 / S2 / C3 / C6 など Bluetooth LE のみのボードでは動きません
- 921600 bps で通信できる USB-UART アダプタ（実測では CP2102 で 921600 が上限。これより上げると通信が成立しませんでした）
- Bluetooth A2DP スピーカー（ペアリングモードにできるもの）
- Linux ホスト（amd64 または arm64）

### 配線

ホスト側 USB-UART と ESP32 の UART0 をクロス接続し、GND を共通にします。フロー制御は使いません（921600 bps、8N1）。

```
Linux ホスト                     ESP32-WROOM-32
┌──────────────┐                ┌──────────────┐
│  USB-UART    │                │              │
│         TX ──┼───────────────▶│ RX (GPIO3)   │
│         RX ◀─┼────────────────┤ TX (GPIO1)   │
│        GND ──┼────────────────┤ GND          │
└──────────────┘                └──────────────┘
   921600 bps, 8N1, フロー制御なし。信号は 3.3 V ロジック
```

ESP32 開発ボードのオンボード USB-UART をそのまま使う場合は、追加の配線は不要です。ESP32 の電源は USB 等の安定した 5 V から取り、3.3 V ピンに 5 V を入れないでください。

### 1. リリースバイナリをダウンロード

[Releases](https://github.com/Chibiaoiro/esp32-uart-a2dp/releases) から次の 2 つを取ります。

| ファイル | 用途 |
| --- | --- |
| `esp32_uart_a2dp-merged.bin` | ファームウェア結合イメージ（0x0 に書くだけ） |
| `uartrelay-linux-amd64` | ホストデーモン（x86_64、要 `libopus0`） |
| `uartrelay-linux-arm64` | ホストデーモン（aarch64 / OpenWrt、静的リンクで依存なし） |

```sh
chmod +x uartrelay-linux-amd64   # arm64 の場合はそちら
sudo apt install libopus0        # amd64 版のみ。arm64 版は不要
```

以下、ホストデーモンは `./uartrelay` と書きます（ダウンロードしたファイル名に読み替えるか、リネームしてください）。シリアルデバイスは `/dev/ttyUSB0` の例です。

### 2. ファームウェアを書き込む

```sh
esptool.py --chip esp32 -p /dev/ttyUSB0 -b 921600 write_flash 0x0 esp32_uart_a2dp-merged.bin
```

### 3. スピーカーのアドレスを設定する

スピーカーをペアリングモードにして、その Bluetooth アドレスを設定します。ビルドし直しは不要で、アドレスは ESP32 の NVS に保存されます。

```sh
./uartrelay --set-speaker AA:BB:CC:DD:EE:FF /dev/ttyUSB0
```

`[cfg] ok` が返って ESP32 が再起動すれば成功です。`--set-speaker` はシリアルを直接開くので、`uartrelay` 稼働中は一度止めてから実行してください。設定を消すときは `./uartrelay --clear-speaker /dev/ttyUSB0` です。未設定の間、ESP32 は A2DP を起動せず `[cfg] speaker MAC unset` を出して待機します。

### 4. 音を鳴らす（プレーン PCM テスト）

まず AirPlay / Spotify なしで、FIFO に直接 PCM を流して確認します。入力は s16le ステレオ 48 kHz で、リレーは `UARTRELAY_AIRPLAY_FORMAT=s16` で起動します（後述の推奨構成と同じ S16 固定）。真の 32 bit の `s32le` は s32 自動判定（16 bit 素材のアラインメント判定）の対象外で、ブロックがミュートされて無音になります。

```sh
mkdir -p /tmp/pcm-run
UARTRELAY_AIRPLAY_FORMAT=s16 ./uartrelay /tmp/pcm-run/pcm.fifo /dev/ttyUSB0 48000 &
# 440 Hz のテストトーン（小音量）を 10 秒
ffmpeg -re -f lavfi -i sine=frequency=440:sample_rate=48000 -t 10 \
  -ac 2 -af volume=0.1 -f s16le /tmp/pcm-run/pcm.fifo
```

音楽ファイルでも同じです。

```sh
ffmpeg -re -i song.mp3 -ac 2 -ar 48000 -f s16le /tmp/pcm-run/pcm.fifo
```

スピーカーから音が出れば完成です。`uartrelay` のログに約 10 秒ごとの `[stat]` 行が出て、`bt=connected` とリング残量（`ring=`、目標は 24576 バイト付近）を確認できます。AirPlay / Spotify のつなぎ方は次の「音源レシピ」へ。

## 音源レシピ

入力は FIFO 経由です。**音源ごとに別の FIFO が必要**です（AirPlay PCM、AirPlay メタデータ、Spotify で 3 本。同じ FIFO を共有しないでください）。

| 音源 | FIFO（既定） | 形式 |
| --- | --- | --- |
| AirPlay | 起動時引数、例 `/tmp/pcm-run/pcm.fifo` | s16le ステレオ、48 kHz（`UARTRELAY_AIRPLAY_FORMAT=s16`） |
| AirPlay メタデータ | `$UARTRELAY_META`、既定 `/tmp/pcm-run/meta.fifo` | shairport-sync メタデータ |
| Spotify | `$UARTRELAY_SPOTIFY_FIFO`、既定 `/tmp/pcm-run/spotify.fifo` | s16le ステレオ、44.1 kHz |

両方の音源を常に読み、ブロックごとの信号エネルギーで選択します。有効な音源が 1.5 秒無音で、もう片方に信号があれば切り替わります。

### AirPlay（shairport-sync）

shairport-sync は 16 bit ステレオ PCM をパイプに流し、音量はサンプルをスケーリングせずメタデータ（`pvol`）で報告させます。

```conf
general = {
    name = "Bridge";
    ignore_volume_control = "yes";
};

pipe = {
    name = "/tmp/pcm-run/pcm.fifo";
    output_rate = 48000;
    output_format = "S16_LE";
    output_channels = 2;
};

metadata = {
    enabled = "yes";
    pipe_name = "/tmp/pcm-run/meta.fifo";
};
```

`output_rate` / `output_format` / `output_channels` は明示的に固定し、リレーは `UARTRELAY_AIRPLAY_FORMAT=s16` で起動してください。s32 コンテナでは 16 bit サンプルのバイト位置（アラインメント）が素材ごとに変わり、再生中にも切り替わってノイズの原因になりました（YouTube の AirPlay で実測）。S16_LE に固定すればアラインメント自体が存在しません。環境変数を付けない場合は従来の s32 自動判定モードで動きます（判定は硬化済みですが、S16 固定が推奨です）。

音量は iPhone のスライダー（−30 dB … 0 dB）をスピーカー音量 0 … 44 にマッピングします（上限 44、既定 22）。スピーカーは目盛りの 3 分の 1 でも十分大きいため、実用的な小音量域だけを使っています。最後の値は `/tmp/pcm-run/last-vol` に保存され、再起動後も復元されます。

### Spotify（PulseAudio / PipeWire パイプシンク）

Spotify クライアントの出力を、パイプシンク経由で 2 本目の FIFO に流します。

```sh
pactl load-module module-pipe-sink \
  file=/tmp/pcm-run/spotify.fifo format=s16le rate=44100 channels=2 \
  sink_name=uart_bridge sink_properties=device.description=UART_Bridge
```

Spotify 再生中のスピーカー音量は固定 64 で、音量調整はアプリのスライダーが PCM 側をスケーリングすることで行います。ここで注意が 2 つあります。

- **PulseAudio の音量はキュービックカーブ**です。表示パーセントと実際の振幅は比例しません（例: 50 % は振幅で約 1/8、約 −18 dB）。スライダーの見た目より効きが強いので、小さめから上げてください。
- アプリ側がフルスケールで送るとオーバードライブしやすいので、**シンク音量に上限**をかけておくのが安全です。

```sh
pactl set-sink-volume uart_bridge 70%   # 上限の目安。環境に合わせて調整
```

## トラブルシューティング（よくあるもの）

| 症状 | 原因と対処 |
| --- | --- |
| プツプツする / 途切れる | リングのアンダーラン。`[stat]` の `ring=` が 0 付近に張り付いていないか、`ur=` が増えていないか確認。ホストの負荷や USB-UART の品質も疑う。ペーシングはリング目標 24576 バイトに対して +1 % / −0.5 % で補正するので、通常は数十秒で回復方向に向かう |
| 音が大きすぎる | 音量フレームが届いていない可能性。起動直後で音量フレーム未受信の間はファームウェアの `DEFAULT_VOL`（16/127）が適用される。AirPlay ならスライダーを一度動かす。Spotify ならシンク音量上限（上記）を下げる |
| スピーカーに接続しない | MAC アドレス違い、ペアリングモードでない、範囲外。`[cfg] speaker=...` の行で設定値を確認し、`--set-speaker` し直す。コア 3.x でビルドしたファームウェアは消費レートが合わずリングが満杯に張り付くので、必ず core 2.0.17（リリースバイナリは対応済み） |
| 音量が勝手に上下する / 暴れる | スピーカーの音量通知をライブラリがエコーバックして二重にコマンドを送る既知の問題。リリースバイナリと CI ビルドには volume-echo パッチ適用済み。ソースからビルドする場合は `patches/` の適用を忘れないこと |
| `[cfg] speaker MAC unset`、`bt=unset` | スピーカー未設定。クイックスタート手順 3 を実行 |
| AirPlay のときだけノイズ | shairport-sync が 48 kHz / `S16_LE` / 2ch に固定され、リレーが `UARTRELAY_AIRPLAY_FORMAT=s16` で起動しているか確認（起動ログに `(s16)` と出る）。s32 自動判定モードでは stderr の `sample shift` 行で判定の様子が見える |

その他の症状・設定リファレンスは [docs/troubleshooting.md](docs/troubleshooting.md) にまとめています。

## 実測スペック

| 項目 | 値 | 備考 |
| --- | --- | --- |
| UART | 921600 bps、8N1、フロー制御なし | CP2102 実測でこれが上限。これより上げると成立しなかった。ペイロード予算 92,160 B/s |
| UART 区間の音声 | Opus、48 kHz ステレオ、256 kbps、20 ms フレーム | 約 32,000 B/s（予算の約 35 %）。符号化前に −6 dB スケーリング |
| Bluetooth 区間 | A2DP / SBC、44.1 kHz | ESP32 側で 48 kHz → 44.1 kHz 線形リサンプル。消費 176.4 KB/s（44.1 kHz ステレオ s16）で、供給と一致することを確認済み |
| リングバッファ | 32 KiB、目標 24576 バイト（75 %） | 目標で約 139 ms 分、満杯で約 186 ms 分。drop-oldest 方針 |
| ペーシング | トークンバケット + リング残量フィードバック | 補正 +1 % / −0.5 %、プリバッファバースト 0.15 秒。v0.2.1 実測レート 1.004〜1.009、リング約 10〜19 KB で回復 |
| 音量 | AirPlay 上限 44 / 既定 22、Spotify 固定 64、起動時 `DEFAULT_VOL` 16（いずれも 127 段階） | AVRCP 絶対音量でスピーカーのアンプを直接制御。PCM はスケーリングしない |
| 遅延 | **未実測** | 既知の内訳はリング目標約 139 ms + Opus フレーム 20 ms で約 160 ms。SBC エンコーダと Bluetooth スタック／スピーカー側バッファは未測定なので、合計は数百 ms（目安 200〜400 ms 程度）という推定にすぎません |

長時間連続再生時の安定性やホスト側 CPU 使用率も、まだ十分な測定ができていません。ファームウェアが 10 秒ごとに出す `[stat]` 行で、実際の環境で確認してください。

## アーキテクチャ概要

```
AirPlay (iPhone / Mac)                Spotify (phone / desktop)
        │                                      │
  shairport-sync                        PipeWire / PulseAudio
  pcm.fifo + meta.fifo                  pipe-sink (spotify.fifo)
        │                                      │
        └──────────────────┬───────────────────┘
                           ▼
                 uartrelay (Linux host)
                 · 入力を 48 kHz ステレオに整える
                 · 信号エネルギーで入力を選択（1.5 秒無音で切替）
                 · −6 dB して Opus エンコード（20 ms フレーム）
                 · リング残量に応じて送信ペースを調整
                           │
                           │ USB-UART 921600 bps
                           ▼
                 ESP32-WROOM-32
                 · Opus デコード → 48 kHz ステレオ PCM
                 · 48 kHz → 44.1 kHz リサンプル
                 · 32 KiB リングバッファ
                 · A2DP / SBC で出力
                           │
                           │ Bluetooth Classic (A2DP / SBC)
                           ▼
                 Bluetooth スピーカー
```

PCM のままではステレオ音声は UART 帯域に収まらないため、ホスト側で Opus に圧縮して転送します。ホストと ESP32 は別々のクロックで動くので、ESP32 がリング残量を `[stat]` 行で返し、ホストが送信ペースを微調整してずれを吸収します。ESP32 からホストへ音声を戻すことはなく、返るのはステータス情報だけです。ネットワーク処理は Linux 側に寄せ、ESP32 は受信・デコード・Bluetooth 出力に専念します（Wi-Fi 不使用）。

詳しくは [docs/architecture.md](docs/architecture.md)、ワイヤフォーマットは [docs/protocol.md](docs/protocol.md) を参照してください。

## ソースからビルド

### ホスト側（uartrelay）

必要なもの: C コンパイラ、pthreads、libopus。

```sh
sudo apt install build-essential libopus-dev   # Debian / Ubuntu / Raspberry Pi OS
git clone https://github.com/Chibiaoiro/esp32-uart-a2dp.git
cd esp32-uart-a2dp/host
make
mkdir -p /tmp/pcm-run
./uartrelay /tmp/pcm-run/pcm.fifo /dev/ttyUSB0 48000
```

OpenWrt 向けクロスコンパイル（aarch64 musl、`zig cc` の例）とスーパーバイザスクリプトは [docs/troubleshooting.md](docs/troubleshooting.md) と [`integrations/openwrt/start-uart.sh`](integrations/openwrt/start-uart.sh) を参照してください。

### ファームウェア

固定バージョンでビルドします。バージョンを変えると動かないことがあります（特にコア 3.x は SBC 消費レートが合わず使えません。理由は [docs/architecture.md](docs/architecture.md) の設計ノート）。

- Arduino IDE 2.x または `arduino-cli`
- ESP32 Arduino core **2.0.17**
- ESP32-A2DP **1.8.12**（`patches/` の 2 パッチを適用。CI とリリースビルドでは自動適用）
- arduino-libopus **1.3.2**
- ボード **ESP32 Dev Module**、パーティションスキーム **Huge APP**（`PartitionScheme=huge_app`）

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  --libraries ~/Arduino/libraries firmware/esp32_uart_a2dp
arduino-cli upload -p /dev/ttyUSB0 \
  --fqbn esp32:esp32:esp32:PartitionScheme=huge_app firmware/esp32_uart_a2dp
```

`patches/esp32-a2dp-volume-echo.patch` は音量の二重送信（暴れ）防止、`patches/esp32-a2dp-neg-diag.patch` は `[stat]` の `sbc=` 診断表示用です（後者は `-DA2DP_NEG_DIAG` 付きでビルドしたときだけ有効）。

スピーカーアドレスは通常 `--set-speaker` で NVS に設定します。コンパイル時のフォールバックとして、ソースの `SPEAKER_ADDR`（`firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`）に書くこともできます。NVS に値がある場合はそちらが優先されます。

```c
static esp_bd_addr_t SPEAKER_ADDR = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
```

## ドキュメント

- [docs/architecture.md](docs/architecture.md): 全体構成、処理の流れ、設計ノート
- [docs/protocol.md](docs/protocol.md): UART のフレーム形式と通信仕様（ワイヤフォーマット v3）
- [docs/troubleshooting.md](docs/troubleshooting.md): 設定リファレンス、OpenWrt ビルド、症状別対処、制限

## ライセンス

[MIT License](LICENSE)

## クレジット

このプロジェクトは、shairport-sync（MIT）、Opus / arduino-libopus（BSD-3-Clause）、ESP32-A2DP（Apache-2.0）、PulseAudio / PipeWire などを利用しています。各ソフトウェアのライセンスと利用条件は、それぞれの配布元を確認してください。

## 関連プロジェクト

ホスト側の実例として、SoftBank Air Terminal 5 (CKB01) を OpenWrt 化して常時稼働サーバーにする [openwrt-ckb01](https://github.com/Chibiaoiro/openwrt-ckb01) と組み合わせて使っています。
