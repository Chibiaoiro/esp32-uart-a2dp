# Configuration and troubleshooting

Everything that is not explained in the [README](../README.md) or in
[architecture.md](architecture.md) / [protocol.md](protocol.md): the full
constant and environment-variable reference, the OpenWrt cross-build, the
symptom table, and the current limits.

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

**`sbc=` in `[stat]` needs a patched library.** The stock ESP32-A2DP release
does not expose what the speaker negotiated on `ESP_A2D_AUDIO_CFG_EVT`. A
locally patched copy that publishes the `a2dp_neg_*` globals, plus
`A2DP_NEG_DIAG` defined for the sketch, makes the field report the real SBC
rate and bitpool range; without either it reports 0. If your patched library
exports different symbol names, adjust them in the sketch.

### shairport-sync

shairport-sync needs to deliver 32-bit stereo PCM to a pipe and report volume
as metadata (without scaling the samples itself):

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

### Spotify

Point a PulseAudio or PipeWire pipe sink at the second FIFO:

```sh
pactl load-module module-pipe-sink \
  file=/tmp/pcm-run/spotify.fifo format=s16le rate=44100 channels=2
```

and cap the sink volume if the app output would otherwise overdrive the
bridge.

## Cross-compiling for OpenWrt

OpenWrt needs `libopus` on the router: cross-compile the daemon on your build
host, or compile it on the router itself with `gcc` and `libopus-dev` from
`opkg`.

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
[`integrations/openwrt/start-uart.sh`](../integrations/openwrt/start-uart.sh).

## Troubleshooting

| Symptom | Likely cause |
| --- | --- |
| No sound, `[bt] searching` forever | `SPEAKER_ADDR` still zeros, speaker not in pairing mode, or out of range. The supervisor retries every 15 s. |
| Sound, but static/choppy, ring pinned at 32768 | Firmware built with ESP32 core 3.x. Use 2.0.17. |
| Sound is slow / low-pitched | The A2DP rate mismatch; check `sbc=` in `[stat]` (needs the patched library and `A2DP_NEG_DIAG`, see above) and that the host resamples to 48 kHz. |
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
