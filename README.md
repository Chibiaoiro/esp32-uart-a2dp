# ESP32 UART A2DP ブリッジ

安価な **ESP32-WROOM-32** を、ただの USB-UART ケーブル1本で、Linux 音声ホスト用の
Bluetooth A2DP トランスミッターに変えます。

ホスト側の小さな C デーモン（`uartrelay`）が、1〜2個の名前付き FIFO から PCM を読み、
**48 kHz / 256 kbps の Opus** に符号化して **921600 bps の UART** へ流します。ESP32 は
Opus パケットをデコードし、32 KiB のリングに貯めて、**Classic A2DP** で Bluetooth
スピーカーへ送ります。ESP32 側で Wi-Fi は一切起動しません。

面白いのは「ESP32 が Bluetooth で鳴る」ことではなく、UART にクロック線がないことです。
ホストと ESP32 は別々の水晶で動くため、送信レートを固定していると、ESP32 のバッファが
ゆっくり枯渇したり溢れたりします。このプロジェクトはそのループを閉じます。ファームウェアは
同じ UART 上で 10 秒ごとにリング残量を報告し、ホストはリングが 75 % になるように再生
レートを微調整します。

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

データは一方向（ホスト → ESP32）に流れ、戻るのは `[stat]` の残量行だけです。線路上を
流れるのは3種類だけ — `A5 5C` のオーディオフレーム、`A5 5B` の音量フレーム、ASCII の
`[stat]` 行です。詳しくは [docs/protocol.md](docs/protocol.md) を参照してください。

## 主な特徴

- **PSRAM なしの ESP32-WROOM-32 で動きます。** Wi-Fi ラジオなし、デュアルラジオ向けの
  ヒープ調整なし、PSRAM も不要です。
- **Opus over UART。** 48 kHz ステレオで約 32 KB/s なら 921600 bps の回線に余裕で
  収まります。同じ品質の非圧縮 PCM では収まりません。
- **バッファ残量フィードバックによるペーシング。** ホストは ESP32 の実際の消費レートに
  合わせて送信レートを変えるので、クロックのずれが音切れにも遅延の増大にもなりません。
- **ホスト側2系統の音源を自動切替。** AirPlay（`shairport-sync`）と Spotify Connect
  （`PipeWire`/`PulseAudio` のパイプシンク）を常に両方読み捨てておき、実際に鳴っている
  ほうを信号エネルギーで選びます。
- **AirPlay の音量が iPhone のスライダーに追従** します（AVRCP の絶対音量）。再起動を
  またいで最後の値を保持します。
- **drop-oldest のリングバッファ** を ESP32 側に搭載。消費者が追いつかなくなったら
  古い音声から捨て、新しいパケットは捨てません。
- **自己診断するファームウェア。** 10 秒ごとの `[stat]` 1行で、リング占有率、アンダー
  ラン、シーケンス欠番、デコードエラー、ピーク/RMS、ヒープを報告します。
- **設定ファイルなし、フレームワークなし。** `#define` と環境変数が少しだけ。C 約
  900 行、Arduino スケッチ約 560 行です。

## 必要なハードウェア

| 部品 | 要件 |
| --- | --- |
| MCU ボード | **ESP32-WROOM-32**（Bluetooth Classic + A2DP Source）。動作確認済みの対象です。 |
| PSRAM | 不要。 |
| USB-UART | CP2102 / CH340 / FT232、またはブリッジ内蔵のボードなら何でも。921600 bps が通ること。 |
| スピーカー | A2DP シンクとして動く Bluetooth スピーカーなら何でも（ほぼすべて該当）。 |
| ホスト | 921600 に対応した UART ドライバの Linux: OpenWrt、Raspberry Pi OS、Debian、Ubuntu など。 |

> **Bluetooth Classic が必須です。** A2DP 音声は BLE ではなく Bluetooth Classic
> （BR/EDR）を使います。**ESP32-S3、ESP32-S2、ESP32-C3、ESP32-C6 は BLE 専用で、
> A2DP スピーカーを動かせません**。「ESP32」として売られていても同じです。
> オリジナルの ESP32（WROOM-32、WROVER、ESP32-WROOM-32E など）は Classic を備えて
> おり、動作します。BLE Audio（LE Audio / LC3）は別の新しい規格で、現行のスピーカーも
> これらのチップも、この用途では使っていません。

## コーデックの経路

独立した2段階です。圧縮は **スピーカーまで届きません**:

```
48 kHz stereo PCM → Opus 256 kbps → UART → Opus decode → 48 kHz PCM
                  → 48k→44.1k → A2DP SBC encoder → Bluetooth → speaker
```

- **UART 区間:** Opus、48 kHz ステレオ、20 ms フレーム、256 kbps 目標。
- **Bluetooth 区間:** スタックがネゴシエートしたとおり。このファームウェアは ESP-IDF
  内蔵の **SBC** エンコーダを 44.1 kHz で使います。ビットプールは Bluetooth スタックと
  スピーカーが決めるもので、このプロジェクトが決めるものではありません。

つまり「256 kbps」はケーブル区間の話で、Bluetooth 音声の話ではありません。Opus は
フルクオリティのステレオをシリアル線に収め、SBC は既製スピーカーで済ませるための
コストです。

## クイックスタート

### 1. ホストデーモンのビルドと実行

依存: C コンパイラ、pthreads、**libopus**（1.5.2 でテスト）。

