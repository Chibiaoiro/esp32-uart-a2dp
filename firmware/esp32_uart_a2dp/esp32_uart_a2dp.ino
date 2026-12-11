/*
 * esp32_uart_a2dp - ESP32-WROOM-32 firmware for esp32-uart-a2dp-bridge.
 *
 * Receives Opus packets over a 921600 bps UART, decodes them to 48 kHz
 * stereo PCM, resamples to 44.1 kHz and feeds a Bluetooth A2DP Source
 * (SBC) towards a Bluetooth speaker. Wi-Fi is never started: on a
 * PSRAM-less ESP32 the Wi-Fi/Bluetooth coexistence and the heap cost of
 * running both radios at once is exactly what broke earlier designs.
 *
 * Signal path inside the firmware:
 *
 *   UART frames -> Opus decode (48 kHz stereo, 20 ms) -> 48k -> 44.1k linear
 *   resample -> 32 KiB ring buffer (drop-oldest) -> A2DP data callback
 *   -> SBC encoder (stack internal) -> Bluetooth speaker
 *
 * Volume: the host sends absolute-volume frames (0-127); this sketch forwards
 * them to the speaker over AVRCP and disables the library's PCM scaling
 * (A2DPNoVolumeControl), so the speaker's own amplifier is the only volume
 * stage. After a reboot, before the first volume frame arrives, the amp is set
 * to DEFAULT_VOL so it never sits at a stale level from before the reset.
 *
 * Build requirements (not optional):
 *   - Arduino ESP32 core 2.0.17 (ESP-IDF 4.4). See docs/architecture.md:
 *     on core 3.x the legacy internal SBC encoder consumed only ~68 % of
 *     44.1 kHz stereo production and the ring stayed pinned full.
 *   - ESP32-A2DP 1.8.12 (pschatzmann)
 *   - arduino-libopus 1.3.2 (fixed-point libopus). The sketch uses that
 *     library's static pseudostack pointers for its 12 KiB scratch buffer;
 *     see the OPUS SCRATCH comment below.
 *   - A board with Bluetooth Classic (BR/EDR) and A2DP: ESP32-WROOM-32.
 *     BLE-only parts (ESP32-S3, S2, C3, C6) cannot drive an A2DP speaker.
 *
 * Speaker address:
 *   Resolved once at boot: a valid MAC in NVS (namespace "uart_a2dp", key
 *   "spk_mac") first, then the compile-time SPEAKER_ADDR below. A prebuilt
 *   .bin is therefore usable as-is: the host sends the A5 5D command
 *   (`uartrelay --set-speaker AA:BB:CC:DD:EE:FF /dev/ttyUSB0`), the sketch
 *   stores the address and restarts. With neither set it stays idle in the
 *   listening state instead of hunting for 00:00:00:00:00:00.
 *
 * Before flashing:
 *   1. Optionally put your speaker's Bluetooth address into SPEAKER_ADDR
 *      below; it is only the fallback when NVS holds nothing.
 *   2. Select "ESP32 Dev Module", partition scheme "Huge APP (3MB No OTA)".
 *   3. Open the serial monitor at 921600 baud to see the [stat] lines.
 */
#include "BluetoothA2DPSource.h"
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include "esp_avrc_api.h"
#include "opus.h"

BluetoothA2DPSource a2dp_source;

