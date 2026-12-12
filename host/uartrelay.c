// uartrelay v9.3.1 — dual-source PCM FIFO relay to the ESP32 bridge
// (Opus output, wire format v3 for prod6b firmware).
// over USB serial, plus iPhone AirPlay slider -> AVRCP volume.
//
// v9.3.1: restore --set-speaker/--clear-speaker/--help (dropped by
// the v9.2/v9.3 rewrite, present in v0.2.1); mask b64_decode's
// accumulator (signed-overflow UB); make g_last_vol atomic (written
// by the meta thread, read by the main loop); UARTRELAY_LAST_VOL env
// so start-uart.sh can honour a non-default RUN_DIR.
//
// v9.3 (2026-12-12): AirPlay static root-cause fix. shairport-sync
// can switch s32 sample alignment mid-session (C -> B observed on
// YouTube AirPlay); v9.2 needed 8 blocks to follow and its 1 s
// silence-unlock re-detected A on an A/B-ambiguous quiet block.
// Two layers now: (1) pin shairport pipe output to S16_LE/48 kHz
// (pipe.output_format/output_rate/output_channels) and run with
// UARTRELAY_AIRPLAY_FORMAT=s16 — no alignment exists to get wrong;
// (2) the s32 auto detector (align.h) is hardened anyway: mutually
// exclusive candidates (A is never picked when B fits), no silence
// unlock, immediate switch on fit collapse, and ambiguous /
// transition blocks are muted instead of wrongly extracted.
//
// v9.2 (2026-12-12): alignment-detector hysteresis. Quiet blocks
// are structurally ambiguous (tiny format-B samples also fit A;
// A always fits B), and the priority-only picker flapped
// 16 -> 8 -> 0 -> 8 mid-session, each wrong extraction bursting
// static. Now: fits are counted over both channels; once locked,
// the shift NEVER switches while the current shift still fits
// the block — a switch requires the current fit to collapse
// plus 8 consecutive unanimous blocks for the new shift. A
// >=1 s silence gap unlocks, so pause/resume/track changes
// re-detect in 2 blocks as before.
//
// v9.0 (2026-12-10): ESP32 ring-level feedback pacing. Open-loop
// 1.0x pacing let jitter drain the ESP32 ring to empty (rmin=0,
// underruns growing = slight pops) with no recovery. Now the
// relay reads the ESP32 [stat] lines back over the same UART
// (serial opened O_RDWR, RX parsed in the main loop, never
// blocking writes) and trims the pacing rate toward a half-full
// ring (target 16384/32768): rate = clamp(1.0 + (target-ring)/
// 32768*0.08, 0.98, 1.02), applied as block cost = dur/rate.
// No stat for >30 s -> rate 1.0 fallback. Prebuffer burst credit
// 0.10 s -> 0.15 s on serial open / source switch so the ring
// fills toward target quickly, then feedback takes over.
// (Initial values; since v9.1 the target is 24576/32768 with
// gain 0.02 and clamp [0.995, 1.01] — see FB_RING_* below.)
//
// v8.8 (2026-12-10): volume-after-reset fix. The relay used to
// forget the last slider volume on restart (g_last_vol = -1) and
// send nothing on serial open, so after a relay/ESP32 restart the
// speaker amp stayed at its previous absolute volume (e.g.
// Spotify's 64) regardless of the slider — "still loud". Now the
// last AirPlay volume is persisted to /tmp/pcm-run/last-vol
// (written on every pvol change, read at startup, default 22),
// and apply_source_volume always sends a volume frame on serial
// open / source switch (Spotify: 64, otherwise last slider vol).
//
// v8.7 (2026-12-10): -6 dB gain (x0.5 in opus_push, both paths)
// for peak headroom — Opus preserves full-scale peaks that ADPCM
// softened, and the Onyx amp was too loud even at vol 3/127.
// Pacing burst 0.15 s -> 0.10 s to reduce ESP32 ring flooding.
//
// v8.6 (2026-12-10): output stage is Opus (48 kHz stereo,
// 256 kbps, 20 ms frames) instead of IMA-ADPCM. AirPlay s16 is
// encoded directly; Spotify s16/44.1k is resampled to 48 kHz
// first. Wire format v3: 0xA5 0x5C <seq> <len lo> <len hi>
// <Opus packet>; volume frame 0xA5 0x5B <vol> unchanged.
//
// v8.5 (2026-12-10): AirPlay and Spotify get separate FIFOs.
// Until v8.4 both wrote /tmp/pcm-run/pcm.fifo: shairport emits
// s32/48kHz with variable sample alignment (A/B/C, see detector),
// PulseAudio's pipe-sink (Soloist) emitted s32le/48kHz format B
// whose quiet passages also fit A/C — the alignment detector
// flapped and extraction gain jumped 256x ("sometimes jumps
// loud"), and interleaved writes garbled audio. Now:
//   AirPlay: argv[1] FIFO, s32/48kHz, alignment detection +
//            alignment detection (unchanged from v8.4).
//   Spotify: /tmp/pcm-run/spotify.fifo (UARTRELAY_SPOTIFY_FIFO),
//            s16le stereo 44.1kHz KNOWN format — no detection;
//            resampled 44.1k -> 48k for Opus. PA config must
//            be: module-pipe-sink file=.../spotify.fifo
//            format=s16le rate=44100 channels=2 (plus the sink
//            volume cap for Soloist's overdriven output).
// Source selection by per-block energy: the active source feeds
// the serial link; the inactive one is drained/discarded (writers
// never block, no stale backlog) but its energy is measured.
// Switch when the active source has been silent (no nonzero-
// energy block) >= 1.5 s and the other source has energy; first
// energy wins when none is active. On switch: stream_reset,
// log, and set speaker amp volume (Spotify: 64/127; AirPlay:
// last slider volume). AirPlay pvol frames are only sent while
// AirPlay is active (g_last_vol is always recorded).
//
// v8.4 pacing kept: token bucket, block duration per active
// source. PA pipe-sink bursts (no hardware clock); shairport
// already paces and the bucket is transparent to it.
//
// Volume path: shairport-sync 'pvol' metadata (first field is
// dB: 0 = full, -30 = slider bottom, -144 = muted) via
// /tmp/pcm-run/meta.fifo (UARTRELAY_META). Requires in
// shairport-sync.conf:
//   metadata = { enabled = "yes"; pipe_name = "/tmp/pcm-run/meta.fifo"; };
// PCM is never scaled here; shairport must run with
// general.ignore_volume_control = "yes".
//
// Usage: uartrelay <airplay-fifo> [serial-dev] [airplay-rate]
//        uartrelay --set-speaker AA:BB:CC:DD:EE:FF [serial-dev]
//        uartrelay --clear-speaker [serial-dev]
// The --set-speaker / --clear-speaker modes do not stream: they send
// the one A5 5D control frame, wait for the ESP32's acknowledgement
// and exit. They let a prebuilt firmware image be pointed at a
// speaker without editing SPEAKER_ADDR and rebuilding (the address
// is kept in the device's NVS). Restored in v9.3.1: the v9.2/v9.3
// rewrite dropped them while the docs still promised them.
//
// Environment:
//   UARTRELAY_AIRPLAY_FORMAT  "s16" = pinned S16_LE from shairport
//                             (recommended); unset = s32 auto-detect
//   UARTRELAY_SPOTIFY_FIFO    second input FIFO (default as below)
//   UARTRELAY_META            metadata FIFO
//   UARTRELAY_LAST_VOL        persisted AirPlay volume file
//   UARTRELAY_DUMP            also write the framed UART stream here
// Defaults (spotify/meta/last-vol) live under /tmp/pcm-run/;
// integrations/openwrt/start-uart.sh exports the UARTRELAY_* names
// derived from its RUN_DIR/SPOTIFY_FIFO/META_FIFO settings.
//
// While the serial device is missing or a write fails, both
// FIFOs are drained and discarded so writers never block.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <opus.h>
#include "align.h"