```sh
# Debian / Ubuntu / Raspberry Pi OS
sudo apt install build-essential libopus-dev
cd host
make

mkdir -p /tmp/pcm-run
./uartrelay /tmp/pcm-run/pcm.fifo /dev/ttyUSB0 48000
```

デーモンは stderr にログを出し、最後の AirPlay 音量を `/tmp/pcm-run/last-vol` に書き、
シリアルデバイスがない間も動き続けます（読み捨てるので、書き込み側をブロックしません）。
デバイスを開き直すのは最大でも 1 秒に 2 回です。供給元は `shairport-sync`（32 bit
ステレオ PCM と `pvol` メタデータ）と PulseAudio/PipeWire のパイプシンク（Spotify）で、
`shairport-sync.conf` のブロックと `pactl` コマンドは
[docs/troubleshooting.md](docs/troubleshooting.md#設定) に、OpenWrt 向けのビルドは
[同じファイルの該当節](docs/troubleshooting.md#openwrt-向けクロスコンパイル) にあります。

### 2. ファームウェアのビルドと書き込み

- Arduino IDE 2.x（または `arduino-cli`）
- **ESP32 ボードサポート 2.0.17** — 3.x は不可、これは必須条件です。
  [docs/architecture.md](docs/architecture.md#設計ノート) を参照
- [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) **1.8.12**
- [arduino-libopus](https://github.com/pschatzmann/arduino-libopus) **1.3.2**

**まずスピーカーのアドレスを設定してください。**
`firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`:

```c
static esp_bd_addr_t SPEAKER_ADDR = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
```

ゼロを自分のスピーカーの Bluetooth アドレスに置き換えます（6 バイト、MSB 先頭。
`AA:BB:CC:DD:EE:FF` なら `0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF`）。アドレスはスマホの
Bluetooth 設定か BLE スキャナーアプリで分かります。ペアリングは PIN `0000` と SSP を
使います。初回はスピーカーをペアリングモードにしてください。

ビルド設定: ボード **ESP32 Dev Module**、パーティションスキーム
**Huge APP (3MB No OTA)**、フラッシュサイズ 4 MB、シリアルモニタ **921600** baud。
`arduino-cli` の場合:

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  --libraries ~/Arduino/libraries firmware/esp32_uart_a2dp
arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  firmware/esp32_uart_a2dp
```

リファレンスビルド（コア 2.0.17）ではフラッシュ 1,183,777 バイト（Huge APP
パーティションの 37 %）、静的 RAM 95,064 バイトを必要とします。

### 3. UART の配線

ESP32 の UART0（開発ボードの USB ポート）← ホストの USB-UART TX/RX/GND。GND は共通に
してください。フロー制御はオフのまま。両端とも 921600 bps です。

## 性能

このリポジトリのコードから測定または導出した値です:

| 項目 | 値 |
| --- | --- |
| 転送コーデック（ホスト → ESP32） | Opus、48 kHz ステレオ、20 ms フレーム、256 kbps |
| UART | 921600 bps、8N1、フロー制御なし → ペイロード 92,160 B/s |
| Opus ストリームの負荷 | 約 32 KB/s、UART ペイロード予算の約 35 % *（計算値）* |
| Bluetooth コーデック | A2DP 上の SBC、44.1 kHz（ビットプールはスタックがネゴシエート） |
| ESP32 リングバッファ | 32 KiB ≈ 44.1 kHz ステレオ S16 の 186 ms *（計算値）* |
| リング残量の目標 | 24 KiB ≈ 139 ms ≈ 75 % *（計算値）* |
| プリバッファバースト | 音声 0.15 秒 *（コード上の定数）* |
| フィードバック間隔 | `[stat]` を 10 秒に1回。30 秒で失効 |
| ファームウェアのフラッシュ | 1,183,777 B（3 MB Huge APP パーティションの 37 %）*（実測、コア 2.0.17）* |
| ファームウェアの静的 RAM | 95,064 B（29 %）、スタック/ヒープに 232,616 B を残す *（実測）* |
| ホストデーモンの CPU/RAM | 未公開（このリポジトリに測定値なし） |

**未測定であり、意図的に主張していないもの:** エンドツーエンドの遅延（経路には
20 ms の Opus フレーミング、0.15 秒のバースト、部分的に満ちたリングがありますが、
インパルス応答の測定はありません）、最大連続再生時間、長時間運転時のアンダーラン率、
ホストの CPU 使用率。ファームウェアは `ur=`/`or=`/`drop=` のカウンタを 10 秒ごとに
出すので、自分のハードウェアで測れます。

## ドキュメント

| 文書 | 内容 |
| --- | --- |
| [docs/architecture.md](docs/architecture.md) | 仕組み（音源、ペーシングループ、ファームウェア、音量）、リポジトリ構成、設計ノート |
| [docs/protocol.md](docs/protocol.md) | ワイヤフォーマット v3: フレーム、受信側の状態遷移、`[stat]` の文法、タイミング |
| [docs/troubleshooting.md](docs/troubleshooting.md) | 設定リファレンス、OpenWrt ビルド、トラブルシューティング、制限と今後の予定 |

## クレジットとライセンス

お世話になっているもの: [shairport-sync](https://github.com/mikebrady/shairport-sync)、
[Opus](https://opus-codec.org/)、
[ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP)、
[arduino-libopus](https://github.com/pschatzmann/arduino-libopus)、
PulseAudio/PipeWire のパイプシンク。

MIT — [LICENSE](LICENSE) を参照。