// ---- optional: negotiated SBC diagnostics -----------------------------
// The stock ESP32-A2DP release does not expose what the speaker negotiated
// on ESP_A2D_AUDIO_CFG_EVT. A locally patched copy can publish it in these
// globals; define A2DP_NEG_DIAG for such a build. Without the define the
// fields simply report 0. The CI build applies patches/ (volume-echo
// removal + this diagnostic) to the pinned ESP32-A2DP tag and defines
// A2DP_NEG_DIAG; a local build needs the same patch for real values.
#ifdef A2DP_NEG_DIAG
extern "C" {
extern volatile int a2dp_neg_codec_type;
extern volatile int a2dp_neg_sample_rate;
extern volatile int a2dp_neg_min_bitpool;
extern volatile int a2dp_neg_max_bitpool;
}
#define NEG_SAMPLE_RATE (a2dp_neg_sample_rate)
#define NEG_MIN_BITPOOL (a2dp_neg_min_bitpool)
#define NEG_MAX_BITPOOL (a2dp_neg_max_bitpool)
#else
#define NEG_SAMPLE_RATE 0
#define NEG_MIN_BITPOOL 0
#define NEG_MAX_BITPOOL 0
#endif
// Opus decoder (48 kHz stereo, 20 ms frames). Created in setup()
// after the BT connection settles, so BT starts on a clean heap.
static OpusDecoder *g_opus_dec = nullptr;
// ---- OPUS SCRATCH ------------------------------------------------------
// libopus allocates its decoder pseudostack with malloc (about 60 KB). On
// this board that malloc fails once BT is up (~38 KB free heap), the library
// then keeps a NULL scratch pointer and CELT writes through it (crash).
// arduino-libopus exposes the pseudostack pointers, so hand it a static
// 12 KiB buffer before creating the decoder. Measured peak use on the host
// for 48 kHz stereo: 8228 bytes.
extern "C" {
extern char *global_stack;
extern char *scratch_ptr;
}
static char opus_scratch[12 * 1024] __attribute__((aligned(8)));
static volatile uint32_t stat_opus_frames = 0;
static volatile uint32_t stat_opus_err = 0;
// The library's default volume control scales the PCM by an
// exponential curve whenever the speaker reports its absolute
// volume (e.g. 47/127 -> ~1/16 gain): the music ends up buried
// under the speaker's idle hiss. Pass the PCM through untouched
// and let the speaker / AirPlay own the volume instead.
static A2DPNoVolumeControl no_volume_control;
// ---- SET YOUR SPEAKER (fallback only) --------------------------------
// Bluetooth address of the A2DP sink (the speaker), six bytes, MSB first.
// Find it in your phone's Bluetooth settings or with a scanner such as
// "nRF Connect"; format it as 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF.
// This is the compile-time fallback: an address stored in NVS (set at
// runtime by the A5 5D command) wins over it, and the all-zero placeholder
// below simply means "no fallback".
static esp_bd_addr_t SPEAKER_ADDR = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// ---- speaker address: NVS override, configurable over the UART ---------
// Resolution order on boot (see setup()):
//   1. a non-zero 6-byte MAC in NVS -> use it;
//   2. else a non-zero compile-time SPEAKER_ADDR -> use it;
//   3. else stay idle: no A2DP stack, no connection attempt to 00:..:00,
//      just the UART parser waiting for the A5 5D command.
// The command is latched by the uart task and applied in loop(), which
// does the flash write, acknowledges on the same serial line and restarts,
// so the parser itself never blocks on NVS.
#define CFG_NS "uart_a2dp"
#define CFG_KEY_MAC "spk_mac"
#define FRAME_TYPE_CFG 0x5D  // host -> device: 0xA5 0x5D + 6 MAC bytes
                             // + XOR of those 6 (so line noise cannot
                             // store a random address)
static esp_bd_addr_t g_speaker_addr = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
static bool g_speaker_configured = false;
static const char *g_speaker_src = "unset";
static volatile bool g_cfg_pending = false;
static uint8_t g_cfg_mac[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

static bool mac_is_zero(const uint8_t *m) {
  for (int i = 0; i < 6; i++)
    if (m[i]) return false;
  return true;
}
static void mac_to_str(const uint8_t *m, char out[18]) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3],
           m[4], m[5]);
}
// true only for a stored, 6-byte, non-zero address.
static bool nvs_load_speaker(esp_bd_addr_t out) {
  Preferences p;
  if (!p.begin(CFG_NS, true)) return false;  // read-only: never creates
  bool ok = false;
  if (p.getBytesLength(CFG_KEY_MAC) == 6) {
    uint8_t tmp[6];
    if (p.getBytes(CFG_KEY_MAC, tmp, sizeof(tmp)) == 6 && !mac_is_zero(tmp)) {
      memcpy(out, tmp, 6);
      ok = true;
    }
  }
  p.end();
  return ok;
}
static bool nvs_save_speaker(const uint8_t *m) {
  Preferences p;
  if (!p.begin(CFG_NS, false)) return false;
  size_t n = p.putBytes(CFG_KEY_MAC, m, 6);
  p.end();
  return n == 6;
}
static bool nvs_clear_speaker() {
  Preferences p;
  if (!p.begin(CFG_NS, false)) return false;
  bool ok = p.remove(CFG_KEY_MAC);
  p.end();
  return ok;
}