// ---- serial ----
static int open_serial(const char *dev) {
  // O_RDWR (v9.0): RX carries ESP32 [stat] lines for ring-level
  // feedback. cfmakeraw below disables echo/flow-control, so RX
  // bytes are never echoed back into the ESP32 frame parser.
  int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) return -1;
  struct termios tio;
  if (tcgetattr(fd, &tio) != 0) {
    close(fd);
    return -1;
  }
  cfmakeraw(&tio);
  cfsetispeed(&tio, B921600);
  cfsetospeed(&tio, B921600);
  tio.c_cflag |= (CLOCAL | CREAD);
  tio.c_cflag &= ~CRTSCTS;
  if (tcsetattr(fd, TCSANOW, &tio) != 0) {
    close(fd);
    return -1;
  }
  tcflush(fd, TCOFLUSH);
  return fd;
}

static int write_all(int fd, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EAGAIN) {
      struct pollfd pfd = {.fd = fd, .events = POLLOUT};
      if (poll(&pfd, 1, 500) <= 0) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

#define OPUS_FRAME_SAMPLES 960  // 20 ms at 48 kHz, stereo
#define OPUS_BITRATE 256000
#define OPUS_MAX_PACKET 1275

// ---- sources ----
enum { SRC_AIRPLAY = 0, SRC_SPOTIFY = 1, SRC_COUNT = 2 };
static const char *const SRC_NAME[SRC_COUNT] = {"airplay", "spotify"};
// Block = 512 stereo frames. AirPlay s32 (8 B/frame), Spotify
// s16 (4 B/frame). Accumulation buffer bounds relay-side backlog;
// when full we stop reading and pipe backpressure paces the
// writer (PA bursts at ~5x real time if drained freely).
#define SRC_BUF_CAP (128 * 1024)
typedef struct {
  const char *path;
  int fd;
  int block_bytes;
  int rate;
  uint8_t buf[SRC_BUF_CAP];
  size_t len;            // valid bytes in buf[0..len)
  int has_writer;        // last read did not return EOF
  double next_retry;     // monotonic time to re-probe a writerless FIFO
  double last_energy;    // monotonic time of last nonzero-energy block
} Source;

static Source g_src[SRC_COUNT];
static volatile int g_active_src = -1;  // read by the volume thread
static int g_in_rate = 48000;           // AirPlay input rate (argv)

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// ---- speaker MAC configuration (one-shot, no streaming) ----------------
// Restored from v0.2.1 (the v9.2/v9.3 rewrite dropped this mode while
// README/docs/release notes still documented it). The ESP32 resolves
// its speaker address as: NVS -> compile-time SPEAKER_ADDR -> unset
// (idle). This mode writes the NVS half, so a release .bin works
// without a rebuild. The frame is the same wire format as the audio
// path; the device answers with an ASCII [cfg] line on the same UART.
#define FRAME_TYPE_CFG 0x5D
#define CFG_FRAME_LEN 9  // A5 5D + 6 MAC bytes + XOR of those 6
#define CFG_WAIT_S 10.0  // listen window for the [cfg] line
#define CFG_RESEND_S 3.0 // repeat the (idempotent) frame while waiting

static void usage(const char *prog) {
  fprintf(stderr,
          "usage: %s <airplay-fifo> [serial-dev] [airplay-rate]\n"
          "       %s --set-speaker <AA:BB:CC:DD:EE:FF> [serial-dev]\n"
          "       %s --clear-speaker [serial-dev]\n"
          "\n"
          "  --set-speaker    store the speaker's Bluetooth address in the\n"
          "                   ESP32's NVS and restart it (stop the relay\n"
          "                   first: it owns the port while streaming)\n"
          "  --clear-speaker  forget the stored address (the device falls\n"
          "                   back to the value compiled into the firmware)\n"
          "\n"
          "  --set-speaker 00:00:00:00:00:00 is the same as --clear-speaker.\n",
          prog, prog, prog);
}

static int hex_nibble(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// "AA:BB:CC:DD:EE:FF", also accepting '-' '.' or nothing between octets.
// Returns 0 on success, -1 on a malformed or short address.
static int mac_parse(const char *s, uint8_t out[6]) {
  int n = 0;
  while (*s) {
    while (*s == ':' || *s == '-' || *s == '.') s++;
    if (!*s) break;
    int hi = hex_nibble((unsigned char)s[0]);
    int lo = hex_nibble((unsigned char)s[1]);  // '\0' -> -1
    if (hi < 0 || lo < 0 || n >= 6) return -1;
    out[n++] = (uint8_t)((hi << 4) | lo);
    s += 2;
  }
  return n == 6 ? 0 : -1;
}

static void mac_format(const uint8_t mac[6], char out[18]) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2],
           mac[3], mac[4], mac[5]);
}

