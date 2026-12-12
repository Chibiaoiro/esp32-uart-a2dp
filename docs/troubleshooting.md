# 設定とトラブルシューティング

クイックスタートと音源レシピは [README](../README.md)、仕組みは [architecture.md](architecture.md)、ワイヤフォーマットは [protocol.md](protocol.md)。この文書はその先: 定数と環境変数の完全なリファレンス、OpenWrt 向けクロスビルド、症状別の表、そして現在の制限。

## 設定

設定ファイルはない。すべてが定数か環境変数。

**ホスト（`host/uartrelay.c`）**

| 定数 | 値 | 意味 |
| --- | --- | --- |
| `OPUS_BITRATE` | 256000 | UART 側の Opus ビットレート |
| `OPUS_FRAME_SAMPLES` | 960 | 48 kHz で 20 ms |
| `FB_RING_TARGET` | 24576 | リング占有率の目標（32 KiB の 75 %） |
| `FB_RING_CAP` | 32768 | ファームウェアが報告するリングの大きさ |
| フィードバックのゲイン / クランプ | 0.02 / 0.995–1.01 | `[stat]` 区間ごとのペーシング補正 |
| `FB_STALE_S` | 30 | フィードバックなしのとき 1.0 倍に戻すまで |
| `PACE_BURST_S` | 0.15 | プリバッファバースト / トークンバケットの深さ |
| `VOL_CAP` | 44 | AirPlay の 0–127 のうち実際に使う範囲 |
| `DEFAULT_AIRPLAY_VOL` | 22 | 最初のスライダーイベントまでの音量 |
| `SPOTIFY_AMP_VOL` | 64 | Spotify 再生中の固定スピーカー音量 |

環境変数: `UARTRELAY_AIRPLAY_FORMAT`（`s16` で S16_LE 固定。未設定は s32 自動判定）、`UARTRELAY_SPOTIFY_FIFO`、`UARTRELAY_META`、`UARTRELAY_LAST_VOL`（音量の永続化ファイルのパス。既定 `/tmp/pcm-run/last-vol`）、`UARTRELAY_DUMP`（フレーム化したストリームをファイルに書き出す。デバッグ用）。

**ファームウェア（`firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`）**

| 定数 | 値 | 意味 |
| --- | --- | --- |
| `SPEAKER_ADDR` | ゼロ | コンパイル時のフォールバック — スピーカーの Bluetooth アドレス（NVS に値があれば使われない） |
| NVS（`uart_a2dp` / `spk_mac`） | 未設定 | 実行時に保存されるアドレス。`uartrelay --set-speaker` が書く |
| `RING_SIZE` | 32 KiB | PCM リングバッファ |
| `DEFAULT_VOL` | 16 | 音量フレームが来ないまま起動したときに適用 |
| `UART_TASK_STACK_BYTES` | 12288 | デコーダタスクのスタック |
| シリアル | 921600 | UART0 のボーレート、8N1 |

**`[stat]` の `sbc=` にはパッチ済みライブラリが必要。** 本家の ESP32-A2DP リリースは、スピーカーが `ESP_A2D_AUDIO_CFG_EVT` でネゴシエートした内容を公開しない。`patches/esp32-a2dp-neg-diag.patch`（`a2dp_neg_*` グローバルを公開）と `-DA2DP_NEG_DIAG` 付きビルドがあれば、このフィールドは実際の SBC レートとビットプール範囲を報告する。どちらかが欠けると 0 を報告。CI とリリースビルドでは、もう1つの `patches/esp32-a2dp-volume-echo.patch`（音量エコー停止）と合わせて両パッチを自動適用する。ローカルビルドでは手で当てること。

### スピーカーの MAC アドレス

アドレスの解決順は、NVS → コンパイル時の `SPEAKER_ADDR` → 未設定（A2DP を起動せず待機）。

```sh
./uartrelay --set-speaker AA:BB:CC:DD:EE:FF /dev/ttyUSB0   # 保存して再起動
./uartrelay --clear-speaker /dev/ttyUSB0                  # 保存値を消す
```

`--set-speaker` は同じ UART に設定フレーム（`A5 5D` + 6 バイト + チェックサム）を送り、デバイスの `[cfg] ok` を待って終了する。`uartrelay` が動いている間はポートを掴んでいるので、止めてから実行する。