static volatile bool bt_connected = false;
static volatile esp_a2d_connection_state_t bt_conn_state =
    ESP_A2D_CONNECTION_STATE_DISCONNECTED;
// Last absolute volume received from the host (0-127, -1 = none yet).
// Applied to the speaker via AVRCP absolute volume; re-sent on every
// (re)connect so the speaker follows the slider after a drop.
static volatile int g_speaker_vol = -1;
// True once a real volume frame arrives from the host this boot.
// Until then, on_conn defaults g_speaker_vol to DEFAULT_VOL so the
// speaker amp never sits at a stale absolute volume after a reset.
static volatile bool g_vol_frame_received = false;
#define DEFAULT_VOL 16
// Coalescing: drags produce a burst of volume frames, but the
// speaker's AVRCP stack serialises poorly — send at most one
// command per 200 ms, latest value wins, and only once the AVRCP
// session has had ~3 s to come up after the A2DP connection.
static int g_sent_vol = -1;
static uint32_t g_last_vol_send_ms = 0;
static uint32_t g_conn_ms = 0;

// Transaction label for our own SetAbsoluteVolume commands. The
// library uses TL 1 for its volume-change notification flow, so we
// use TL 2 to never collide with an outstanding library command.
#define VOL_TL 2

static void send_speaker_volume(uint8_t v) {
  if (!bt_connected) return;
  esp_err_t err = esp_avrc_ct_send_set_absolute_volume_cmd(VOL_TL, v);
  Serial.printf("[vol] set absolute volume %u -> %s\n", (unsigned)v,
                err == ESP_OK ? "ok" : "fail");
}
static uint32_t bt_start_ms = 0;
static uint32_t bt_last_attempt_ms = 0;
static uint32_t bt_attempt_count = 0;

// ---- ring buffer (32 KiB, drop-oldest) ----
// When the ring is full, discard the OLDEST bytes (4-byte aligned, counted
// in [stat] drop=) rather than truncating the new write: the speaker always
// plays the freshest audio and a slightly slow consumer costs a small skip,
// not a growing delay against stale audio. Drop-oldest makes the writer
// advance rb_tail, so write/read bodies run inside rb_mux (memcpy of <= ~3.5
// KB, tens of microseconds) instead of lock-free SPSC.
static const size_t RING_SIZE = 32 * 1024;
static uint8_t ring_buf[RING_SIZE];
static volatile size_t rb_head = 0;
static volatile size_t rb_tail = 0;
static portMUX_TYPE rb_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t stat_underruns = 0;
static volatile uint32_t stat_overruns = 0;
static volatile uint32_t stat_dropped_bytes = 0;
// Occupancy watermark since the previous [stat] line.
static volatile size_t stat_ring_min = RING_SIZE;
static volatile size_t stat_ring_max = 0;