static int mac_is_zero(const uint8_t mac[6]) {
  for (int i = 0; i < 6; i++)
    if (mac[i]) return 0;
  return 1;
}

// Send the frame, listen for "[cfg] ok" / "[cfg] err". Returns 0 acked,
// 1 local or device error, 2 sent but no answer within CFG_WAIT_S.
static int send_speaker_config(const uint8_t mac[6], const char *dev) {
  char mac_s[18];
  mac_format(mac, mac_s);
  int fd = open_serial(dev);
  if (fd < 0) {
    fprintf(stderr, "uartrelay: cannot open %s: %s\n", dev, strerror(errno));
    return 1;
  }
  uint8_t frame[CFG_FRAME_LEN] = {0xA5, FRAME_TYPE_CFG, 0, 0, 0, 0, 0, 0, 0};
  memcpy(frame + 2, mac, 6);
  for (int i = 0; i < 6; i++) frame[8] ^= mac[i];
  fprintf(stderr, "uartrelay: %s %s on %s\n",
          mac_is_zero(mac) ? "clearing speaker" : "setting speaker", mac_s,
          dev);

  char line[256];
  size_t len = 0;
  double t0 = now_s();
  double next_send = t0;
  int rc = 2;
  while (now_s() - t0 < CFG_WAIT_S) {
    double now = now_s();
    if (now >= next_send) {
      // Repeat while waiting: the device may still be in its boot sequence
      // (its UART parser starts after the Bluetooth wait when a speaker is
      // configured but out of range), and a repeated frame is harmless.
      if (write_all(fd, frame, sizeof(frame)) != 0) {
        fprintf(stderr, "uartrelay: write to %s failed: %s\n", dev,
                strerror(errno));
        rc = 1;
        break;
      }
      tcdrain(fd);
      next_send = now + CFG_RESEND_S;
    }
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    if (poll(&pfd, 1, 100) <= 0) continue;
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
    for (ssize_t i = 0; i < n; i++) {
      char c = buf[i];
      if (c != '\n' && c != '\r') {
        if (len < sizeof(line) - 1) {
          line[len++] = c;
        } else {
          len = 0;  // overlong line (boot garbage, binary): resync
        }
        continue;
      }
      if (len == 0) continue;
      line[len] = '\0';
      len = 0;
      if (!strstr(line, "[cfg]")) continue;
      fprintf(stderr, "uartrelay: device: %s\n", line);
      if (strstr(line, "[cfg] ok")) rc = 0;
      else if (strstr(line, "[cfg] err")) rc = 1;
      break;
    }
    if (rc != 2) break;
  }
  close(fd);
  if (rc == 2)
    fprintf(stderr,
            "uartrelay: no [cfg] answer within %.0f s. The frame was sent; "
            "if the device was still booting it applies when its UART "
            "parser starts (--set-speaker again to retry).\n",
            CFG_WAIT_S);
  return rc;
}

// ---- streaming state ----
static int g_sfd = -1;
// Serial writes from the audio path (emit_frame) and the volume
// thread share this mutex; closes of g_sfd take it too.
static pthread_mutex_t g_ser_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_seq = 0;
static OpusEncoder *g_opus = NULL;
static int16_t g_opus_pcm[OPUS_FRAME_SAMPLES][2];
static int g_opus_len = 0;

// Sample-alignment detector state (AirPlay s32 auto mode only;
// see align.h). In s16 mode (UARTRELAY_AIRPLAY_FORMAT=s16, paired
// with shairport pipe output_format = "S16_LE") there is no
// alignment to detect.
static AlignState g_align;
static int g_airplay_s16 = 0;

// resampler state (input rate -> 48k linear interpolation)
static int16_t g_prev_l = 0, g_prev_r = 0;
static uint64_t g_in_count = 0, g_out_count = 0;

static int emit_frame(void) {
  uint8_t payload[OPUS_MAX_PACKET];
  int n = opus_encode(g_opus, (const opus_int16 *)g_opus_pcm,
                      OPUS_FRAME_SAMPLES, payload, sizeof(payload));
  if (n < 0) {
    fprintf(stderr, "uartrelay: opus_encode failed: %s\n",
            opus_strerror(n));
    return -1;
  }
  uint8_t frame[5 + OPUS_MAX_PACKET];
  frame[0] = 0xA5;
  frame[1] = 0x5C;
  frame[2] = g_seq++;
  frame[3] = (uint8_t)(n & 0xFF);
  frame[4] = (uint8_t)((n >> 8) & 0xFF);
  memcpy(frame + 5, payload, (size_t)n);
  size_t flen = 5 + (size_t)n;
  pthread_mutex_lock(&g_ser_mu);
  int wrc = (g_sfd >= 0) ? write_all(g_sfd, frame, flen) : 0;
  pthread_mutex_unlock(&g_ser_mu);
  if (wrc != 0) return -1;
  const char *dp = getenv("UARTRELAY_DUMP");
  if (dp) {
    static int dfd = -2;
    if (dfd == -2) dfd = open(dp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dfd >= 0) (void)!write(dfd, frame, flen);
  }
  return 0;
}

