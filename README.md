# ESP32 UART A2DP Bridge

Turn a cheap ESP32-WROOM-32 into a Bluetooth A2DP transmitter for a Linux
audio host, over a plain USB-UART cable.

A small C daemon on the host (OpenWrt router, Raspberry Pi, any Linux box)
receives PCM from one or two named FIFOs, encodes it as **Opus at 48 kHz /
256 kbps**, and sends it down a **921600 bps UART**. The ESP32 decodes the
Opus packets, buffers them in 32 KiB of ring buffer, and feeds a Bluetooth
speaker over **Bluetooth Classic A2DP**. No Wi-Fi is used on the ESP32 at
all.

The interesting part is not "ESP32 plays Bluetooth". It is that the UART has
no clock line: the host and the ESP32 run on separate crystals, and a fixed
send rate slowly drains or overfills the ESP32's buffer. This project closes
that loop — the firmware reports its ring level every 10 seconds on the same
UART, and the host trims its playback rate toward a 75 %-full ring — so the
buffer keeps its depth instead of drifting toward empty or full.

---

## Contents

- [Architecture](#architecture)
- [Key features](#key-features)
- [Hardware requirements](#hardware-requirements)
- [Two codecs: UART vs Bluetooth](#two-codecs-uart-vs-bluetooth)
- [Wire protocol at a glance](#wire-protocol-at-a-glance)
- [How it works](#how-it-works)
- [Repository layout](#repository-layout)
- [Building the host daemon](#building-the-host-daemon)
- [Building and flashing the firmware](#building-and-flashing-the-firmware)
- [Configuration](#configuration)
- [Performance](#performance)
- [Engineering notes](#engineering-notes)
- [Troubleshooting](#troubleshooting)
- [Limitations and roadmap](#limitations-and-roadmap)
- [Credits and license](#credits-and-license)

---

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

## Key features

- **Works on a PSRAM-less ESP32-WROOM-32.** No Wi-Fi radio, no heap
  gymnastics for dual radios, no PSRAM requirement.
- **Opus over UART.** 48 kHz stereo audio at ~32 KB/s fits comfortably in a
  921600 bps line; uncompressed PCM at the same quality does not.
- **Buffer-level feedback pacing.** The host adapts its send rate to the
  ESP32's real consumption rate, so clock drift between the two boards does
  not turn into dropouts or a growing delay.
- **Two host sources with automatic switching.** AirPlay (`shairport-sync`)
  and Spotify Connect (`PipeWire`/`PulseAudio` pipe sink) are both drained
  continuously; the active one is chosen by signal energy.
- **AirPlay volume follows the iPhone slider** through AVRCP absolute volume,
  with the value persisted across restarts.
- **Drop-oldest ring buffer** on the ESP32: when the consumer falls behind,
  the oldest audio is skipped, never a fresh packet.
- **Self-diagnosing firmware.** A single `[stat]` line per 10 s reports ring
  occupancy, underruns, sequence gaps, decode errors, peak/RMS, heap and the
  negotiated SBC parameters.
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

## Two codecs: UART vs Bluetooth

These are two independent stages, and the compression does **not** reach the
speaker:

```
48 kHz stereo PCM → Opus 256 kbps → UART → Opus decode → 48 kHz PCM
                  → 48k→44.1k → A2DP SBC encoder → Bluetooth → speaker
```

- **UART link:** Opus, 48 kHz stereo, 20 ms frames, 256 kbps target.
- **Bluetooth link:** whatever the stack negotiates. This firmware uses the
  ESP-IDF internal **SBC** encoder at 44.1 kHz; the bitpool is chosen by the
  Bluetooth stack and the speaker, and is not set by this project.

So "256 kbps" describes the cable, not the Bluetooth audio. Opus is there to
fit full-quality stereo into a serial line; SBC is the price of connecting to
a stock Bluetooth speaker.

## Wire protocol at a glance

Everything on the cable is either a small binary frame (host → device) or one
ASCII status line per 10 s (device → host):

```
audio    A5 5C <seq> <len_lo> <len_hi> <Opus packet>    len 1..1275, 20 ms
volume   A5 5B <vol>                                     vol 0..127
status   "[stat] bt=connected ring=N/32768 ..."          ASCII, every 10 s
```

There is no handshake, no version negotiation and no checksum: an impossible
length is dropped and the parser resynchronises on the next `0xA5`, sequence
gaps are counted, and the ring level in `[stat]` closes the pacing loop. The
full grammar, receiver state machine and timing are in
[docs/protocol.md](docs/protocol.md).

## How it works

### Host: sources and selection

`uartrelay` opens two FIFOs (creating them if needed) and never blocks a
writer:

| Source | FIFO | Format |
| --- | --- | --- |
| AirPlay | `argv[1]`, e.g. `/tmp/pcm-run/pcm.fifo` | s32 stereo, 48 kHz (configurable rate) |
| Spotify | `$UARTRELAY_SPOTIFY_FIFO`, default `/tmp/pcm-run/spotify.fifo` | s16le stereo, 44.1 kHz |

Audio is processed in blocks of 512 stereo frames. Both sources are read
continuously; the inactive one is drained and discarded, so switching sources
never plays stale audio. A block "has energy" when at least 32 of its 512 left
samples are non-zero (neither shairport-sync nor a PulseAudio pipe sink dithers
digital silence, so exact zeros mean silence).

- With no active source, the first source with energy wins.
- With an active source, 1.5 s without energy on it and energy on the other
  one switches over.
- On a switch the encoder, resampler and alignment state are reset, the
  device ring gets a fresh prebuffer burst, and the speaker volume for that
  source is applied.

AirPlay PCM is 32-bit with the 16-bit sample placed at an unknown byte offset
(the source material decides, and it can change at every pause or track
change). The relay detects the alignment structurally on every block —
`(int16)word` fits, or the low half is zero, or the top byte is the sign
extension — and switches extraction only after two consecutive agreeing
blocks.

### Host: encoding and pacing

The chosen block is converted to 48 kHz (linear interpolation for 44.1 kHz
Spotify input; AirPlay already arrives at 48 kHz), scaled by −6 dB for peak
headroom, and accumulated into 20 ms frames (960 samples) for the Opus
encoder at 256 kbps.

Playback is paced to real time by a token bucket: credit refills with wall
clock up to 0.15 s, and each 512-frame block costs its own duration. That
0.15 s of credit is also the prebuffer burst after a source switch, so the
ESP32 ring fills quickly and then the feedback loop takes over.

### Host: ring-level feedback

The firmware prints one `[stat]` line every ~10 s (see
[docs/protocol.md](docs/protocol.md)). The relay reads those lines from the
same UART (opened read/write, never blocking writes) and computes

```
rate = 1.0 + (24576 - ring) / 32768 * 0.02      clamped to [0.995, 1.01]
block cost = (512 / input_rate) / rate
```

`ring` is the reported occupancy in bytes and 24576 is the 75 % target of the
32 KiB ring. Above 1.0 the relay sends slightly faster and eats its own
backlog into the ring; below 1.0 it holds back and lets pipe backpressure
build relay-side. No `[stat]` for 30 s falls back to exactly 1.0. After a
serial open the ring is assumed empty, so the first interval corrects at the
maximum rate.

### Firmware

The sketch starts Bluetooth first (on a clean heap), connects with PIN 0000
and SSP, pre-arms auto-reconnect and a 15 s supervisor retry, then creates the
Opus decoder — after the connection has settled — and starts a UART decoder
task on core 1.

The decoder task parses the frame stream, decodes Opus at 48 kHz, resamples
linearly to 44.1 kHz and writes into the 32 KiB ring. The A2DP data callback
reads the ring; a shortfall is filled with zeros and counted as an underrun.
The SBC encoder is the ESP-IDF internal one, driven by the data callback (no
external encoder object).

### Volume

The iPhone slider arrives as shairport-sync `pvol` metadata (a dB value).
The host maps −30 dB … 0 dB onto 0 … 44 (the useful quiet part of the
speaker's range, since the speaker is already loud at a third of its scale),
persists the last value in `/tmp/pcm-run/last-vol`, and sends it when it
changes — while AirPlay is the active source — and on every serial open.
While Spotify is active a fixed 64 is used, because Spotify's own app slider
scales the PCM before it reaches the FIFO.

The firmware forwards these frames with AVRCP `SetAbsoluteVolume` and disables
the library's PCM scaling (`A2DPNoVolumeControl`), so the speaker's amplifier
is the only volume stage. Commands are coalesced to one per 200 ms and held
back for 3 s after connecting. If no volume frame has arrived since boot, the
firmware applies 16/127 on connect so the amplifier never sits at a stale
level from before a reset.

## Repository layout

```
esp32-uart-a2dp-bridge/
├── README.md
├── LICENSE
├── host/
│   ├── uartrelay.c          host daemon: FIFOs → Opus → UART, feedback pacing
│   └── Makefile
├── firmware/esp32_uart_a2dp/
│   └── esp32_uart_a2dp.ino  ESP32-WROOM-32 sketch: UART → Opus → A2DP
├── docs/
│   └── protocol.md          wire format v3, [stat] grammar, firmware state machine
└── integrations/
    └── openwrt/
        └── start-uart.sh    generic OpenWrt supervisor script
```

## Building the host daemon

Dependencies: a C compiler, pthreads, and **libopus** (tested with 1.5.2).

```sh
# Debian / Ubuntu / Raspberry Pi OS
sudo apt install build-essential libopus-dev
cd host
make

# OpenWrt: install libopus on the router, cross-compile on your build host
# (see "Cross-compiling" below) or compile on the router with gcc + libopus-dev
```

Run it:

```sh
mkdir -p /tmp/pcm-run
./uartrelay /tmp/pcm-run/pcm.fifo /dev/ttyUSB0 48000
```

The daemon logs to stderr, writes the last AirPlay volume to
`/tmp/pcm-run/last-vol`, and keeps running while the serial device is absent
(it drains and discards, so your audio writers never block). The serial device
is re-opened at most twice per second.

### Cross-compiling for OpenWrt

Any cross toolchain works; a `zig cc` example for aarch64 musl is in the
Makefile header:

```sh
make CC="zig cc -target aarch64-linux-musl" \
     OPUS_CFLAGS="-I/path/to/opus/include" \
     OPUS_LIBS="/path/to/opus/lib/libopus.a -lm"
```

Put the resulting binary in `/usr/bin/uartrelay` and load the serial modules:

```sh
opkg update
opkg install kmod-usb-serial kmod-usb-serial-cp210x    # CH340: kmod-usb-serial-ch341
```

An example supervisor script is in
[`integrations/openwrt/start-uart.sh`](integrations/openwrt/start-uart.sh).

## Building and flashing the firmware

### 1. Toolchain and libraries

- Arduino IDE 2.x (or `arduino-cli`)
- **ESP32 board support 2.0.17** — not 3.x. This is a hard requirement; see
  [Engineering notes](#engineering-notes).
- [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) **1.8.12**
- [arduino-libopus](https://github.com/pschatzmann/arduino-libopus) **1.3.2**

### 2. Set your speaker's address

In `firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`:

```c
static esp_bd_addr_t SPEAKER_ADDR = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
```

Replace the zeros with the Bluetooth address of your speaker (six bytes, MSB
first — for example `0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF` for
`AA:BB:CC:DD:EE:FF`). You can find it in your phone's Bluetooth settings or
with a BLE scanner app. Pairing uses PIN `0000` and SSP; put the speaker in
pairing mode the first time.

### 3. Build and upload

- Board: **ESP32 Dev Module**
- Partition scheme: **Huge APP (3MB No OTA)**
- Flash size: 4 MB
- Serial monitor: **921600** baud

With `arduino-cli`:

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  --libraries ~/Arduino/libraries firmware/esp32_uart_a2dp
arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32:PartitionScheme=huge_app \
  firmware/esp32_uart_a2dp
```

On the reference build this sketch needs 1,183,777 bytes of flash (37 % of the
Huge APP partition) and 95,064 bytes of static RAM.

### 4. Wire the UART

ESP32 UART0 (the USB port on a dev board) ← host USB-UART TX/RX/GND. Use a
common ground. Flow control must stay off. Baud rate 921600 on both ends.

## Configuration

There is no config file. Everything is a constant or an environment variable.

**Host (`host/uartrelay.c`)**

| Constant | Value | Meaning |
| --- | --- | --- |
| `OPUS_BITRATE` | 256000 | UART-side Opus bitrate |
| `OPUS_FRAME_SAMPLES` | 960 | 20 ms at 48 kHz |
| `FB_RING_TARGET` | 24576 | target ring occupancy (75 % of 32 KiB) |
| `FB_RING_CAP` | 32768 | ring size the firmware reports |
| feedback gain / clamp | 0.02 / 0.995–1.01 | pacing trim per `[stat]` interval |
| `FB_STALE_S` | 30 | fall back to 1.0× without feedback |
| `PACE_BURST_S` | 0.15 | prebuffer burst / token bucket depth |
| `VOL_CAP` | 44 | AirPlay 0–127 range actually used |
| `DEFAULT_AIRPLAY_VOL` | 22 | volume before the first slider event |
| `SPOTIFY_AMP_VOL` | 64 | fixed speaker level while Spotify plays |

Environment: `UARTRELAY_SPOTIFY_FIFO`, `UARTRELAY_META`,
`UARTRELAY_DUMP` (write the framed stream to a file, for debugging).

**Firmware (`firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`)**

| Constant | Value | Meaning |
| --- | --- | --- |
| `SPEAKER_ADDR` | zeros | **set this** — your speaker's Bluetooth address |
| `RING_SIZE` | 32 KiB | PCM ring buffer |
| `DEFAULT_VOL` | 16 | applied after boot if no volume frame arrives |
| `UART_TASK_STACK_BYTES` | 12288 | decoder task stack |
| serial | 921600 | UART0 baud, 8N1 |

**shairport-sync** needs to deliver 32-bit stereo PCM to a pipe and report
volume as metadata (without scaling the samples itself):

```conf
general = {
    name = "Bridge";
    ignore_volume_control = "yes";
};

pipe = {
    name = "/tmp/pcm-run/pcm.fifo";
    output_rate = 48000;
    output_format = "S32_LE";
};

metadata = {
    enabled = "yes";
    pipe_name = "/tmp/pcm-run/meta.fifo";
};
```

Fix `output_rate` and `output_format` explicitly: shairport-sync otherwise
picks the deepest format of the incoming audio or its defaults (S16_LE /
44100 for classic AirPlay), and the relay expects 32-bit stereo frames. The
`pipe` backend delivers raw PCM with no inter-sample timing, so the relay is
the clock.

For Spotify, point a PulseAudio or PipeWire pipe sink at the second FIFO:

```sh
pactl load-module module-pipe-sink \
  file=/tmp/pcm-run/spotify.fifo format=s16le rate=44100 channels=2
```

and cap the sink volume if the app output would otherwise overdrive the
bridge.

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

**Not measured, and deliberately not claimed:** end-to-end latency (the
signal chain contains 20 ms of Opus framing, the 0.15 s burst and a
partly-full 32 KiB ring, but no impulse measurement has been done), maximum
continuous playback time, long-run underrun rate, and host CPU usage. The
firmware reports `ur=`/`or=`/`drop=` counters every 10 s so you can measure
them on your own hardware.

## Engineering notes

These are the non-obvious decisions in the code, kept because each one fixed a
real failure.

**Arduino core 2.0.17, not 3.x.** On core 3.3.x / ESP-IDF 5.5 the legacy
internal SBC encoder consumed 512 B at about 233/s — roughly 119.5 KB/s, 68 %
of the 176.4 KB/s that 44.1 kHz stereo needs — so the ring stayed pinned full
and about 31 % of the audio was dropped (static and choppiness). The same
library on IDF 4.4 consumed correctly. On core 3.x the managed-encoder path
consumed nothing at all. No `sdkconfig` option explains it, so the project
stays on the core where consumption is proven.

**Static 12 KiB scratch for libopus.** libopus allocates its decoder
pseudostack with a ~60 KB `malloc`. With Bluetooth up, the largest free block
on this board is around 38 KB, the allocation fails, the library keeps a NULL
scratch pointer and CELT writes through it (crash). arduino-libopus exposes
`global_stack` / `scratch_ptr`, so the sketch points both at a static 12 KiB,
8-byte-aligned buffer *before* creating the decoder. Measured peak use for
48 kHz stereo: 8228 bytes.

**The decoder is created after Bluetooth settles,** and `start_raw()` is called
before it, so the Bluetooth stack gets a clean heap at startup.

**Drop-oldest ring buffer.** Truncating *new* data when full splices stale
backlog against fresh audio; discarding the *oldest* bytes costs a small skip
instead. Drop-oldest makes the writer advance the tail, so the ring bodies run
under a critical section (`memcpy` of at most ~3.5 KB, tens of µs) instead of
a lock-free SPSC scheme.

**No library volume scaling.** The library's default volume control applies an
exponential curve to the PCM whenever the speaker reports its absolute volume
(47/127 ≈ −24 dB), which buried music under the speaker's idle hiss. The
sketch passes PCM through untouched and lets the speaker's amp own the level.

**−6 dB before Opus.** Full-scale peaks that ADPCM used to soften survive Opus
intact and clipped the speaker at low volume settings, so the host halves both
channels before encoding.

**Modest feedback gain.** A stronger loop (the first version allowed ±2 %)
moved more bytes per 10 s interval than the ring holds and limit-cycled
between full and empty. 0.02 gain with a 0.995–1.01 clamp caps one interval's
correction at roughly 17 KB of fill or 9 KB of drain, asymmetric toward
staying full, because drops happen on the empty side.

**Not blocking on the UART.** Both the audio path and the volume thread write
through one mutex; writes poll with a 500 ms timeout instead of blocking
forever, and a failure closes the serial port so the main loop can reopen it.

## Troubleshooting

| Symptom | Likely cause |
| --- | --- |
| No sound, `[bt] searching` forever | `SPEAKER_ADDR` still zeros, speaker not in pairing mode, or out of range. The supervisor retries every 15 s. |
| Sound, but static/choppy, ring pinned at 32768 | Firmware built with ESP32 core 3.x. Use 2.0.17. |
| Sound is slow / low-pitched | The A2DP rate mismatch; check `sbc=` in `[stat]` (needs the optional diagnostic patch) and that the host resamples to 48 kHz. |
| Very loud right after a reset | The ESP32 forgot the volume; it applies `DEFAULT_VOL` until the first volume frame arrives. Move the iPhone slider once. |
| Quiet, or volume jumps around | AirPlay volume metadata not reaching the host: check the `metadata` block and `UARTRELAY_META`. |
| Crackles only while AirPlay is active | PCM alignment not settling: look for `sample shift` lines on stderr; check shairport-sync outputs `S32_LE` at 48 kHz. |
| `uartrelay: /dev/ttyUSB0 not available, discarding` | Missing `kmod-usb-serial-cp210x` (or `-ch341`), wrong device path, or the ESP32 is not plugged in. Audio is discarded, not buffered. |
| Ring climbs to full and stays | Nothing is consuming: the A2DP connection dropped (`bt=` in `[stat]`), or the sketch is not the one you think it is. |
| `opus_encode failed` | The host's libopus is missing/mismatched; rebuild against the headers you link. |

## Limitations and roadmap

Current limitations:

- **SBC only** on the Bluetooth side (the internal encoder); no aptX, LDAC or
  AAC.
- **48k → 44.1k linear interpolation** in the firmware: cheap, but not a
  band-limited resampler.
- **One speaker**, one connection, address fixed at compile time.
- **Volume only** over AVRCP; play/pause and track metadata from the speaker
  are not handled.
- **No CRC** in the wire format; a corrupt length is detected and resynced,
  a corrupt payload is not. Sequence gaps are counted.
- **No config file** — constants and environment variables only.
- Tested on one hardware combination (ESP32-WROOM-32 + a CP2102 adapter + one
  stock Bluetooth speaker); other speakers negotiate their own SBC parameters.

Possible next steps: a TOML/INI configuration file, a proper resampler
(soxr/polyphase), a negotiated-parameters exchange (HELLO/CAPABILITIES), CRC
or COBS framing, systemd unit and OpenWrt package, and a latency measurement
harness.

## Credits and license

Standing on: [shairport-sync](https://github.com/mikebrady/shairport-sync),
[Opus](https://opus-codec.org/),
[ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP),
[arduino-libopus](https://github.com/pschatzmann/arduino-libopus), and
PulseAudio/PipeWire pipe sinks.

MIT — see [LICENSE](LICENSE).