static inline size_t rb_available() {
  size_t h = rb_head, t = rb_tail;
  return (h >= t) ? (h - t) : (RING_SIZE - t + h);
}
// Caller must hold rb_mux.
static inline void rb_watermark_locked() {
  size_t avail = rb_available();
  if (avail < stat_ring_min) stat_ring_min = avail;
  if (avail > stat_ring_max) stat_ring_max = avail;
}
static void rb_reset() {
  portENTER_CRITICAL(&rb_mux);
  rb_head = rb_tail = 0;
  stat_ring_min = RING_SIZE;
  stat_ring_max = 0;
  portEXIT_CRITICAL(&rb_mux);
}
static size_t rb_write(const uint8_t *data, size_t len) {
  len &= ~(size_t)3;  // keep 4-byte frame alignment!
  if (len > RING_SIZE - 4) {
    // Pathological single write: keep only its newest tail.
    size_t skip = len - (RING_SIZE - 4);
    data += skip;
    len -= skip;
    stat_dropped_bytes += (uint32_t)skip;
  }
  portENTER_CRITICAL(&rb_mux);
  size_t space = RING_SIZE - 1 - rb_available();
  if (len > space) {
    size_t drop = (len - space + 3) & ~(size_t)3;
    rb_tail = (rb_tail + drop) % RING_SIZE;
    stat_dropped_bytes += (uint32_t)drop;
    stat_overruns++;
  }
  size_t first = RING_SIZE - rb_head;
  if (first > len) first = len;
  memcpy(ring_buf + rb_head, data, first);
  if (len > first) memcpy(ring_buf, data + first, len - first);
  rb_head = (rb_head + len) % RING_SIZE;
  rb_watermark_locked();
  portEXIT_CRITICAL(&rb_mux);
  return len;
}
static size_t rb_read(uint8_t *out, size_t len) {
  portENTER_CRITICAL(&rb_mux);
  size_t avail = rb_available() & ~(size_t)3;
  if (len > avail) len = avail;
  if (len > 0) {
    size_t first = RING_SIZE - rb_tail;
    if (first > len) first = len;
    memcpy(out, ring_buf + rb_tail, first);
    if (len > first) memcpy(out + first, ring_buf, len - first);
    rb_tail = (rb_tail + len) % RING_SIZE;
  }
  rb_watermark_locked();
  portEXIT_CRITICAL(&rb_mux);
  return len;
}

// ---- decoded-content meters (filled by uart_task) ----
// Music: drms in the thousands, dzcr (per mille) ~40. Noise: dzcr
// in the hundreds. Lets us verify the ESP32-side decode remotely.
static volatile uint32_t stat_dec_rms = 0;
static volatile uint32_t stat_dec_zcr = 0;


// ---- data callback (A2DP source -> SBC) + peak meter ----
static volatile uint32_t stat_peak = 0;
static volatile uint32_t stat_cb_rms = 0;
static volatile uint32_t stat_cb_zcr = 0;
// Consumption instrumentation: requested length per callback
// (last/min/max), call count and total bytes requested. Deltas
// between [stat] lines give the true SBC consumption rate to
// compare against 44.1k stereo production (176400 B/s).
static volatile int32_t stat_cb_len_last = 0;
static volatile int32_t stat_cb_len_min = 0;
static volatile int32_t stat_cb_len_max = 0;
static volatile uint32_t stat_cb_count = 0;
static volatile uint32_t stat_cb_bytes = 0;
static int32_t a2dp_data_cb(uint8_t *data, int32_t len) {
  stat_cb_len_last = len;
  if (stat_cb_count == 0 || len < stat_cb_len_min) stat_cb_len_min = len;
  if (len > stat_cb_len_max) stat_cb_len_max = len;
  stat_cb_count++;
  stat_cb_bytes += (uint32_t)len;
  size_t got = rb_read(data, (size_t)len);
  if (got < (size_t)len) {
    memset(data + got, 0, (size_t)len - got);
    stat_underruns++;
  }
  if (got >= 4) {
    uint64_t sumsq = 0;
    uint32_t zc = 0;
    int16_t prev = 0;
    size_t nfr = got / 4;
    for (size_t f = 0; f < nfr; f++) {
      int16_t v = (int16_t)(data[f * 4] | (data[f * 4 + 1] << 8));
      sumsq += (uint32_t)((int32_t)v * v);
      if (f > 0 && ((prev < 0) != (v < 0))) zc++;
      prev = v;
    }
    stat_cb_rms = (uint32_t)sqrt((double)sumsq / (double)nfr);
    stat_cb_zcr = zc * 1000 / nfr;
  }
  // Peak |sample| actually handed to the Bluetooth stack. Lets us
  // verify remotely that real music (not zeros) leaves the ESP32.
  for (size_t i = 0; i + 1 < got; i += 2) {
    int16_t s = (int16_t)(data[i] | (data[i + 1] << 8));
    uint32_t a = (s < 0) ? (uint32_t)(-(int32_t)s) : (uint32_t)s;
    if (a > stat_peak) stat_peak = a;
  }
  return len;
}