ESP32 のパーサは、スピーカーが設定済みでそのスピーカーに繋がらないとき、起動直後の Bluetooth 接続待ち（最大35秒）が終わってから動き出す。その間は ACK が返らないので、ホストは 3 秒おきにフレームを送り直して 10 秒まで待つ。フレーム自体は ESP32 の受信バッファに残るので、後から処理される。

終了コード: `0` ACK あり / `1` MAC の書式・ポート・NVS 書き込みのエラー / `2` フレームは送ったが ACK なし。

`--clear-speaker` のあとはコンパイル時の `SPEAKER_ADDR` に戻る。両方ゼロなら未設定で待機する。

### shairport-sync

shairport-sync は 16 bit ステレオ PCM をパイプに流し、音量をメタデータとして報告する必要がある（サンプル自体はスケーリングしない）:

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

`output_rate` / `output_format` / `output_channels` は明示的に固定し、リレーは `UARTRELAY_AIRPLAY_FORMAT=s16` で起動する。s32 コンテナではサンプルのバイト位置が素材ごと・再生中に変わり得てノイズになるため、S16_LE 固定が推奨（環境変数なしでは硬化済みの s32 自動判定モード）。`pipe` バックエンドはサンプル間のタイミングを持たない生 PCM を渡すので、クロックはリレーになる。

### Spotify

PulseAudio または PipeWire のパイプシンクを、2つ目の FIFO に向ける:

```sh
pactl load-module module-pipe-sink \
  file=/tmp/pcm-run/spotify.fifo format=s16le rate=44100 channels=2 \
  sink_name=uart_bridge sink_properties=device.description=UART_Bridge
pactl set-sink-volume uart_bridge 70%   # 上限の目安。環境に合わせて調整
```

Spotify 再生中のスピーカー音量は固定 64（`SPOTIFY_AMP_VOL`）で、音量調整はアプリのスライダーが PCM をスケーリングすることで行う。PulseAudio の音量はキュービックカーブで表示パーセントと振幅が比例しない（50 % で振幅約 1/8、約 −18 dB）ため、スライダーの見た目より効きが強い。アプリがフルスケールで送るとオーバードライブしやすいので、上記のようにシンク音量へ上限をかけておく。

FIFO は音源ごとに別々にする（AirPlay PCM / メタデータ / Spotify の 3 本）。同じ FIFO を共有すると形式の違うデータが混ざってノイズや無音になる。

## OpenWrt 向けクロスコンパイル

リリースの arm64 バイナリは静的 musl リンク済みで、ルーター上に `libopus` は不要です。ソースからビルドする場合は、ビルドホストでデーモンをクロスコンパイルするか、ルーター自身で `gcc` と `opkg` の `libopus-dev` を使ってコンパイルします。

クロスツールチェーンはどれでも動く。aarch64 musl 向けの `zig cc` の例は Makefile の先頭にある:

```sh
make CC="zig cc -target aarch64-linux-musl" \
     OPUS_CFLAGS="-I/path/to/opus/include" \
     OPUS_LIBS="/path/to/opus/lib/libopus.a -lm"
```

できたバイナリを `/usr/bin/uartrelay` に置き、シリアルモジュールを読み込む:

```sh
opkg update
opkg install kmod-usb-serial kmod-usb-serial-cp210x    # CH340: kmod-usb-serial-ch341
```

スーパーバイザスクリプトの例は [`integrations/openwrt/start-uart.sh`](../integrations/openwrt/start-uart.sh) にある。

## トラブルシューティング

