# ESP32 UART A2DP ブリッジ

## 概要

Linux から USB-UART 経由で ESP32 に音声を送り、Bluetooth A2DP スピーカーで再生するための個人プロジェクトです。

Linux 側で AirPlay と Spotify の音声を受け取り、Opus で圧縮して UART 経由で ESP32 に転送します。ESP32 側では Opus をデコードし、Bluetooth A2DP でスピーカーへ送ります。

ESP32 側では Wi-Fi を使用せず、音声の受信・デコードと Bluetooth への出力に役割を絞っています。

## このプロジェクトについて

Linux と Bluetooth スピーカーの間に ESP32 を置き、音声をシリアル接続で転送する構成を試したものです。

UART は帯域に限りがあるため、PCM 音声をそのまま送るのではなく、ホスト側で Opus に圧縮してから転送しています。ESP32 側で再び PCM に戻し、A2DP の SBC エンコーダを通してスピーカーへ送ります。

主に、限られたメモリとシリアル帯域の中で音声を途切れにくく転送する方法や、Linux 側と ESP32 側の処理タイミングのずれをどう扱うかを試しています。

## アーキテクチャ

音声の流れは次のとおりです。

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
                 · 信号エネルギーで入力を選択
                 · Opus エンコード（20 ms フレーム）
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

Spotify の音声は PipeWire / PulseAudio のパイプシンクからホスト側へ入力します。ホスト側の `uartrelay` が入力音声を処理し、ESP32 へ送信します。

ESP32 からホストへ音声を戻す構成ではありません。ホストへ返すデータは、リングバッファの状態を知らせるステータス情報です。

## 設計メモ

### 1. UART 転送に Opus を使う理由

PCM のままでは、想定しているステレオ音声を UART で転送するには帯域が足りません。そのため、ホスト側で Opus に圧縮してから送っています。

現在の設定では、48 kHz ステレオ、20 ms フレーム、256 kbps を使用しています。これは UART 区間の設定であり、Bluetooth 区間のビットレートを示すものではありません。

### 2. リングバッファと送信ペースの調整

ホストと ESP32 は別々のクロックで動作します。送信速度を固定すると、時間の経過とともに ESP32 側のリングバッファが空になったり、いっぱいになったりする可能性があります。

この対策として、ESP32 から定期的にリングバッファの使用量をホストへ通知し、ホスト側で送信ペースを調整する仕組みを入れています。

この仕組みはバッファの偏りを抑えることを目的としています。長時間再生時の安定性や実際の遅延については、使用環境ごとの測定が必要です。

### 3. ESP32 側で Wi-Fi を使わない理由

音声入力やネットワーク処理は Linux 側で行うため、ESP32 側で Wi-Fi を動かす必要はありません。ESP32 は UART から音声を受け取り、デコードして Bluetooth へ出力する役割にしています。

### 4. 音声入力の切り替え

AirPlay と Spotify の入力をホスト側で監視し、音声の状態に応じて使用する入力を選択します。入力の選択はブロックごとの信号エネルギーを使って行っています。

## 現在の状態

実装できているもの:

- Linux ホストから ESP32 への UART 音声転送
- ホスト側の Opus エンコード、ESP32 側の Opus デコード
- ESP32 から Bluetooth Classic / A2DP での音声出力
- AirPlay と PipeWire / PulseAudio 経由の Spotify を入力として扱うこと
- リングバッファの状態をホストへ返し、送信ペースを調整する仕組み
- スピーカーのアドレスを ESP32 の NVS に保存し、シリアルから設定する仕組み（ビルドし直さずに済む）

以下の項目は、現時点で十分な測定ができていません。

- エンドツーエンドの遅延
- 長時間連続再生時の安定性
- 長時間運転時のアンダーラン発生率
- ホスト側の CPU 使用率とメモリ使用量

そのため、これらについて特定の性能を保証するものではありません。ファームウェアが出力する統計情報（10 秒ごとの `[stat]` 行）を使い、実際の環境で確認する想定です。

## 必要なハードウェア

- ESP32-WROOM-32（Bluetooth Classic / A2DP Source 対応）
- 921600 bps で通信できる USB-UART 接続
- Bluetooth A2DP に対応したスピーカー
- UART ドライバが利用できる Linux ホスト

注意: Bluetooth Classic が必要です。ESP32-S3、ESP32-S2、ESP32-C3、ESP32-C6 など、Bluetooth LE のみを搭載するボードでは、この A2DP 構成は使用できません。

## セットアップ

### ホスト側

必要なもの:

- C コンパイラ
- pthreads
- libopus

Debian / Ubuntu / Raspberry Pi OS の場合:

```sh
sudo apt install build-essential libopus-dev
git clone https://github.com/Chibiaoiro/esp32-uart-a2dp.git
cd esp32-uart-a2dp/host
make
```

ビルド後、入力 FIFO とシリアルデバイスを指定して起動します。