// ---- Opus packet stats (decoder lives in the uart task below) ----
// (see stat_opus_frames / stat_opus_err declared near the top)

// ---- 48k -> 44.1k linear resampler (legacy SBC input rate) ----
// Same interpolation scheme as the host relay's rs_push. State is
// continuous across Opus frames; reset on BT reconnect.
static int16_t rs_prev_l = 0, rs_prev_r = 0;
static uint64_t rs_in_total = 0, rs_out_total = 0;
static void rs_reset() {
  rs_prev_l = rs_prev_r = 0;
  rs_in_total = 0;
  rs_out_total = 0;
}
static void resample_and_write(const int16_t *pcm, int ns) {
  static int16_t out[960 * 2];
  int outn = 0;
  for (int i = 0; i < ns; i++) {
    int16_t l = pcm[i * 2], r = pcm[i * 2 + 1];
    if (rs_in_total == 0) {
      rs_prev_l = l;
      rs_prev_r = r;
      rs_in_total = 1;
      continue;
    }
    for (;;) {
      uint64_t p_num = rs_out_total * 48000ULL;
      if (p_num >= rs_in_total * 44100ULL) break;
      uint64_t base = (rs_in_total - 1) * 44100ULL;
      double frac = (double)(p_num - base) / 44100.0;
      out[outn * 2] = (int16_t)(rs_prev_l + (int)((l - rs_prev_l) * frac));
      out[outn * 2 + 1] = (int16_t)(rs_prev_r + (int)((r - rs_prev_r) * frac));
      outn++;
      rs_out_total++;
      if (outn == 960) {
        rb_write((const uint8_t *)out, (size_t)outn * 4);
        outn = 0;
      }
    }
    rs_prev_l = l;
    rs_prev_r = r;
    rs_in_total++;
  }
  if (outn) rb_write((const uint8_t *)out, (size_t)outn * 4);
}

// ---- uart decoder task (wire format v3: Opus packets) ----
static volatile uint32_t stat_frames_ok = 0;
static volatile uint32_t stat_seq_gaps = 0;
static TaskHandle_t g_uart_task_handle = nullptr;
static const uint32_t UART_TASK_STACK_BYTES = 12288;