static int opus_push(int16_t l, int16_t r) {
  // v8.7: -6 dB headroom on both paths (see header).
  g_opus_pcm[g_opus_len][0] = (int16_t)(l / 2);
  g_opus_pcm[g_opus_len][1] = (int16_t)(r / 2);
  if (++g_opus_len == OPUS_FRAME_SAMPLES) {
    g_opus_len = 0;
    return emit_frame();
  }
  return 0;
}

// Feed one input-rate frame; emits 48k frames via opus_push.
static int rs_push(int16_t l, int16_t r, int in_rate) {
  if (in_rate == 48000) return opus_push(l, r);
  if (g_in_count == 0) {
    g_prev_l = l;
    g_prev_r = r;
    g_in_count = 1;
    return 0;
  }
  for (;;) {
    uint64_t p_num = g_out_count * (uint64_t)in_rate;  // p = p_num/48000
    if (p_num >= g_in_count * 48000ULL) break;
    uint64_t base = (g_in_count - 1) * 48000ULL;
    double frac = (double)(p_num - base) / 48000.0;
    int16_t ol = (int16_t)(g_prev_l + (int)((l - g_prev_l) * frac));
    int16_t orr = (int16_t)(g_prev_r + (int)((r - g_prev_r) * frac));
    if (opus_push(ol, orr) != 0) return -1;
    g_out_count++;
  }
  g_prev_l = l;
  g_prev_r = r;
  g_in_count++;
  return 0;
}

// ---- input pacing (v8.4 token bucket + v9.0 level feedback) ----
// Pace active-source block processing to real time: credit
// refills at wall-clock rate up to PACE_BURST_S, each 512-frame
// block costs its duration. After silence/switch the full credit
// lets a short burst prebuffer the ESP32 ring (~0.19 s); in
// steady state the relay is the clock and pipe backpressure
// paces the writer.
//
// v9.0: open-loop 1.0x pacing has no recovery when jitter drains
// the ESP32 ring (pops on the empty side). The ESP32 prints a
// [stat] line every ~10 s on the same UART; serial_rx_poll()
// parses the ring level and trims the pacing rate toward a
// half-full ring. rate > 1 sends faster (eats relay-side
// backlog into the ring); rate < 1 holds back (backlog builds
// relay-side / pipe backpressure). Sustained >1 is bounded by
// writer supply, so this only redistributes buffering.
#define PACE_BURST_S 0.15
static double g_pace_credit = PACE_BURST_S;
static struct timespec g_pace_last;
static int g_pace_init = 0;

#define FB_RING_CAP 32768
// v9.1: target 75% (pops are empty-side; full side is safe with
// drop-oldest) and gentler gain. v9.0's +-2% authority over the
// 10 s stat interval could move 35 KB per interval — more than
// the ring holds — so the level limit-cycled full<->empty
// (observed 31752 -> 3536 -> 28336 ...). Gain 0.02 with clamp
// [0.995, 1.01] caps one interval's correction at ~17 KB fill /
// ~9 KB drain, asymmetric toward staying full.
#define FB_RING_TARGET 24576
#define FB_STALE_S 30.0
static double g_fb_rate = 1.0;      // pacing rate trim from ring level
static double g_fb_last_stat = -1e9;  // monotonic time of last [stat]
static int g_fb_ring = -1;          // last reported ring level, bytes

static double fb_rate_for_ring(int ring) {
  double r = 1.0 + (double)(FB_RING_TARGET - ring) / FB_RING_CAP * 0.02;
  if (r < 0.995) r = 0.995;
  if (r > 1.01) r = 1.01;
  return r;
}

static void pace_reset(void) {
  g_pace_credit = PACE_BURST_S;  // prebuffer burst toward target
  g_pace_init = 0;
}

static void pace_block(double block_dur) {
  // Feedback trim; stale feedback (>30 s without [stat]) -> 1.0x.
  if (now_s() - g_fb_last_stat <= FB_STALE_S)
    block_dur /= g_fb_rate;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (!g_pace_init) {
    g_pace_last = now;
    g_pace_init = 1;
  }
  double elapsed = (double)(now.tv_sec - g_pace_last.tv_sec) +
                   (double)(now.tv_nsec - g_pace_last.tv_nsec) / 1e9;
  if (elapsed > 0) {
    g_pace_credit += elapsed;
    if (g_pace_credit > PACE_BURST_S) g_pace_credit = PACE_BURST_S;
  }
  if (g_pace_credit >= block_dur) {
    g_pace_credit -= block_dur;
    g_pace_last = now;
    return;
  }
  double wait = block_dur - g_pace_credit;
  g_pace_credit = 0;
  struct timespec req;
  req.tv_sec = (time_t)wait;
  req.tv_nsec = (long)((wait - (double)req.tv_sec) * 1e9);
  nanosleep(&req, NULL);
  clock_gettime(CLOCK_MONOTONIC, &g_pace_last);
}

// ---- ESP32 [stat] feedback (v9.0) ----
// Nonblocking drain of serial RX, called once per main-loop
// iteration. Parses complete lines for "[stat] ... ring=N/CAP"
// and updates the pacing trim. Runs only in the main loop (the
// fd lifecycle owner), so it needs no mutex and can never block
// the write path: reads are O_NONBLOCK and bounded.
static char g_rx_line[512];
static size_t g_rx_len = 0;

static void serial_rx_poll(void) {
  if (g_sfd < 0) return;
  char buf[1024];
  for (;;) {
    ssize_t n = read(g_sfd, buf, sizeof(buf));
    if (n <= 0) return;  // EAGAIN (nothing) or error: retry next loop
    for (ssize_t i = 0; i < n; i++) {
      char c = buf[i];
      if (c == '\n' || c == '\r') {
        if (g_rx_len > 0) {
          g_rx_line[g_rx_len] = '\0';
          const char *rp = strstr(g_rx_line, "[stat]")
                               ? strstr(g_rx_line, "ring=")
                               : NULL;
          int ring = -1, cap = 0;
          if (rp && sscanf(rp, "ring=%d/%d", &ring, &cap) >= 1 &&
              ring >= 0) {
            g_fb_ring = ring;
            g_fb_rate = fb_rate_for_ring(ring);
            g_fb_last_stat = now_s();
            fprintf(stderr, "uartrelay: level ring=%d rate=%.4f\n",
                    ring, g_fb_rate);
          }
          g_rx_len = 0;
        }
      } else if (g_rx_len < sizeof(g_rx_line) - 1) {
        g_rx_line[g_rx_len++] = c;
      } else {
        g_rx_len = 0;  // overlong line (boot garbage): resync
      }
    }
    if (n < (ssize_t)sizeof(buf)) return;
  }
}

