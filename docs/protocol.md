# Wire protocol (version 3)

This document describes what travels over the UART between the host daemon
(`host/uartrelay.c`) and the firmware
(`firmware/esp32_uart_a2dp/esp32_uart_a2dp.ino`). It is enough to write your
own host or device implementation; nothing else is exchanged.

- **Topology:** one host, one ESP32, one UART, full duplex.
- **Host → device:** audio frames and volume frames, binary.
- **Device → host:** ASCII status lines (`[stat]`), for pacing feedback and
  diagnostics.

## 1. Physical layer

| Property | Value |
| --- | --- |
| Baud rate | 921600 |
| Framing | 8 data bits, no parity, 1 stop bit (8N1) |
| Flow control | none (RTS/CTS off) |
| Encoding | binary, no line discipline, raw mode on the host |

At 8N1, one byte costs 10 bit times, so the payload budget is
921600 / 10 = **92,160 bytes/s**. Opus at 256 kbps produces about
32,000 bytes/s, roughly 35 % of that budget; the remainder absorbs framing,
the status lines in the other direction, and packet-size variation.

The host opens the port `O_RDWR | O_NONBLOCK`, puts it in raw mode, and never
blocks on a write for more than 500 ms. The device needs no flow control: if
the host writes faster than the device can consume, the device's ring buffer
policy handles it (section 5) and the feedback loop slows the host down.

## 2. Frame types

Every frame starts with the two-byte prefix `0xA5` then a type byte.

| Type byte | Frame | Length |
| --- | --- | --- |
| `0x5C` | Audio (one Opus packet) | 5 + payload |
| `0x5B` | Volume (0–127) | 3 |

There is no version field, no checksum and no length negotiation. The type
bytes double as the version: an implementation that speaks this document
sends `0x5C` for audio. (Earlier experimental formats used different type
bytes and are not supported by this release.)

### 2.1 Audio frame

```
 offset  bytes  field
 ------  -----  ---------------------------------------------------------
      0    1    magic            0xA5
      1    1    type             0x5C
      2    1    sequence         uint8, wraps 255 -> 0
      3    2    payload length   uint16 little-endian, 1..1275
      5    n    payload          one Opus packet
```

- **Payload:** exactly one Opus packet produced with 48 kHz, 2 channels,
  `OPUS_APPLICATION_AUDIO`, 20 ms frames (960 samples per channel),
  target 256 kbps, VBR. At 50 frames/s that averages about 640 bytes per
  packet, and never more than 1275 (RFC 6716 maximum).
- **Sequence:** incremented once per audio frame, wraps at 256. The receiver
  uses it only to count gaps; it never reorders or retransmits. A single
  lost frame is 20 ms of audio, which the receiver's ring absorbs.
- **Cadence:** one frame per 20 ms of media time. Media time is paced by the
  host (section 4), not by the UART's raw speed.

Example — sequence 7, 160-byte payload:

```
A5 5C 07 A0 00 <160 bytes of Opus>
```

### 2.2 Volume frame

```
 offset  bytes  field
 ------  -----  ---------------------------------------------------------
      0    1    magic            0xA5
      1    1    type             0x5B
      2    1    volume           0..127 (values above 127 are clamped)
```

A volume frame may appear between any two audio frames; it is not tied to a
sequence number and may be repeated. It means "set the speaker's absolute
volume to this value out of 127".

- The host sends it when the AirPlay slider changes, and always once when the
  serial port is (re)opened, because the device forgets the value across a
  reset.
- Repeats are cheap but not free: the device coalesces AVRCP commands to one
  per 200 ms and ignores volume entirely for the first ~3 s after A2DP
  connects (the AVRCP session is not up yet).

Example — volume 22:

```
A5 5B 16
```

## 3. Receiver state machine (device side)

The firmware parser is a byte-at-a-time state machine; it never blocks and it
resynchronises on any framing error.

```
 state 0  hunt magic        on 0xA5 -> state 1, else stay
 state 1  type
           0x5C -> state 2 (audio: sequence)
           0x5B -> state 6 (volume: value)
           0xA5 -> state 1 (repeated magic)
           other-> state 0 (resync)
 state 2  sequence          record; gap -> seq_gaps++; -> state 3
 state 3  length low byte   -> state 4
 state 4  length high byte
           length == 0 or length > 1275 -> opus_errors++; -> state 0
           else -> state 5
 state 5  payload           accumulate exactly `length` bytes, then decode
                           -> state 0
 state 6  volume value      clamp to 127, store, -> state 0
```

Notes:

- Bytes that do not fit the grammar are silently discarded. Boot messages,
  a partially written frame after a host restart, or line noise all just cost
  a resync.
- `0xA5` cannot start a valid UTF-8 sequence, and the device's own ASCII
  output never contains it, so the magic is unambiguous on this link.
- An impossible length is treated as corruption: the packet is dropped and
  the parser hunts for the next magic. Payload corruption itself is not
  detected (no CRC) and would decode to noise for 20 ms.
- Counters (`seq_gaps`, `opus_errors`, underruns) appear in the status line,
  so loss is observable without extra protocol.

## 4. Pacing and the feedback loop

The UART has no clock line. Host audio production and ESP32 consumption run
on different crystals, so a fixed send rate either fills the device ring
forever (growing delay, then drops) or drains it (underruns, clicks).

The host paces playback in media time with a token bucket and trims the rate
from the device's buffer level:

```
credit += elapsed_wall_time                     (capped at 0.15 s)
block_cost = (512 / input_rate) / feedback_rate
if credit >= block_cost: credit -= block_cost   (send the block now)
else: sleep(block_cost - credit)

feedback_rate = clamp(1.0 + (24576 - ring) / 32768 * 0.02, 0.995, 1.01)
```

- A 512-frame block of AirPlay audio at 48 kHz costs 10.67 ms of media time;
  the same block of Spotify audio at 44.1 kHz costs 11.61 ms before
  resampling.
- `ring` is the occupancy in bytes reported by the device. `24576 / 32768`
  is the 75 % target: full-side drops are harmless (drop-oldest), empty-side
  drops are audible, so the loop aims slightly high.
- The ±0.5 % / +1 % clamp limits one 10 s interval to roughly 17 KB of fill
  or 9 KB of drain — less than the ring holds, which prevents the
  full↔empty oscillation a stronger loop produced.
- No status line for 30 s (device rebooted, cable, wrong port) means the
  factor returns to exactly 1.0, so a dead feedback path never stalls
  playback.
- On serial open the host assumes `ring = 0` and starts at the maximum
  factor; the first real status line corrects it.

The 0.15 s of bucket credit is also the prebuffer: after a source switch or a
serial open, the host can send 0.15 s of audio immediately, which fills the
device ring toward the target faster than real time.

## 5. Device ring buffer policy

The device decodes 48 kHz stereo Opus, resamples to 44.1 kHz and stores
16-bit stereo frames in a 32 KiB ring (one byte reserved, so 32,767 usable).

- **Consumer:** the A2DP data callback asks for `len` bytes. It gets what is
  available (4-byte aligned) and zeros for the rest; a short read counts as
  one underrun.
- **Producer:** writes are 4-byte aligned. If the ring cannot hold the whole
  write, the **oldest** bytes are discarded (counted in `drop=`) and the new
  audio is kept. A slow consumer therefore costs a small skip, never a
  permanent backlog of stale audio.
- 32 KiB at 176,400 bytes/s (44.1 kHz stereo S16) is ≈ 186 ms; the 24 KiB
  feedback target is ≈ 139 ms.

The buffer holds ~0.19 s, so it can absorb jitter and a couple of lost
frames, but it cannot hide a consumer that is systematically 2 % slow — that
is what the pacing loop is for.

## 6. Status line (device → host)

Once every 10 s the firmware prints one ASCII line to the same UART:

```
[stat] bt=connected ring=24512/32768 rmin=8128 rmax=30112 frames=1204 gaps=0
ur=0 or=0 drop=0 peak=19344 drms=6120 dzcr=41 cbrms=6122 cbzcr=41 heap=112344
stackfree=7312 att=1 vol=22 up=1830s opus=36000 oerr=0 sbc=44100hz/2-53bp
cblen=512(512-512) cbn=80000 cbtot=40960000
```

*(Field values above are illustrative; the shape and order are what matters.)*

| Field | Meaning |
| --- | --- |
| `bt=` | A2DP connection state: `connected` or `searching` |
| `ring=N/CAP` | current ring occupancy and capacity, bytes |
| `rmin=` / `rmax=` | minimum / maximum occupancy since the previous line |
| `frames=` | Opus packets decoded successfully (total) · `gaps=` sequence gaps |
| `ur=` | underruns (data callback found the ring short) |
| `or=` | overruns (a write had to drop old bytes) |
| `drop=` | bytes discarded by the drop-oldest policy |
| `peak=` | peak absolute sample handed to the Bluetooth stack since the last line |
| `drms=` / `dzcr=` | decoded PCM level / zero-crossing rate per mille (music vs noise check) |
| `cbrms=` / `cbzcr=` | the same meters at the data callback |
| `heap=` | free heap, bytes · `stackfree=` decoder task stack high-water mark |
| `att=` | supervisor connection attempts · `vol=` last volume applied |
| `up=` | uptime, seconds |
| `opus=` / `oerr=` | Opus frames decoded / decode errors |
| `sbc=` | negotiated SBC rate and bitpool range, **only with a patched library and `A2DP_NEG_DIAG`** (see [troubleshooting.md](troubleshooting.md#configuration)) |
| `cblen=` | last callback request, with min–max since the previous line |
| `cbn=` / `cbtot=` | data-callback calls / total bytes requested |

The host uses exactly one field: it looks for a line containing `[stat]` and
`ring=`, parses `ring=%d/%d`, and feeds the first number into the pacing loop.
Everything else is for humans reading the serial monitor. Lines longer than
511 bytes are discarded and the parser resynchronises; the device's boot
messages and the per-event `[bt]`/`[vol]`/`[opus]` lines are ignored.

A host implementation may ignore the status line entirely; it will still get
audio, but the two clocks will slowly drift apart. With the loop, the ring
occupancy stays near the target for hours.

## 7. Capacity and timing summary

| Quantity | Calculation | Value |
| --- | --- | --- |
| UART payload rate | 921600 / 10 | 92,160 B/s |
| Opus stream | 256,000 / 8 | 32,000 B/s (35 %) |
| Frame overhead | 5 bytes per ~640-byte packet | ~1 % |
| Audio frame rate | 1 / 0.020 s | 50 frames/s |
| Ring duration | 32768 / 176400 | ~186 ms |
| Feedback period | firmware timer | 10 s (stale at 30 s) |

## 8. Compatibility

Wire format **v3** is what this release speaks on both sides. The host and
the firmware are versioned together; there is no negotiation, so flash both
from the same tag. If you change the framing, change the type byte (or add a
handshake) so an old counterpart fails cleanly instead of misparsing.