static void uart_task(void *param) {
  static uint8_t inb[1024];
  static uint8_t pkt[1275];        // one Opus packet (max 1275 B)
  static int16_t pcmout[960 * 2];  // one decoded 20 ms frame, 48 kHz stereo
  int state = 0;  // 0 hunt A5, 1 expect 5C(audio)/5B(volume)/5D(cfg),
                  // 2 seq, 3 len lo, 4 len hi, 5 payload, 6 volume byte,
                  // 7 speaker-MAC bytes + checksum
  size_t cfgpos = 0;
  size_t fpos = 0;
  size_t plen = 0;
  uint8_t last_seq = 0;
  bool have_seq = false;

  for (;;) {
    int avail = Serial.available();
    if (avail <= 0) {
      vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }
    size_t want = (size_t)avail;
    if (want > sizeof(inb)) want = sizeof(inb);
    size_t n = Serial.readBytes(inb, want);
    for (size_t i = 0; i < n; i++) {
      uint8_t b = inb[i];
      switch (state) {
        case 0:
          if (b == 0xA5) state = 1;
          break;
        case 1:
          if (b == 0x5C) {
            state = 2;
          } else if (b == 0x5B) {
            state = 6;  // volume frame: one byte follows
          } else if (b == FRAME_TYPE_CFG) {
            cfgpos = 0;  // speaker config: six address bytes follow
            state = 7;
          } else if (b == 0xA5) {
            state = 1;
          } else {
            state = 0;
          }
          break;
        case 6: {
          uint8_t v = b;
          if (v > 127) v = 127;
          g_speaker_vol = v;
          g_vol_frame_received = true;
          Serial.printf("[vol] AirPlay volume %u/127\n", (unsigned)v);
          state = 0;
          break;
        }
        case 7:
          if (cfgpos < 6) {
            g_cfg_mac[cfgpos++] = b;
          } else {
            // checksum byte: XOR of the six address bytes
            uint8_t x = 0;
            for (int i = 0; i < 6; i++) x ^= g_cfg_mac[i];
            if (x == b) {
              g_cfg_pending = true;  // applied in loop(): NVS, ACK, restart
            } else {
              Serial.println("[cfg] err bad checksum, ignored");
            }
            state = 0;
          }
          break;
        case 2:
          if (have_seq && b != (uint8_t)(last_seq + 1)) stat_seq_gaps++;
          last_seq = b;
          have_seq = true;
          plen = 0;
          state = 3;
          break;
        case 3:
          plen = b;
          state = 4;
          break;
        case 4:
          plen |= ((size_t)b << 8);
          if (plen == 0 || plen > sizeof(pkt)) {
            // corrupt length: drop the packet and resync
            stat_opus_err++;
            state = 0;
            break;
          }
          fpos = 0;
          state = 5;
          break;
        case 5:
          pkt[fpos++] = b;
          if (fpos == plen) {
            if (g_opus_dec) {
              int ns = opus_decode(g_opus_dec, pkt, (int)plen, pcmout, 960, 0);
              if (ns <= 0 || ns > 960) {
                stat_opus_err++;
              } else {
                // decoded-content meters
                uint64_t sumsq = 0;
                uint32_t zc = 0;
                int16_t prev_l = 0;
                for (int j = 0; j < ns; j++) {
                  int16_t l = pcmout[j * 2];
                  sumsq += (uint32_t)((int32_t)l * l);
                  if (j > 0 && ((prev_l < 0) != (l < 0))) zc++;
                  prev_l = l;
                }
                stat_dec_rms = (uint32_t)sqrt((double)sumsq / (double)ns);
                stat_dec_zcr = zc * 1000 / (uint32_t)ns;
                resample_and_write(pcmout, ns);
                stat_frames_ok++;
                stat_opus_frames++;
              }
            }
            state = 0;
          }
          break;
      }
    }
  }
}

// ---- BT plumbing ----
void on_conn(esp_a2d_connection_state_t state, void *obj) {
  bt_conn_state = state;
  bt_connected = (state == ESP_A2D_CONNECTION_STATE_CONNECTED);
  if (bt_connected) {
    rb_reset();
    rs_reset();
    a2dp_source.set_auto_reconnect(g_speaker_addr, 1000);
    // The loop sender re-applies the last AirPlay volume once the
    // AVRCP session is up. If no volume frame has arrived this
    // boot, fall back to DEFAULT_VOL so the amp is never left at
    // a stale absolute volume from before the reset.
    if (!g_vol_frame_received) g_speaker_vol = DEFAULT_VOL;
    g_conn_ms = millis();
    g_sent_vol = -1;
  }
  Serial.printf("[bt] connection state = %d\n", (int)state);
}

void on_audio(esp_a2d_audio_state_t state, void *obj) {
  Serial.printf("[bt] audio state = %d (negotiated sbc rate=%d bitpool=%d-%d)\n",
                (int)state, (int)NEG_SAMPLE_RATE, (int)NEG_MIN_BITPOOL,
                (int)NEG_MAX_BITPOOL);
}