```sh
mkdir -p /tmp/pcm-run
./uartrelay /tmp/pcm-run/pcm.fifo /dev/ttyUSB0 48000
```

スピーカーのアドレスの設定は、同じ `uartrelay` の `--set-speaker` / `--clear-speaker` で行います（次のファームウェアの節）。

`shairport-sync` の設定例や PipeWire / PulseAudio のパイプシンク、OpenWrt 向けのビルドについては [docs/troubleshooting.md](docs/troubleshooting.md) にまとめています。

### ファームウェア

使用するもの:

- Arduino IDE 2.x または `arduino-cli`
- ESP32 Arduino core 2.0.17（3.x では動きません）
- ESP32-A2DP 1.8.12
- arduino-libopus 1.3.2

スピーカーの Bluetooth アドレスは、次のどちらかで設定します。

**書き込んだあと、シリアルから設定する（ビルド不要）**

書き込みが終わったら、ホスト側から次を実行します。

```sh
./uartrelay --set-speaker AA:BB:CC:DD:EE:FF /dev/ttyUSB0
```

ESP32 はそのアドレスを NVS に保存して再起動し、次からはそのスピーカーへ接続します。Releases の `.bin` はこの方法で設定できます。`--set-speaker` はシリアルを直接開くので、`uartrelay` を動かしているときは一度止めてから実行します。設定を消すときは `--clear-speaker` です。

**ソースの `SPEAKER_ADDR` に書く（コンパイル時のフォールバック）**

```c
static esp_bd_addr_t SPEAKER_ADDR = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
```

ファイルは `firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino` です。ゼロの部分を自分のスピーカーの Bluetooth アドレス（6 バイト、MSB 先頭）に置き換えます。この定数は NVS に値がないときだけ使われるので、位置づけは「初期値」です。

どちらも設定されていない場合、ESP32 は A2DP を起動せずに待機し、シリアルへ `[cfg] speaker MAC unset` を出します（`[stat]` の `bt=` は `unset`）。

その後、ボード **ESP32 Dev Module**、パーティションスキーム **Huge APP**（`PartitionScheme=huge_app`）を選択してビルド・書き込みを行います。`arduino-cli` の場合は、例えば次のとおりです。

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  --libraries ~/Arduino/libraries firmware/esp32_uart_a2dp
arduino-cli upload -p /dev/ttyUSB0 \
  --fqbn esp32:esp32:esp32:PartitionScheme=huge_app firmware/esp32_uart_a2dp
```

詳細なコマンドと設定、つまずきやすい点は [docs/troubleshooting.md](docs/troubleshooting.md) を参照してください。

ビルド済みの `uartrelay`（Linux amd64 / arm64）とファームウェアの `.bin` は [Releases](https://github.com/Chibiaoiro/esp32-uart-a2dp/releases) に置いています。リリースのファームウェアは `SPEAKER_ADDR` がプレースホルダのままですが、書き込んだあとに `./uartrelay --set-speaker <スピーカーのアドレス> /dev/ttyUSB0` で設定すれば、そのまま使えます。

### 配線

ESP32 の UART とホスト側 USB-UART を接続します。TX、RX、GND を接続し、両端の GND を共通にしてください。通信速度は両端とも 921600 bps とします。フロー制御は使いません。

## 技術情報

音声経路:

```
48 kHz stereo PCM
    -> Opus encode
    -> USB-UART
    -> Opus decode
    -> 48 kHz PCM
    -> 44.1 kHz resampling
    -> A2DP / SBC
    -> Bluetooth speaker
```

主な設定値:

- UART: 921600 bps、8N1、フロー制御なし
- UART 区間の音声: Opus、48 kHz ステレオ、20 ms フレーム
- Opus の目標ビットレート: 256 kbps
- ESP32 側リングバッファ: 32 KiB
- Bluetooth 出力: A2DP / SBC

これらは現在の実装に基づく設定値です。実際の動作や音質、遅延は接続する機器や環境によって変わります。

## ドキュメント

- [docs/architecture.md](docs/architecture.md): 全体構成、処理の流れ、設計上のメモ
- [docs/protocol.md](docs/protocol.md): UART のフレーム形式と通信仕様
- [docs/troubleshooting.md](docs/troubleshooting.md): セットアップ、設定、トラブルシューティング

## ライセンス

[MIT License](LICENSE)

## クレジット

このプロジェクトは、shairport-sync（MIT）、Opus / arduino-libopus（BSD-3-Clause）、ESP32-A2DP（Apache-2.0）、PulseAudio / PipeWire などを利用しています。各ソフトウェアのライセンスと利用条件は、それぞれの配布元を確認してください。

## 関連プロジェクト

ホスト側の実例として、SoftBank Air Terminal 5 (CKB01) を OpenWrt 化して常時稼働サーバーにする [openwrt-ckb01](https://github.com/Chibiaoiro/openwrt-ckb01) と組み合わせて使っています。
