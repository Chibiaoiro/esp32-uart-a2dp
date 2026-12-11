# ESP32 UART A2DP ブリッジ

Linux の音声を USB-UART 1本で ESP32 に渡し、Bluetooth A2DP スピーカーで鳴らすためのブリッジ。入力は AirPlay（`shairport-sync`）と Spotify（PipeWire / PulseAudio のパイプシンク）の2系統。ESP32 側で Wi-Fi は起動しない。

```sh
git clone https://github.com/Chibiaoiro/esp32-uart-a2dp.git
```

## アーキテクチャ

```
        AirPlay (iPhone, Mac)                     Spotify (phone, desktop)
                 │                                            │
         shairport-sync                              PipeWire / PulseAudio
     pcm.fifo + meta.fifo                              pipe-sink (spotify.fifo)
                 │                                            │
                 └───────────────┐             ┌──────────────┘
                                 ▼             ▼
                   ┌─────────────────────────────────────────┐
                   │  uartrelay   (host side, C + libopus)   │
                   │  · PCM → 48 kHz stereo                  │
                   │  · source selection by block energy     │
                   │  · Opus 20 ms frames, 256 kbps          │
                   │  · real-time pacing + ring feedback     │
                   │  · AirPlay volume → AVRCP frame         │
                   └───────┬──────────────────────▲──────────┘
                           │  USB-UART 921600     │  "[stat] ring=N/32768"
                           ▼                      │
                   ┌─────────────────────────────────────────┐
                   │  ESP32-WROOM-32   (Wi-Fi never started) │
                   │  · frame parser, sequence gap counter   │
                   │  · Opus decode → 48 kHz stereo PCM      │
                   │  · 48k → 44.1k linear resampler         │
                   │  · 32 KiB ring, drop-oldest             │
                   │  · A2DP Source, SBC encoder             │
                   │  · AVRCP absolute volume                │
                   └───────┬─────────────────────────────────┘
                           │  Bluetooth Classic (A2DP / SBC)
                           ▼
                     Bluetooth speaker
```

データはホスト → ESP32 の一方向。戻るのはリング残量を伝える `[stat]` 行だけ。線路上を流れるのは `A5 5C` のオーディオフレーム、`A5 5B` の音量フレーム、ASCII の `[stat]` 行の3種類。仕様は [docs/protocol.md](docs/protocol.md)。

## 特徴

- **PSRAM 不要。** ESP32-WROOM-32 単体で動く。Wi-Fi もデュアルラジオ向けのヒープ調整も使わない。
- **Opus over UART。** 48 kHz ステレオで約 32 KB/s。921600 bps のペイロード予算 92,160 B/s に余裕で収まる。同品質の非圧縮 PCM は収まらない。
- **リング残量でペーシング。** UART にクロック線がなく、両端は別々の水晶で動く。送信レートを固定するとリングが枯渇か溢流のどちらかに寄る。ファームは 10 秒ごとに残量を返し、ホストはリング 75% を狙って再生レートを動かす。クロック差が音切れにも遅延の増大にもならない。
- **2系統の音源を自動選択。** AirPlay（`shairport-sync`）と Spotify（PipeWire / PulseAudio のパイプシンク）を常に両方読み捨て、鳴っている方を信号エネルギーで選ぶ。
- **AirPlay の音量に追従。** iPhone のスライダーが AVRCP 絶対音量としてスピーカーに届く。最後の値は再起動をまたいで保持。
- **drop-oldest の 32 KiB リング。** 消費者が追いつかないときは古い音声から捨て、新しいパケットは捨てない。
- **自己診断。** 10 秒ごとの `[stat]` 1行に、リング占有率、アンダーラン、シーケンス欠番、デコードエラー、ピーク / RMS、ヒープを出す。
- **設定ファイルなし、フレームワークなし。** `#define` と環境変数だけ。C 約 900 行、Arduino スケッチ約 560 行。

## 必要なハードウェア

| 部品 | 要件 |
| --- | --- |
| MCU ボード | **ESP32-WROOM-32**（Bluetooth Classic + A2DP Source）。動作確認済みの対象。 |
| PSRAM | 不要 |
| USB-UART | CP2102 / CH340 / FT232、またはブリッジ内蔵のボード。921600 bps が通ること。 |
| スピーカー | A2DP シンクとして動く Bluetooth スピーカー（ほぼすべて該当） |
| ホスト | 921600 bps を扱える UART ドライバの Linux。OpenWrt、Raspberry Pi OS、Debian、Ubuntu など。 |

> **Bluetooth Classic が必須。** A2DP 音声は BLE ではなく Bluetooth Classic（BR/EDR）を使う。**ESP32-S3、ESP32-S2、ESP32-C3、ESP32-C6 は BLE 専用で、A2DP スピーカーを動かせない**（「ESP32」として売られていても同じ）。Classic を積むのはオリジナルの ESP32（WROOM-32、WROVER、ESP32-WROOM-32E など）。BLE Audio（LE Audio / LC3）は別の新しい規格で、現行のスピーカーもこれらのチップも、この用途では使っていない。

## コーデック経路

圧縮は独立した2段。スピーカーまで届くのは SBC だけ。

```
48 kHz stereo PCM → Opus 256 kbps → UART → Opus decode → 48 kHz PCM
                  → 48k→44.1k → A2DP SBC encoder → Bluetooth → speaker
```

- **UART 区間:** Opus、48 kHz ステレオ、20 ms フレーム、256 kbps 目標。
- **Bluetooth 区間:** スタックがネゴシエートしたとおり。このファームウェアは ESP-IDF 内蔵の SBC エンコーダを 44.1 kHz で使う。ビットプールは Bluetooth スタックとスピーカーが決める。