static void bt_supervisor() {
  if (!g_speaker_configured) return;  // idle until configured over the UART
  uint32_t now = millis();
  if (now - bt_start_ms < 15000) return;
  if (bt_conn_state != ESP_A2D_CONNECTION_STATE_DISCONNECTED) return;
  if (now - bt_last_attempt_ms < 15000) return;
  bt_last_attempt_ms = now;
  bt_attempt_count++;
  Serial.printf("[bt] supervisor retry #%u\n", (unsigned)bt_attempt_count);
  a2dp_source.connect_to(g_speaker_addr);
}

void setup() {
  Serial.setRxBufferSize(8192);
  Serial.begin(921600);
  Serial.setTimeout(5);
  delay(500);
  Serial.println("=== esp32-uart-a2dp-bridge (Opus in, legacy SBC out, core 2.0.17) ===");
  Serial.printf("[boot] reset reason=%d freeHeap=%u\n",
                (int)esp_reset_reason(), (unsigned)ESP.getFreeHeap());

  // Speaker address: NVS first, compile-time SPEAKER_ADDR second.
  if (nvs_load_speaker(g_speaker_addr)) {
    g_speaker_configured = true;
    g_speaker_src = "nvs";
  } else if (!mac_is_zero(SPEAKER_ADDR)) {
    memcpy(g_speaker_addr, SPEAKER_ADDR, 6);
    g_speaker_configured = true;
    g_speaker_src = "compile-time";
  }
  if (g_speaker_configured) {
    char ms[18];
    mac_to_str(g_speaker_addr, ms);
    Serial.printf("[cfg] speaker=%s source=%s\n", ms, g_speaker_src);
  } else {
    Serial.println("[cfg] speaker MAC unset: idle until configured");
    Serial.println("[cfg]   from host: uartrelay --set-speaker AA:BB:CC:DD:EE:FF /dev/ttyUSB0");
  }

  // Bluetooth FIRST on a clean heap: this order is what makes the link
  // reliable on this board. With no address there is nothing to connect
  // to, so the stack is not started at all and the device just listens.
  if (g_speaker_configured) {
    a2dp_source.set_local_name("A2DP-Bridge");
    a2dp_source.set_on_connection_state_changed(on_conn);
    a2dp_source.set_on_audio_state_changed(on_audio);
    a2dp_source.set_auto_reconnect(g_speaker_addr, 1000);
    a2dp_source.set_pin_code("0000", ESP_BT_PIN_TYPE_FIXED);
    a2dp_source.set_ssp_enabled(true);
    a2dp_source.set_volume_control(&no_volume_control);
    // Legacy internal SBC encoder (44.1 kHz): no add_encoder() call, the
    // data callback feeds the stack directly.
    Serial.println("[bt] legacy SBC encoder (44.1k)");
    a2dp_source.start_raw(a2dp_data_cb);
    bt_start_ms = millis();
    Serial.println("[bt] started, waiting for connection...");

    uint32_t tw = millis();
    while (!bt_connected && millis() - tw < 35000) delay(250);
    Serial.printf("[bt] %s after %lu ms, freeHeap=%u\n",
                  bt_connected ? "connected" : "not connected yet, continuing",
                  (unsigned long)(millis() - tw),
                  (unsigned)ESP.getFreeHeap());
  } else {
    Serial.println("[bt] not started (speaker MAC unset)");
  }

  // Opus decoder after BT has settled (heap is at its steady level now).
  // Preset the pseudostack scratch FIRST (see OPUS SCRATCH above).
  {
    scratch_ptr = global_stack = opus_scratch;
    int err = 0;
    g_opus_dec = opus_decoder_create(48000, 2, &err);
    Serial.printf("[opus] decoder %s (err=%d) freeHeap=%u largestBlock=%u scratch=%u\n",
                  g_opus_dec ? "created" : "FAILED",
                  err, (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                  (unsigned)sizeof(opus_scratch));
  }

  BaseType_t task_ok = xTaskCreatePinnedToCore(
      uart_task, "uart", UART_TASK_STACK_BYTES, NULL, 1,
      &g_uart_task_handle, 1);
  Serial.printf("[uart] decoder task %s stack=%u freeHeap=%u largestBlock=%u\n",
                task_ok == pdPASS ? "started" : "FAILED",
                (unsigned)UART_TASK_STACK_BYTES,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

void loop() {
  // Speaker MAC command (A5 5D + 6 bytes) latched by the uart task:
  // persist it, acknowledge on the same serial line, then restart so the
  // whole Bluetooth setup runs against the new address. All-zero clears
  // the NVS entry, which falls the device back to the compile-time value.
  if (g_cfg_pending) {
    g_cfg_pending = false;
    uint8_t mac[6];
    memcpy(mac, g_cfg_mac, sizeof(mac));
    bool nonzero = !mac_is_zero(mac);
    bool ok = nonzero ? nvs_save_speaker(mac) : nvs_clear_speaker();
    if (ok) {
      if (nonzero) {
        char ms[18];
        mac_to_str(mac, ms);
        Serial.printf("[cfg] ok speaker=%s source=nvs restarting\n", ms);
      } else {
        Serial.println("[cfg] ok speaker=cleared restarting");
      }
      Serial.flush();
      delay(50);
      ESP.restart();
    } else {
      Serial.println("[cfg] err nvs write failed");
      Serial.flush();
    }
  }
  bt_supervisor();
  if (bt_connected && g_speaker_vol >= 0 &&
      g_speaker_vol != g_sent_vol &&
      millis() - g_conn_ms >= 3000 &&
      millis() - g_last_vol_send_ms >= 200) {
    uint8_t v = (uint8_t)g_speaker_vol;
    send_speaker_volume(v);
    g_sent_vol = v;
    g_last_vol_send_ms = millis();
  }
  delay(100);
  static uint32_t last = 0;
  if (millis() - last > 10000) {
    last = millis();
    uint32_t peak = stat_peak;
    stat_peak = 0;
    size_t ring_min = stat_ring_min, ring_max = stat_ring_max;
    stat_ring_min = RING_SIZE;
    stat_ring_max = 0;
    UBaseType_t stack_free = g_uart_task_handle
        ? uxTaskGetStackHighWaterMark(g_uart_task_handle) : 0;
    Serial.printf("[stat] bt=%s ring=%u/%u rmin=%u rmax=%u frames=%lu gaps=%lu ur=%lu or=%lu drop=%lu "
                  "peak=%u drms=%u dzcr=%u cbrms=%u cbzcr=%u heap=%u stackfree=%u att=%u vol=%d up=%lus "
                  "opus=%lu oerr=%lu sbc=%dhz/%d-%dbp "
                  "cblen=%ld(%ld-%ld) cbn=%lu cbtot=%lu\n",
                  !g_speaker_configured ? "unset"
                                       : (bt_connected ? "connected" : "searching"),
                  (unsigned)rb_available(), (unsigned)RING_SIZE,
                  (unsigned)ring_min, (unsigned)ring_max,
                  (unsigned long)stat_frames_ok,
                  (unsigned long)stat_seq_gaps,
                  (unsigned long)stat_underruns,
                  (unsigned long)stat_overruns,
                  (unsigned long)stat_dropped_bytes,
                  (unsigned)peak,
                  (unsigned)stat_dec_rms, (unsigned)stat_dec_zcr,
                  (unsigned)stat_cb_rms, (unsigned)stat_cb_zcr,
                  (unsigned)ESP.getFreeHeap(), (unsigned)stack_free,
                  (unsigned)bt_attempt_count,
                  (int)g_speaker_vol,
                  (unsigned long)(millis() / 1000),
                  (unsigned long)stat_opus_frames,
                  (unsigned long)stat_opus_err,
                  (int)NEG_SAMPLE_RATE,
                  (int)NEG_MIN_BITPOOL,
                  (int)NEG_MAX_BITPOOL,
                  (long)stat_cb_len_last,
                  (long)stat_cb_len_min,
                  (long)stat_cb_len_max,
                  (unsigned long)stat_cb_count,
                  (unsigned long)stat_cb_bytes);
  }
}