static void stream_reset(void) {
  g_seq = 0;
  g_opus_len = 0;
  g_in_count = 0;
  g_out_count = 0;
  g_prev_l = g_prev_r = 0;
  align_reset(&g_align);  // re-detect alignment on a new stream
  pace_reset();  // fresh stream may prebuffer the ESP32 ring
  // Restart the encoder so the decoder gets a clean stream start.
  if (g_opus) opus_encoder_ctl(g_opus, OPUS_RESET_STATE);
}

// ---- volume -> ESP32 ----
static const char *g_meta_fifo = "/tmp/pcm-run/meta.fifo";
// Last AirPlay slider volume 0-127. Persisted to g_last_vol_path so
// a relay restart does not forget it; default 22 (mid quiet band)
// when no file exists yet. Always >= 0 after load_last_vol().
// Written by the meta thread, read by the main loop: keep it atomic.
#define LAST_VOL_PATH "/tmp/pcm-run/last-vol"
#define DEFAULT_AIRPLAY_VOL 22
static _Atomic int g_last_vol = DEFAULT_AIRPLAY_VOL;
// Set from UARTRELAY_LAST_VOL in main() before load_last_vol() (and
// before the meta thread starts); start-uart.sh derives it from
// RUN_DIR so a non-default run dir does not silently lose the value.
static const char *g_last_vol_path = LAST_VOL_PATH;
#define SPOTIFY_AMP_VOL 64   // speaker amp level while Spotify is active

static void load_last_vol(void) {
  FILE *f = fopen(g_last_vol_path, "r");
  if (!f) return;
  int v = -1;
  if (fscanf(f, "%d", &v) == 1 && v >= 0 && v <= 127) g_last_vol = v;
  fclose(f);
}

static void save_last_vol(void) {
  FILE *f = fopen(g_last_vol_path, "w");
  if (!f) {
    fprintf(stderr, "uartrelay: cannot save last volume to %s: %s\n",
            g_last_vol_path, strerror(errno));
    return;
  }
  fprintf(f, "%d\n", g_last_vol);
  fclose(f);
}

// Send one volume frame on the serial link. Takes the serial mutex,
// skips silently while no serial is open. A failed write is logged
// only; the audio path owns serial error handling.
static void send_volume_frame(int vol) {
  uint8_t frame[3] = {0xA5, 0x5B, (uint8_t)vol};
  pthread_mutex_lock(&g_ser_mu);
  if (g_sfd >= 0 && write_all(g_sfd, frame, sizeof(frame)) != 0)
    fprintf(stderr, "uartrelay: volume frame write failed\n");
  pthread_mutex_unlock(&g_ser_mu);
}

// Set the speaker amp for the active source: Spotify gets a fixed
// level (the app slider scales PCM via the PA sink cap instead),
// AirPlay gets the last iPhone slider position. Used on source
// switch and serial (re)open (the ESP32 forgets it on reboot).
// Always sends, even if unchanged: after an ESP32/relay restart
// neither side can assume the speaker amp state.
static void apply_source_volume(void) {
  if (g_active_src == SRC_SPOTIFY)
    send_volume_frame(SPOTIFY_AMP_VOL);
  else
    send_volume_frame(g_last_vol);
}

