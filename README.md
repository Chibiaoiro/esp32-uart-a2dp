# ESP32 UART A2DP Bridge

Turn a cheap **ESP32-WROOM-32** into a Bluetooth A2DP transmitter for a Linux
audio host, over a plain USB-UART cable.

A small C daemon on the host (`uartrelay`) reads PCM from one or two named
FIFOs, encodes it as **Opus at 48 kHz / 256 kbps** and sends it down a
**921600 bps UART**. The ESP32 decodes the Opus packets, buffers them in a
32 KiB ring and feeds a Bluetooth speaker over **Classic A2DP**. Wi-Fi is
never started on the ESP32.

The interesting part is not "ESP32 plays Bluetooth". It is that the UART has
no clock line: host and ESP32 run on separate crystals, so a fixed send rate
slowly drains or overfills the ESP32's buffer. This project closes that loop —
the firmware reports its ring level every 10 s on the same UART, and the host
trims its playback rate toward a 75 %-full ring.

```sh
git clone https://github.com/Chibiaoiro/esp32-uart-a2dp.git
```

## Architecture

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

Data flows one way (host → ESP32); only the `[stat]` level lines travel back.
On the wire there are just three things: `A5 5C` audio frames, `A5 5B` volume
frames and the ASCII `[stat]` line — see [docs/protocol.md](docs/protocol.md).

## Key features

- **Works on a PSRAM-less ESP32-WROOM-32.** No Wi-Fi radio, no heap
  gymnastics for dual radios, no PSRAM requirement.
- **Opus over UART.** 48 kHz stereo at ~32 KB/s fits comfortably in a 921600
  bps line; uncompressed PCM at the same quality does not.
- **Buffer-level feedback pacing.** The host adapts its send rate to the
  ESP32's real consumption rate, so clock drift becomes neither dropouts nor
  growing delay.
- **Two host sources, automatic switching.** AirPlay (`shairport-sync`) and
  Spotify Connect (`PipeWire`/`PulseAudio` pipe sink) are both drained
  continuously; the active one is chosen by signal energy.
- **AirPlay volume follows the iPhone slider** through AVRCP absolute volume,
  persisted across restarts.
- **Drop-oldest ring buffer** on the ESP32: when the consumer falls behind,
  the oldest audio is skipped, never a fresh packet.
- **Self-diagnosing firmware.** One `[stat]` line per 10 s reports ring
  occupancy, underruns, sequence gaps, decode errors, peak/RMS and heap.
- **No config file, no framework.** A handful of `#define`s and environment
  variables; about 900 lines of C and 560 lines of Arduino sketch.

## Hardware requirements

| Part | Requirement |
| --- | --- |
| MCU board | **ESP32-WROOM-32** (Bluetooth Classic + A2DP Source). Tested target. |
| PSRAM | Not required. |
| USB-UART | CP2102 / CH340 / FT232, or any board with a built-in bridge. 921600 bps must work. |
| Speaker | Any Bluetooth speaker that acts as an A2DP sink (virtually all of them). |
| Host | Linux with a 921600-capable UART driver: OpenWrt, Raspberry Pi OS, Debian, Ubuntu, ... |

> **Bluetooth Classic is mandatory.** A2DP audio uses Bluetooth Classic
> (BR/EDR), not BLE. **ESP32-S3, ESP32-S2, ESP32-C3 and ESP32-C6 are BLE-only
> and cannot drive an A2DP speaker**, even though they are sold as "ESP32".
> The original ESP32 (WROOM-32, WROVER, ESP32-WROOM-32E, ...) has Classic and
> works. BLE Audio (LE Audio / LC3) is a different, newer standard that
> present-day speakers and these chips do not use for this purpose.

## Codec path

Two independent stages; the compression does **not** reach the speaker:

```
48 kHz stereo PCM → Opus 256 kbps → UART → Opus decode → 48 kHz PCM
                  → 48k→44.1k → A2DP SBC encoder → Bluetooth → speaker
```

- **UART link:** Opus, 48 kHz stereo, 20 ms frames, 256 kbps target.
- **Bluetooth link:** whatever the stack negotiates. This firmware uses the
  ESP-IDF internal **SBC** encoder at 44.1 kHz; the bitpool is chosen by the
  Bluetooth stack and the speaker, not by this project.

So "256 kbps" describes the cable, not the Bluetooth audio. Opus fits
full-quality stereo into a serial line; SBC is the price of a stock speaker.

## Quick start

### 1. Build and run the host daemon

Dependencies: a C compiler, pthreads and **libopus** (tested with 1.5.2).