「256 kbps」はケーブル区間の数字で、Bluetooth 音声の数字ではない。Opus がフルクオリティのステレオをシリアル線に収め、SBC は既製スピーカーで済ませるためのコスト。

## クイックスタート

### 1. ホストデーモン

依存: C コンパイラ、pthreads、libopus（1.5.2 で確認）。

```sh
# Debian / Ubuntu / Raspberry Pi OS
sudo apt install build-essential libopus-dev
cd host
make

mkdir -p /tmp/pcm-run
./uartrelay /tmp/pcm-run/pcm.fifo /dev/ttyUSB0 48000
```

ログは stderr。最後の AirPlay 音量は `/tmp/pcm-run/last-vol` に書く。シリアルデバイスがなくても動き続け、書き込み側をブロックしない。デバイスの再オープンは最大 1 秒に 2 回。

供給元は `shairport-sync`（32 bit ステレオ PCM と `pvol` メタデータ）と PulseAudio / PipeWire のパイプシンク（Spotify）。`shairport-sync.conf` のブロックと `pactl` コマンドは [docs/troubleshooting.md](docs/troubleshooting.md#設定)、OpenWrt 向けのビルドは [同じファイルの該当節](docs/troubleshooting.md#openwrt-向けクロスコンパイル) に。

### 2. ファームウェア

- Arduino IDE 2.x（または `arduino-cli`）
- **ESP32 ボードサポート 2.0.17** — 3.x は不可。必須条件（[docs/architecture.md](docs/architecture.md#設計ノート)）
- [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) **1.8.12**
- [arduino-libopus](https://github.com/pschatzmann/arduino-libopus) **1.3.2**

**まずスピーカーのアドレスを設定する。** `firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`:

```c
static esp_bd_addr_t SPEAKER_ADDR = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
```

ゼロを自分のスピーカーの Bluetooth アドレス（6 バイト、MSB 先頭）に置き換える。`AA:BB:CC:DD:EE:FF` なら `0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF`。アドレスはスマホの Bluetooth 設定か BLE スキャナーアプリで分かる。ペアリングは PIN `0000` と SSP。初回はスピーカーをペアリングモードにしておく。

ビルド設定: ボード **ESP32 Dev Module**、パーティションスキーム **Huge APP (3MB No OTA)**、フラッシュサイズ 4 MB、シリアルモニタ **921600** baud。`arduino-cli` の場合:

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  --libraries ~/Arduino/libraries firmware/esp32_uart_a2dp
arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  firmware/esp32_uart_a2dp
```

コア 2.0.17 でのリファレンスビルドはフラッシュ 1,183,777 バイト（Huge APP パーティションの 37%）、静的 RAM 95,064 バイト。

### 3. 配線

ESP32 の UART0（開発ボードの USB ポート）← ホストの USB-UART TX/RX/GND。GND は共通にする。フロー制御はオフ、両端とも 921600 bps。

## 性能

このリポジトリのコードから測定または導出した値。

| 項目 | 値 |
| --- | --- |
| 転送コーデック（ホスト → ESP32） | Opus、48 kHz ステレオ、20 ms フレーム、256 kbps |
| UART | 921600 bps、8N1、フロー制御なし → ペイロード 92,160 B/s |
| Opus ストリームの負荷 | 約 32 KB/s、UART ペイロード予算の約 35% *（計算値）* |
| Bluetooth コーデック | A2DP 上の SBC、44.1 kHz（ビットプールはスタックがネゴシエート） |
| ESP32 リングバッファ | 32 KiB ≈ 44.1 kHz ステレオ S16 の 186 ms *（計算値）* |
| リング残量の目標 | 24 KiB ≈ 139 ms ≈ 75% *（計算値）* |
| プリバッファバースト | 音声 0.15 秒 *（コード上の定数）* |
| フィードバック間隔 | `[stat]` を 10 秒に1回。30 秒で失効 |
| ファームウェアのフラッシュ | 1,183,777 B（3 MB Huge APP パーティションの 37%）*（実測、コア 2.0.17）* |
| ファームウェアの静的 RAM | 95,064 B（29%）、スタック/ヒープに 232,616 B を残す *（実測）* |
| ホストデーモンの CPU/RAM | 未測定（このリポジトリに測定値なし） |

**未測定で、意図的に主張していないもの:** エンドツーエンドの遅延（経路には 20 ms の Opus フレーミング、0.15 秒のバースト、部分的に満ちたリングがあるが、インパルス応答は測っていない）、最大連続再生時間、長時間運転時のアンダーラン率、ホストの CPU 使用率。ファームウェアは `ur=`/`or=`/`drop=` のカウンタを 10 秒ごとに出すので、自分のハードウェアで測れる。

## ドキュメント

| 文書 | 内容 |
| --- | --- |
| [docs/architecture.md](docs/architecture.md) | 仕組み（音源、ペーシングループ、ファームウェア、音量）、リポジトリ構成、設計ノート |
| [docs/protocol.md](docs/protocol.md) | ワイヤフォーマット v3: フレーム、受信側の状態遷移、`[stat]` の文法、タイミング |
| [docs/troubleshooting.md](docs/troubleshooting.md) | 設定リファレンス、OpenWrt ビルド、トラブルシューティング、制限と今後の予定 |

## ライセンス

MIT — [LICENSE](LICENSE)

クレジット: [shairport-sync](https://github.com/mikebrady/shairport-sync)、[Opus](https://opus-codec.org/)、[ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP)、[arduino-libopus](https://github.com/pschatzmann/arduino-libopus)、PulseAudio / PipeWire のパイプシンク。