static int b64_val(int c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

// Decode base64 (whitespace- and padding-tolerant) into out;
// returns the byte count, or -1 if out is too small.
static int b64_decode(const char *in, size_t in_len, uint8_t *out,
                      size_t out_cap) {
  size_t o = 0;
  unsigned acc = 0;
  int nbits = 0;
  for (size_t i = 0; i < in_len; i++) {
    int v = b64_val((unsigned char)in[i]);
    if (v < 0) continue;  // skips '\n' and '=' padding
    acc = (acc << 6) | (unsigned)v;
    nbits += 6;
    if (nbits >= 8) {
      nbits -= 8;
      if (o >= out_cap) return -1;
      out[o++] = (uint8_t)((acc >> nbits) & 0xFF);
      // Keep only the not-yet-emitted low bits. Without this mask acc
      // grows without bound and overflows (UB for signed int) within
      // a few characters of a normal pvol payload.
      acc &= nbits ? ((1u << nbits) - 1u) : 0u;
    }
  }
  return (int)o;
}

// Handle one complete "<item>...</item>" chunk (NUL-terminated copy).
// Only 'pvol' (code 0x70766f6c) matters; everything else is skipped.
static void handle_meta_item(const char *item) {
  if (!strstr(item, "<code>70766f6c</code>")) return;
  const char *d0 = strstr(item, "<data encoding=\"base64\">");
  if (!d0) return;
  d0 += strlen("<data encoding=\"base64\">");
  const char *d1 = strstr(d0, "</data>");
  if (!d1 || d1 <= d0) return;
  uint8_t raw[128];
  int n = b64_decode(d0, (size_t)(d1 - d0), raw, sizeof(raw) - 1);
  if (n <= 0) return;
  raw[n] = 0;
  fprintf(stderr, "uartrelay: pvol raw \"%s\"\n", (const char *)raw);
  // Payload: the first field is the AirPlay volume in dB on this
  // shairport build (0 dB = full, -30 dB = bottom of the slider,
  // -144 = muted) — NOT a 0.0-1.0 fraction. Map the dB range
  // [-30, 0] onto [0, VOL_CAP]: the Onyx is already too loud at
  // ~1/3 of its range, so the full slider is stretched over the
  // quiet band the user actually listens in (2026-12-09 request).
  // The speaker's own buttons can still go above the cap.
  double db = strtod((const char *)raw, NULL);
  const double VOL_CAP = 44.0;
  int vol;
  if (db <= -30.0)
    vol = 0;
  else if (db >= 0.0)
    vol = (int)VOL_CAP;
  else
    vol = (int)((db + 30.0) / 30.0 * VOL_CAP + 0.5);
  double av = vol / 127.0;
  if (vol == g_last_vol) return;
  g_last_vol = vol;
  save_last_vol();
  fprintf(stderr, "uartrelay: AirPlay volume %.2f -> %d/127\n", av, vol);
  // Only drive the amp while AirPlay is the active source; the
  // recorded value is applied on switch back to AirPlay.
  if (g_active_src == SRC_AIRPLAY) send_volume_frame(vol);
}

// Reader thread: follows the metadata pipe across shairport restarts.
static void *meta_thread(void *arg) {
  (void)arg;
  const char *mp = getenv("UARTRELAY_META");
  if (mp && *mp) g_meta_fifo = mp;
  static char buf[8192];
  size_t blen = 0;
  for (;;) {
    if (access(g_meta_fifo, F_OK) != 0) {
      if (mkfifo(g_meta_fifo, 0666) != 0 && errno != EEXIST) {
        sleep(2);
        continue;
      }
    }
    int mfd = open(g_meta_fifo, O_RDONLY);
    if (mfd < 0) {
      sleep(2);
      continue;
    }
    blen = 0;
    for (;;) {
      ssize_t n = read(mfd, buf + blen, sizeof(buf) - blen - 1);
      if (n <= 0) break;  // EOF (writer closed) or error: reopen
      blen += (size_t)n;
      buf[blen] = 0;
      // Consume complete items; keep any trailing partial item.
      char *end;
      while ((end = strstr(buf, "</item>")) != NULL) {
        size_t ilen = (size_t)(end + 7 - buf);
        if (ilen <= 4095) {
          char tmp[4096];
          memcpy(tmp, buf, ilen);
          tmp[ilen] = 0;
          handle_meta_item(tmp);
        }
        size_t rest = blen - ilen;
        memmove(buf, buf + ilen, rest);
        blen = rest;
        buf[blen] = 0;
      }
      if (blen > sizeof(buf) - 1024) {
        // A single item larger than the buffer (cover art) can
        // never complete. Drop the partial item but keep the last
        // "<item>" (or a 6-byte tail so a split "</item>" is still
        // recognised): items after the huge one must survive,
        // otherwise every cover-art transfer eats volume updates.
        char *li = NULL, *p = buf;
        while ((p = strstr(p, "<item>")) != NULL) {
          li = p;
          p += 6;
        }
        if (li && li != buf) {
          size_t rest = blen - (size_t)(li - buf);
          memmove(buf, li, rest);
          blen = rest;
        } else {
          size_t keep = blen < 6 ? blen : 6;
          memmove(buf, buf + blen - keep, keep);
          blen = keep;
        }
        buf[blen] = 0;
        fprintf(stderr, "uartrelay: meta buffer overrun, resync\n");
      }
    }
    close(mfd);
  }
  return NULL;
}

// ---- per-block energy (activity detection) ----
// Digital silence from either source is exact zeros; any real
// audio has most L samples nonzero. >=32/512 nonzero L samples
// counts as energy. (Dithered silence would fool this, but
// neither shairport nor PA pipe-sink dithers silence.)
#define ENERGY_MIN_NONZERO 32

static int spotify_block_energy(const uint8_t *pcm);
static int airplay_block_energy(const uint8_t *pcm) {
  if (g_airplay_s16) return spotify_block_energy(pcm);  // same s16 layout
  int nonzero = 0;
  for (int j = 0; j < 512; j++) {
    uint32_t uw = (uint32_t)pcm[j * 8 + 0] | ((uint32_t)pcm[j * 8 + 1] << 8) |
                  ((uint32_t)pcm[j * 8 + 2] << 16) |
                  ((uint32_t)pcm[j * 8 + 3] << 24);
    if (uw != 0 && ++nonzero >= ENERGY_MIN_NONZERO) return 1;
  }
  return 0;
}

static int spotify_block_energy(const uint8_t *pcm) {
  int nonzero = 0;
  for (int j = 0; j < 512; j++) {
    int16_t l = (int16_t)((uint16_t)pcm[j * 4 + 0] |
                          ((uint16_t)pcm[j * 4 + 1] << 8));
    if (l != 0 && ++nonzero >= ENERGY_MIN_NONZERO) return 1;
  }
  return 0;
}

static int block_energy(int src, const uint8_t *pcm) {
  return src == SRC_AIRPLAY ? airplay_block_energy(pcm)
                            : spotify_block_energy(pcm);
}

// ---- active-source block processing ----
// Returns 0 ok, -1 on serial write failure.
static int process_airplay_block(const uint8_t *pcm) {
  if (g_airplay_s16) {
    // Pinned format: shairport pipe output_format = "S16_LE",
    // output_rate = 48000, output_channels = 2. No alignment.
    for (int j = 0; j < 512; j++) {
      int16_t l = (int16_t)((uint16_t)pcm[j * 4 + 0] |
                            ((uint16_t)pcm[j * 4 + 1] << 8));
      int16_t r = (int16_t)((uint16_t)pcm[j * 4 + 2] |
                            ((uint16_t)pcm[j * 4 + 3] << 8));
      if (rs_push(l, r, g_in_rate) != 0) return -1;
    }
    return 0;
  }
  // s32 auto mode: structural alignment detection (align.h).
  // Ambiguous / transition blocks come back muted rather than
  // wrongly extracted (wrong extraction = burst of static).
  int prev_shift = g_align.shift;
  AlignResult ar = align_process(&g_align, pcm);
  if (ar.switched)
    fprintf(stderr,
            "uartrelay: sample shift %d -> %d (fit a=%d b=%d c=%d)\n",
            prev_shift, ar.shift, ar.fit_a, ar.fit_b, ar.fit_c);
  for (int j = 0; j < 512; j++) {
    if (ar.mute) {
      if (rs_push(0, 0, g_in_rate) != 0) return -1;
      continue;
    }
    uint32_t uwl = (uint32_t)pcm[j * 8 + 0] |
                   ((uint32_t)pcm[j * 8 + 1] << 8) |
                   ((uint32_t)pcm[j * 8 + 2] << 16) |
                   ((uint32_t)pcm[j * 8 + 3] << 24);
    uint32_t uwr = (uint32_t)pcm[j * 8 + 4] |
                   ((uint32_t)pcm[j * 8 + 5] << 8) |
                   ((uint32_t)pcm[j * 8 + 6] << 16) |
                   ((uint32_t)pcm[j * 8 + 7] << 24);
    int16_t l = (int16_t)((int32_t)uwl >> ar.shift);
    int16_t rgt = (int16_t)((int32_t)uwr >> ar.shift);
    if (rs_push(l, rgt, g_in_rate) != 0) return -1;
  }
  return 0;
}

static int process_spotify_block(const uint8_t *pcm) {
  // s16le stereo 44.1kHz, known format: resample to 48k.
  for (int j = 0; j < 512; j++) {
    int16_t l = (int16_t)((uint16_t)pcm[j * 4 + 0] |
                          ((uint16_t)pcm[j * 4 + 1] << 8));
    int16_t r = (int16_t)((uint16_t)pcm[j * 4 + 2] |
                          ((uint16_t)pcm[j * 4 + 3] << 8));
    if (rs_push(l, r, 44100) != 0) return -1;
  }
  return 0;
}

// ---- FIFO handling ----
// Open (creating if needed) a source FIFO nonblocking. chmod 0666
// so the pulse user can write spotify.fifo regardless of umask.
static int open_source_fifo(Source *s) {
  if (access(s->path, F_OK) != 0) {
    if (mkfifo(s->path, 0666) != 0 && errno != EEXIST) {
      perror("mkfifo");
      return -1;
    }
  }
  chmod(s->path, 0666);
  int fd = open(s->path, O_RDONLY | O_NONBLOCK);
  if (fd < 0) perror("open fifo");
  return fd;
}

// Read whatever is available into the accumulation buffer.
// Returns bytes read (0 = nothing/EOF). Tracks writer presence:
// read 0 = no writer (EOF), EAGAIN = writer present, no data.
static size_t source_read(Source *s, double now) {
  if (s->fd < 0) return 0;
  if (!s->has_writer && now < s->next_retry) return 0;
  size_t total = 0;
  for (;;) {
    if (s->len >= SRC_BUF_CAP) break;  // full: backpressure the writer
    ssize_t n = read(s->fd, s->buf + s->len, SRC_BUF_CAP - s->len);
    if (n > 0) {
      s->len += (size_t)n;
      total += (size_t)n;
      s->has_writer = 1;
      continue;
    }
    if (n == 0) {
      // No writer. poll() would return POLLHUP forever on this
      // fd, so exclude it and re-probe periodically.
      s->has_writer = 0;
      s->next_retry = now + 0.5;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      s->has_writer = 1;
    } else if (errno == EINTR) {
      continue;
    } else {
      s->has_writer = 0;
      s->next_retry = now + 0.5;
    }
    break;
  }
  return total;
}

// Drop the first n bytes of the accumulation buffer.
static void source_consume(Source *s, size_t n) {
  if (n >= s->len) {
    s->len = 0;
    return;
  }
  memmove(s->buf, s->buf + n, s->len - n);
  s->len -= n;
}

// Drain complete blocks from an inactive source: measure energy,
// discard. Writers never block; no stale backlog on switch.
static void drain_inactive(int idx, double now) {
  Source *s = &g_src[idx];
  while (s->len >= (size_t)s->block_bytes) {
    if (block_energy(idx, s->buf)) s->last_energy = now;
    source_consume(s, (size_t)s->block_bytes);
  }
}

static void switch_source(int idx) {
  fprintf(stderr, "uartrelay: source %s -> %s\n",
          g_active_src >= 0 ? SRC_NAME[g_active_src] : "none",
          SRC_NAME[idx]);
  g_active_src = idx;
  stream_reset();  // encoder/alignment state + pace credit
  apply_source_volume();
}

int main(int argc, char **argv) {
  if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
    usage(argv[0]);
    return 0;
  }
  // One-shot configuration modes: no FIFOs, no encoder, exit with 0/1/2.
  if (argc >= 2 && (!strcmp(argv[1], "--set-speaker") ||
                    !strcmp(argv[1], "--clear-speaker"))) {
    int clear = !strcmp(argv[1], "--clear-speaker");
    uint8_t mac[6] = {0, 0, 0, 0, 0, 0};
    int dev_idx = 2;
    if (!clear) {
      if (argc < 3) {
        usage(argv[0]);
        return 1;
      }
      if (mac_parse(argv[2], mac) != 0) {
        fprintf(stderr,
                "uartrelay: bad MAC address '%s' (want AA:BB:CC:DD:EE:FF)\n",
                argv[2]);
        return 1;
      }
      dev_idx = 3;
    }
    const char *cdev = (argc > dev_idx) ? argv[dev_idx] : "/dev/ttyUSB0";
    return send_speaker_config(mac, cdev);
  }

  if (argc < 2) {
    usage(argv[0]);
    return 1;
  }
  const char *dev = (argc > 2) ? argv[2] : "/dev/ttyUSB0";
  if (argc > 3) g_in_rate = atoi(argv[3]);
  if (g_in_rate <= 0) g_in_rate = 48000;

  const char *spotify_fifo = getenv("UARTRELAY_SPOTIFY_FIFO");
  if (!spotify_fifo || !*spotify_fifo)
    spotify_fifo = "/tmp/pcm-run/spotify.fifo";

  memset(g_src, 0, sizeof(g_src));
  const char *afmt = getenv("UARTRELAY_AIRPLAY_FORMAT");
  g_airplay_s16 = afmt && strcmp(afmt, "s16") == 0;
  align_reset(&g_align);
  g_src[SRC_AIRPLAY].path = argv[1];
  g_src[SRC_AIRPLAY].block_bytes = g_airplay_s16 ? 512 * 4 : 512 * 8;
  g_src[SRC_AIRPLAY].rate = g_in_rate;
  g_src[SRC_SPOTIFY].path = spotify_fifo;
  g_src[SRC_SPOTIFY].block_bytes = 512 * 4;  // s16 stereo
  g_src[SRC_SPOTIFY].rate = 44100;
  for (int i = 0; i < SRC_COUNT; i++) {
    g_src[i].fd = -1;
    g_src[i].has_writer = 1;  // probe immediately
    g_src[i].last_energy = -1e9;
  }

  signal(SIGPIPE, SIG_IGN);

  const char *lv_path = getenv("UARTRELAY_LAST_VOL");
  if (lv_path && *lv_path) g_last_vol_path = lv_path;
  load_last_vol();
  fprintf(stderr, "uartrelay: last AirPlay volume %d/127\n", g_last_vol);

  int opus_err = 0;
  g_opus = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO,
                               &opus_err);
  if (!g_opus) {
    fprintf(stderr, "uartrelay: opus_encoder_create failed: %s\n",
            opus_strerror(opus_err));
    return 1;
  }
  opus_encoder_ctl(g_opus, OPUS_SET_BITRATE(OPUS_BITRATE));

  fprintf(stderr,
          "uartrelay v9.3.1: airplay %s (%s) + spotify %s -> %s @921600 "
          "(dual-source opus 48k %dkbps, level-paced)\n",
          g_src[SRC_AIRPLAY].path, g_airplay_s16 ? "s16" : "s32-auto",
          g_src[SRC_SPOTIFY].path, dev,
          OPUS_BITRATE / 1000);

  // Volume thread: watches the shairport metadata pipe for pvol.
  // Harmless when the metadata pipe is not configured.
  pthread_t mth;
  if (pthread_create(&mth, NULL, meta_thread, NULL) != 0)
    fprintf(stderr, "uartrelay: could not start meta thread\n");
  else
    pthread_detach(mth);

  double last_serial_try = -1e9;
  double last_serial_note = -1e9;

  for (;;) {
    double now = now_s();

    // (Re)open source FIFOs as needed.
    for (int i = 0; i < SRC_COUNT; i++) {
      if (g_src[i].fd < 0) {
        g_src[i].fd = open_source_fifo(&g_src[i]);
        if (g_src[i].fd < 0) g_src[i].next_retry = now + 2.0;
      }
    }

    // Serial (re)open, at most twice a second.
    if (g_sfd < 0 && now - last_serial_try >= 0.5) {
      last_serial_try = now;
      g_sfd = open_serial(dev);
      if (g_sfd >= 0) {
        fprintf(stderr, "uartrelay: serial open, streaming\n");
        // ESP32 resets on open: ring starts empty. Assume ring=0
        // (max fill trim) until the first real [stat] arrives.
        g_fb_ring = 0;
        g_fb_rate = fb_rate_for_ring(0);
        g_fb_last_stat = now;
        g_rx_len = 0;
        stream_reset();
        apply_source_volume();
      } else if (now - last_serial_note >= 10.0) {
        last_serial_note = now;
        fprintf(stderr, "uartrelay: %s not available, discarding\n", dev);
      }
    }

    // Drain ESP32 [stat] feedback (ring level -> pacing trim).
    serial_rx_poll();

    // Read whatever both writers have produced.
    for (int i = 0; i < SRC_COUNT; i++) source_read(&g_src[i], now);

    // Drain inactive sources (energy measured, data discarded).
    // With no active source both are drained; first energy wins.
    for (int i = 0; i < SRC_COUNT; i++) {
      if (i != g_active_src) drain_inactive(i, now);
    }

    // Source selection.
    if (g_active_src < 0) {
      for (int i = 0; i < SRC_COUNT; i++) {
        if (now - g_src[i].last_energy < 0.5) {
          switch_source(i);
          break;
        }
      }
    } else {
      int other = 1 - g_active_src;
      if (now - g_src[g_active_src].last_energy >= 1.5 &&
          now - g_src[other].last_energy < 0.5) {
        switch_source(other);
      }
    }

    // Process one active block (paced), or wait for data.
    Source *act = g_active_src >= 0 ? &g_src[g_active_src] : NULL;
    if (act && act->len >= (size_t)act->block_bytes) {
      if (block_energy(g_active_src, act->buf)) act->last_energy = now;
      if (g_sfd >= 0) {
        pace_block(512.0 / (double)act->rate);
        int rc = g_active_src == SRC_AIRPLAY
                     ? process_airplay_block(act->buf)
                     : process_spotify_block(act->buf);
        source_consume(act, (size_t)act->block_bytes);
        if (rc != 0) {
          fprintf(stderr, "uartrelay: serial write failed, closing\n");
          pthread_mutex_lock(&g_ser_mu);
          close(g_sfd);
          g_sfd = -1;
          pthread_mutex_unlock(&g_ser_mu);
        }
      } else {
        // No serial: drain and discard so the writer never blocks.
        source_consume(act, (size_t)act->block_bytes);
      }
      continue;
    }

    // Nothing to process: wait for input (writerless FIFOs are
    // excluded; they are re-probed by source_read on a timer).
    struct pollfd pfds[SRC_COUNT + 1];
    int nfds = 0;
    for (int i = 0; i < SRC_COUNT; i++) {
      if (g_src[i].fd >= 0 && g_src[i].has_writer) {
        pfds[nfds].fd = g_src[i].fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
      }
    }
    if (g_sfd >= 0) {  // wake promptly for [stat] feedback
      pfds[nfds].fd = g_sfd;
      pfds[nfds].events = POLLIN;
      pfds[nfds].revents = 0;
      nfds++;
    }
    poll(pfds, nfds, 50);
  }
  return 0;
}