```sh
# Debian / Ubuntu / Raspberry Pi OS
sudo apt install build-essential libopus-dev
cd host
make

mkdir -p /tmp/pcm-run
./uartrelay /tmp/pcm-run/pcm.fifo /dev/ttyUSB0 48000
```

The daemon logs to stderr, writes the last AirPlay volume to
`/tmp/pcm-run/last-vol`, and keeps running while the serial device is absent,
draining and discarding so writers never block; the device is re-opened at
most twice per second. Feed it from `shairport-sync` (32-bit stereo PCM plus
`pvol` metadata) and a PulseAudio/PipeWire pipe sink (Spotify): the
`shairport-sync.conf` block and `pactl` command are in
[docs/troubleshooting.md](docs/troubleshooting.md#configuration), the OpenWrt
build in [its own section](docs/troubleshooting.md#cross-compiling-for-openwrt).

### 2. Build and flash the firmware

- Arduino IDE 2.x (or `arduino-cli`)
- **ESP32 board support 2.0.17** — not 3.x, a hard requirement; see
  [docs/architecture.md](docs/architecture.md#engineering-notes)
- [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) **1.8.12**
- [arduino-libopus](https://github.com/pschatzmann/arduino-libopus) **1.3.2**

**Set your speaker's address first.** In
`firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`:

```c
static esp_bd_addr_t SPEAKER_ADDR = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
```

Replace the zeros with your speaker's Bluetooth address (six bytes, MSB first
— e.g. `0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF` for `AA:BB:CC:DD:EE:FF`). It is
in your phone's Bluetooth settings or a BLE scanner app. Pairing uses PIN
`0000` and SSP; put the speaker in pairing mode the first time.

Build settings: board **ESP32 Dev Module**, partition scheme **Huge APP
(3MB No OTA)**, flash size 4 MB, serial monitor **921600** baud. With
`arduino-cli`:

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  --libraries ~/Arduino/libraries firmware/esp32_uart_a2dp
arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  firmware/esp32_uart_a2dp
```

On the reference build (core 2.0.17) this needs 1,183,777 bytes of flash
(37 % of the Huge APP partition) and 95,064 bytes of static RAM.

### 3. Wire the UART

ESP32 UART0 (the USB port on a dev board) ← host USB-UART TX/RX/GND. Use a
common ground. Flow control must stay off. Baud rate 921600 on both ends.

## Performance

Measured or derived from the code in this repository:

| Parameter | Value |
| --- | --- |
| Transport codec (host → ESP32) | Opus, 48 kHz stereo, 20 ms frames, 256 kbps |
| UART | 921600 bps, 8N1, no flow control → 92,160 B/s payload |
| Opus stream load | ≈ 32 KB/s, ≈ 35 % of the UART payload budget *(calculated)* |
| Bluetooth codec | SBC over A2DP, 44.1 kHz (bitpool negotiated by the stack) |
| ESP32 ring buffer | 32 KiB ≈ 186 ms of 44.1 kHz stereo S16 *(calculated)* |
| Ring feedback target | 24 KiB ≈ 139 ms ≈ 75 % full *(calculated)* |
| Prebuffer burst | 0.15 s of audio *(code constant)* |
| Feedback interval | one `[stat]` per 10 s; stale after 30 s |
| Firmware flash | 1,183,777 B (37 % of the 3 MB Huge APP partition) *(measured, core 2.0.17)* |
| Firmware static RAM | 95,064 B (29 %), 232,616 B left for stack/heap *(measured)* |
| Host daemon CPU/RAM | not published (no measurement in this repository) |

**Not measured, and deliberately not claimed:** end-to-end latency (the chain
holds 20 ms of Opus framing, a 0.15 s burst and a partly-full ring, but no
impulse measurement exists), maximum continuous playback time, long-run
underrun rate and host CPU usage. The firmware reports `ur=`/`or=`/`drop=`
counters every 10 s so you can measure them on your own hardware.

## Documentation

| Document | Contents |
| --- | --- |
| [docs/architecture.md](docs/architecture.md) | How it works (sources, pacing loop, firmware, volume), repository layout, engineering notes |
| [docs/protocol.md](docs/protocol.md) | Wire format v3: frames, receiver state machine, `[stat]` grammar, timing |
| [docs/troubleshooting.md](docs/troubleshooting.md) | Configuration reference, OpenWrt build, troubleshooting, limitations and roadmap |

## Credits and license

Standing on: [shairport-sync](https://github.com/mikebrady/shairport-sync),
[Opus](https://opus-codec.org/),
[ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP),
[arduino-libopus](https://github.com/pschatzmann/arduino-libopus), and
PulseAudio/PipeWire pipe sinks.

MIT — see [LICENSE](LICENSE).
