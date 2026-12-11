# Architecture and engineering notes

How the two halves of the bridge work, end to end, and why the non-obvious
decisions in the code are the way they are. For the byte-level wire format see
[protocol.md](protocol.md); for the block diagram and build steps see the
[README](../README.md).

## Signal path

```
AirPlay PCM (s32, 48 kHz)  ─┐
                            ├─ select by energy ─ 48 kHz stereo ─ Opus 256 kbps
Spotify PCM (s16le, 44.1k) ─┘                                        │
                                           921600 bps UART, 20 ms frames
                                                                     │
ESP32: parse → Opus decode (48 kHz) → linear resample (44.1 kHz) → 32 KiB ring
     → A2DP data callback → internal SBC encoder → Bluetooth speaker
```

The host is the clock. The ESP32 only buffers and reports how full its buffer
is; the host's pacing loop is what keeps the two crystals from drifting apart.

## Host: sources and selection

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

## Host: encoding and pacing

The chosen block is converted to 48 kHz (linear interpolation for 44.1 kHz
Spotify input; AirPlay already arrives at 48 kHz), scaled by −6 dB for peak
headroom, and accumulated into 20 ms frames (960 samples) for the Opus
encoder at 256 kbps.

Playback is paced to real time by a token bucket: credit refills with wall
clock up to 0.15 s, and each 512-frame block costs its own duration. That
0.15 s of credit is also the prebuffer burst after a source switch, so the
ESP32 ring fills quickly and then the feedback loop takes over.

## Host: ring-level feedback

The firmware prints one `[stat]` line every ~10 s (see
[protocol.md](protocol.md#6-status-line-device--host)). The relay reads those
lines from the same UART (opened read/write, never blocking writes) and
computes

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

## Firmware

The sketch starts Bluetooth first (on a clean heap), connects with PIN 0000
and SSP, pre-arms auto-reconnect and a 15 s supervisor retry, then creates the
Opus decoder — after the connection has settled — and starts a UART decoder
task on core 1.

The decoder task parses the frame stream, decodes Opus at 48 kHz, resamples
linearly to 44.1 kHz and writes into the 32 KiB ring. The A2DP data callback
reads the ring; a shortfall is filled with zeros and counted as an underrun.
The SBC encoder is the ESP-IDF internal one, driven by the data callback (no
external encoder object).

## Volume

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
esp32-uart-a2dp/
├── README.md
├── LICENSE
├── host/
│   ├── uartrelay.c          host daemon: FIFOs → Opus → UART, feedback pacing
│   └── Makefile
├── firmware/esp32_uart_a2dp/
│   └── esp32_uart_a2dp.ino  ESP32-WROOM-32 sketch: UART → Opus → A2DP
├── docs/
│   ├── architecture.md      this file: how it works, engineering notes
│   ├── protocol.md          wire format v3, [stat] grammar, firmware state machine
│   └── troubleshooting.md   configuration, OpenWrt build, troubleshooting, limits
└── integrations/
    └── openwrt/
        └── start-uart.sh    generic OpenWrt supervisor script
```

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