| 症状 | 考えられる原因 |
| --- | --- |
| プツプツする / 途切れる | リングのアンダーラン。`[stat]` の `ring=` が 0 付近に張り付いていないか、`ur=` が増えていないか確認。ペーシングは目標 24576 バイトに対して +1 % / −0.5 % で補正するので通常は数十秒で回復方向に向かう（v0.2.1 実測: リング約 10〜19 KB、レート 1.004〜1.009、プツプツなし）。回復しない場合はホスト負荷、USB-UART の品質、ボーレート（921600 が CP2102 実測上限。これ以上は成立しない）を疑う。 |
| 音量が勝手に上下する / 暴れる | スピーカーの音量通知をライブラリがエコーバックし、絶対音量コマンドの送信者が2つになっている。リリース／CI ビルドには volume-echo パッチ適用済み。ローカルビルドでは `patches/esp32-a2dp-volume-echo.patch` を当てる。 |
| 音が大きすぎる | 音量フレーム未受信の間は `DEFAULT_VOL`（16/127）が適用される。AirPlay ならスライダーを一度動かす（上限 44、既定 22）。Spotify は固定 64 なので、シンク音量上限を下げる（キュービックカーブ注意、上記 Spotify 節）。 |
| `[cfg] speaker MAC unset` が出て `bt=unset` のまま | スピーカーのアドレスが未設定。`uartrelay --set-speaker ...` で設定するか、`SPEAKER_ADDR` に書いてビルドする。 |
| 音が出ず、`[bt] searching` のまま | アドレスは設定されているが接続できない。スピーカーがペアリングモードでない、範囲外、またはアドレスが違う（`[cfg] speaker=...` の行で確認）。スーパーバイザは 15 秒ごとに再試行する。 |
| 音は出るがノイズまじりで途切れ、リングが 32768 に張り付く | ESP32 コア 3.x でビルドしたファームウェア。2.0.17 を使う。 |
| 音が遅い / 低く聞こえる | A2DP のレート不一致。`[stat]` の `sbc=` を確認し（パッチ済みライブラリと `A2DP_NEG_DIAG` が必要、上記参照）、ホストが 48 kHz にリサンプルしていることを確かめる。 |
| リセット直後だけ非常に大きい | ESP32 が音量を忘れている。最初の音量フレームが届くまで `DEFAULT_VOL` を適用する。iPhone のスライダーを一度動かす。 |
| 小さい、または音量が暴れる | AirPlay の音量メタデータがホストに届いていない。`metadata` ブロックと `UARTRELAY_META` を確認する。 |
| AirPlay が有効なときだけプツプツ／ノイズ | shairport-sync が 48 kHz / `S16_LE` / 2ch 固定で、リレーが `UARTRELAY_AIRPLAY_FORMAT=s16` 起動か確認する。s32 自動判定モードでは stderr の `sample shift` 行を見る。 |
| `uartrelay: /dev/ttyUSB0 not available, discarding` | `kmod-usb-serial-cp210x`（または `-ch341`）がない、デバイスパスが違う、ESP32 が挿さっていない、のいずれか。音声はバッファされずに捨てられる。 |
| リングが満杯まで上がって戻らない | 誰も消費していない。A2DP 接続が切れている（`[stat]` の `bt=`）か、想定と違うスケッチが動いている。 |
| `opus_encode failed` | ホストの libopus がない / 合っていない。リンクするヘッダーに対してビルドし直す。 |

## 制限と今後の予定

現在の制限:

- Bluetooth 側は **SBC のみ**（内蔵エンコーダ）。aptX、LDAC、AAC はなし。
- ファームウェアの **48k → 44.1k は線形補間**。安価だが、帯域制限リサンプラではない。
- **スピーカー1台**、接続1本。アドレスは NVS（シリアルで設定）かコンパイル時定数で、切り替えるには再起動が要る。
- AVRCP は**音量のみ**。スピーカーからの再生 / 一時停止や曲情報は扱わない。
- ワイヤフォーマットに **CRC なし**。壊れた長さは検出して再同期するが、壊れたペイロードは検出しない。シーケンスの欠番は数える。
- **設定ファイルなし** — 定数と環境変数のみ。
- 動作確認したのは1つのハードウェア構成のみ（ESP32-WROOM-32 + CP2102 アダプタ + 既製 Bluetooth スピーカー1台）。他のスピーカーは独自の SBC パラメータをネゴシエートする。
- v0.2.1 で確認済み: リリース結合イメージの書き込み、`--set-speaker` の NVS 保存、Spotify 再生（耳で確認、プツプツなし）、リング約 10〜19 KB で回復、レート 1.004〜1.009、SBC 消費 176.4 KB/s と供給の一致。
- 未測定: エンドツーエンド遅延（既知分はリング目標約 139 ms + Opus 20 ms。SBC / Bluetooth バッファ分は未測定で、合計数百 ms は推定）、長時間連続再生の安定性とアンダーラン率、ホスト側 CPU / メモリ使用量。

今後の候補: TOML/INI 設定ファイル、ちゃんとしたリサンプラ（soxr / ポリフェーズ）、ネゴシエートしたパラメータの交換（HELLO/CAPABILITIES）、CRC または COBS フレーミング、systemd ユニットと OpenWrt パッケージ、レイテンシ測定ハーネス。
