// =============================================================================
// 1_bt_player_nodemcu — STEP 1 board: NodeMCU-32S = Bluetooth player only
//
//   Wi-Fi ESP32 (step 2) --UART 921600 + RTS/CTS--> THIS BOARD
//   -> Helix MP3 decode -> A2DP to BT-888; BT-888 buttons -> back over UART
//
// Memory plan (no PSRAM, ~200 KB usable DRAM):
//   * Wi-Fi / lwIP are never linked: ~17 KB less static RAM than single-board
//     v2, and the 2.4 GHz radio is 100% Bluetooth (no coexistence gaps).
//   * Bluetooth starts FIRST, while the heap is unfragmented (~105 KB).
//   * Fixed blocks after that: Helix ~24 KB, PCM 2 x 4.6 KB, 2 KB decode
//     window, 4 KB UART driver buffer, 3 KB link-task stack.
//   * The MP3 ring then takes everything above a 16 KB safety reserve
//     (8..64 KB, typically ~40-50 KB = 2-2.5 s at 160 kbps).
//   * No malloc/free after setup(): zero fragmentation while playing.
//   * loopTask stack trimmed 8 -> 6 KB; stack high-water marks are logged.
//
// Test it alone (before the Wi-Fi board exists), Serial Monitor 115200:
//   t = 2 s test tone to BT-888    m = memory report    ? = help
//   Speaker buttons are logged as [KEY] lines.
// Core: Arduino-ESP32 2.0.17 — Libs: ESP32-A2DP 1.8.12, arduino-libhelix 0.9.4
// =============================================================================

#include <Arduino.h>
#include <atomic>
#include <math.h>

#include "BluetoothA2DPSource.h"
#include "MP3DecoderHelix.h"   // only the libhelix C API is used

#include "esp_bt.h"
#include "esp_a2dp_api.h"
#include "esp_heap_caps.h"
#include "driver/uart.h"

#include "link_proto.h"

// ----------------------------------------------------------------------------
// Tunables
// ----------------------------------------------------------------------------
static const char*   BT_SPEAKER_NAME = "BT-888";
static uint8_t       BT_SPEAKER_MAC[6] = {0x41, 0x42, 0x59, 0x20, 0x5F, 0x36};

static const uart_port_t LINK_UART = UART_NUM_2;
static const int     PIN_TX = 17, PIN_RX = 16, PIN_RTS = 18;
static const int     UART_RX_BUF = 4096;        // driver buffer; RTS drops when full

static const size_t  HEAP_RESERVE     = 16 * 1024;  // BT only: no TCP bursts any more
static const size_t  RING_MIN         = 8 * 1024;
static const size_t  RING_MAX         = 64 * 1024;
static const int     START_FILL_PCT   = 60;
static const int     REBUF_FILL_PCT   = 50;
static const size_t  LIN_SIZE         = 2048;
static const int     PCM_SLOTS        = 2;
static const int     PCM_SLOT_SAMPLES = 1152 * 2;
static const uint32_t HELLO_EVERY_MS  = 2000;       // while waiting for the S3
static const uint32_t KEY_DEBOUNCE_MS = 400;

SET_LOOP_TASK_STACK_SIZE(6 * 1024);
static const uint32_t LINK_TASK_STACK = 3072;

// ----------------------------------------------------------------------------
// Shared state
// ----------------------------------------------------------------------------
enum PlayState : uint8_t { ST_IDLE, ST_BUFFERING, ST_PLAYING };

static BluetoothA2DPSource a2dp;

static std::atomic<bool>     g_paused{false};
static std::atomic<uint8_t>  g_state{ST_IDLE};
static std::atomic<bool>     g_discard{true};       // drop DATA until LT_START
static std::atomic<uint16_t> g_kbps{160};
static char                  g_name[48] = "(waiting for S3)";
static std::atomic<char>     g_keyToSend{0};

static uint8_t*              g_ring = nullptr;
static size_t                g_ringSize = 0;
static std::atomic<uint32_t> g_wr{0}, g_rd{0};      // [0, 2*size)

static std::atomic<bool>     g_flushReq{false};
static std::atomic<bool>     g_flushAck{false};

struct PcmSlot {
  int16_t* buf;
  volatile uint16_t bytes;
  std::atomic<bool> full;
};
static PcmSlot               g_pcm[PCM_SLOTS];
static int                   g_pcmW = 0;
static int                   g_pcmR = 0;
static uint16_t              g_pcmOff = 0;

static uint8_t*              g_lin = nullptr;
static size_t                g_linLen = 0;
static HMP3Decoder           g_mp3 = nullptr;
static TaskHandle_t          g_loopTask = nullptr;
static TaskHandle_t          g_linkTask = nullptr;

static std::atomic<uint32_t> g_cbs{0};
static std::atomic<uint32_t> g_lastCbMs{0};
static std::atomic<uint32_t> g_underrunEvents{0};
static std::atomic<uint32_t> g_underrunCbs{0};
static bool                  g_inUnderrun = false;
static uint32_t              g_decoded = 0, g_decErrors = 0, g_rebuffers = 0;
static std::atomic<uint32_t> g_rxBytes{0};
static uint32_t              g_lastSampleRate = 0;
static bool                  g_rebuffering = false;

static std::atomic<uint32_t> g_beepSamples{0};
static uint32_t              g_beepPhase = 0;
static int16_t               g_sine[64];

static LinkParser            g_parser;

// ----------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------
static inline uint32_t ringUsed() {
  uint32_t w = g_wr.load(std::memory_order_acquire), r = g_rd.load(std::memory_order_acquire);
  return w >= r ? w - r : w + 2 * g_ringSize - r;
}
static inline uint32_t ringFree() { return g_ringSize - ringUsed(); }
static inline uint32_t ringAdv(uint32_t p, uint32_t n) { p += n; return p >= 2 * g_ringSize ? p - 2 * g_ringSize : p; }

static void memLine(const char* tag) {
  Serial.printf("[MEM] %-20s free8bit=%6u  largest=%6u  minEver=%6u\n", tag,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
}
static void beep(uint32_t ms) { g_beepSamples.store(44100 * ms / 1000); }

// ----------------------------------------------------------------------------
// A2DP data callback (Bluedroid media task, core 0) — same as v2
// ----------------------------------------------------------------------------
static int32_t a2dpData(uint8_t* data, int32_t len) {
  g_cbs.fetch_add(1, std::memory_order_relaxed);
  g_lastCbMs.store(millis(), std::memory_order_relaxed);

  int32_t done = 0;
  if (g_state.load() == ST_PLAYING && !g_paused.load()) {
    while (done < len) {
      PcmSlot& s = g_pcm[g_pcmR];
      if (!s.full.load(std::memory_order_acquire)) {
        g_underrunCbs.fetch_add(1, std::memory_order_relaxed);
        if (!g_inUnderrun) { g_inUnderrun = true; g_underrunEvents.fetch_add(1); }
        break;
      }
      g_inUnderrun = false;
      uint32_t n = s.bytes - g_pcmOff;
      if (n > (uint32_t)(len - done)) n = len - done;
      memcpy(data + done, (uint8_t*)s.buf + g_pcmOff, n);
      done += n;
      g_pcmOff += n;
      if (g_pcmOff >= s.bytes) {
        g_pcmOff = 0;
        s.full.store(false, std::memory_order_release);
        g_pcmR = (g_pcmR + 1) % PCM_SLOTS;
        if (g_loopTask) xTaskNotifyGive(g_loopTask);   // wake decoder now
      }
    }
  } else {
    g_inUnderrun = false;
  }
  if (done < len) memset(data + done, 0, len - done);

  // Mix confirmation beep (880 Hz) on top
  uint32_t bs = g_beepSamples.load(std::memory_order_relaxed);
  if (bs) {
    int16_t* p = (int16_t*)data;
    int frames = len / 4;
    for (int i = 0; i < frames && bs; i++, bs--) {
      g_beepPhase += (880u * 64u * 65536u) / 44100u;
      int32_t v = g_sine[(g_beepPhase >> 16) & 63];
      int32_t l = p[2 * i] / 2 + v, r = p[2 * i + 1] / 2 + v;
      p[2 * i]     = (int16_t)constrain(l, -32768, 32767);
      p[2 * i + 1] = (int16_t)constrain(r, -32768, 32767);
    }
    g_beepSamples.store(bs, std::memory_order_relaxed);
  }
  return len;
}

// ----------------------------------------------------------------------------
// AVRCP keys: act locally at once (silence + discard), tell the S3
// ----------------------------------------------------------------------------
static void avrcKey(uint8_t key, bool isReleased) {
  static uint32_t lastMs[4] = {0};
  int ki = key == 0x4B ? 0 : key == 0x4C ? 1 : key == 0x44 ? 2 : key == 0x46 ? 3 : -1;
  if (ki < 0) return;
  uint32_t now = millis();
  if (now - lastMs[ki] < KEY_DEBOUNCE_MS) return;
  lastMs[ki] = now;

  char k = 0;
  switch (key) {
    case 0x4B: k = 'N'; g_paused = false; break;
    case 0x4C: k = 'P'; g_paused = false; break;
    case 0x46: k = 'S'; g_paused = true; break;
    case 0x44: g_paused = !g_paused.load(); k = g_paused ? 'S' : 'R'; break;
  }
  // Old audio stops instantly: everything until the S3's LT_START is dropped
  g_discard = true;
  g_state = ST_IDLE;
  g_keyToSend = k;
  Serial.printf("[KEY] 0x%02X %s -> '%c'\n", key, isReleased ? "rel" : "press", k);
  beep(120);
  if (g_linkTask) xTaskNotifyGive(g_linkTask);
}

// ----------------------------------------------------------------------------
// Link task (core 1): UART -> parser -> ring. Reads only as much as the ring
// can take, so when the ring is full the UART driver buffer fills and the
// hardware RTS line tells the S3 to pause. Nothing is ever dropped.
// ----------------------------------------------------------------------------
static void flushPipeline() {
  g_flushAck = false;
  g_flushReq = true;
  if (g_loopTask) xTaskNotifyGive(g_loopTask);
  uint32_t t0 = millis();
  while (!g_flushAck.load() && millis() - t0 < 500) vTaskDelay(pdMS_TO_TICKS(2));
  g_wr.store(0); g_rd.store(0);
  g_flushReq = false;
}

static void linkSend(uint8_t type, const uint8_t* p, uint16_t len) {
  uint8_t hdr[5];
  link_build_header(hdr, type, len);
  uint8_t s = link_sum(type, len, p);
  uart_write_bytes(LINK_UART, (const char*)hdr, 5);
  if (len) uart_write_bytes(LINK_UART, (const char*)p, len);
  uart_write_bytes(LINK_UART, (const char*)&s, 1);
}

static void onData(const uint8_t* p, size_t n) {
  if (g_discard.load()) return;
  uint32_t w = g_wr.load(std::memory_order_relaxed);
  size_t off = w % g_ringSize;
  size_t first = min(n, g_ringSize - off);
  memcpy(g_ring + off, p, first);
  if (n > first) memcpy(g_ring, p + first, n - first);
  g_wr.store(ringAdv(w, n), std::memory_order_release);
  g_rxBytes.fetch_add(n, std::memory_order_relaxed);
}

static bool g_everStarted = false;

static void onFrame(uint8_t type, const uint8_t* p, uint16_t len) {
  if (type == LT_START) {
    g_kbps = len >= 2 ? (uint16_t)(p[0] | (p[1] << 8)) : 160;
    size_t nl = len > 2 ? min<size_t>(len - 2, sizeof(g_name) - 1) : 0;
    memcpy(g_name, p + 2, nl); g_name[nl] = 0;
    // Runs inside linkTask: flush now, so DATA bytes that follow this frame
    // in the same UART read already go into the fresh ring.
    g_state = ST_IDLE;
    flushPipeline();
    g_discard = false;
    g_state = g_paused ? ST_IDLE : ST_BUFFERING;
    g_everStarted = true;
    Serial.printf("[LINK] START: %s (%u kbps)\n", g_name, (unsigned)g_kbps.load());
    beep(80);
  } else if (type == LT_IDLE) {
    g_discard = true;
    g_state = ST_IDLE;
  }
}

static void linkTask(void*) {
  static uint8_t buf[1100];
  uint32_t lastHello = 0, lastFrameMs = 0;

  while (g_ringSize == 0) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));

  for (;;) {
    char k = g_keyToSend.exchange(0);
    if (k) {
      g_state = ST_IDLE;
      flushPipeline();
      linkSend(LT_KEY, (const uint8_t*)&k, 1);
    }

    uint32_t now = millis();
    if (!g_paused && (!g_everStarted || (g_discard && now - lastFrameMs > 3000)) && now - lastHello > HELLO_EVERY_MS) {
      lastHello = now;
      linkSend(LT_HELLO, nullptr, 0);
    }

    // Only read what fits (DATA payload bytes <= bytes read). When discarding,
    // read freely so a station change is never stuck behind back-pressure.
    size_t want = g_discard.load() ? sizeof(buf) : min<size_t>(sizeof(buf), ringFree());
    if (want < 64) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5)); continue; }
    int n = uart_read_bytes(LINK_UART, buf, want, pdMS_TO_TICKS(10));
    if (n <= 0) continue;
    lastFrameMs = now;

    g_parser.feed(buf, n, onData, onFrame);
  }
}

// ----------------------------------------------------------------------------
// Decoder (runs in loop(), core 1) — same as v2
// ----------------------------------------------------------------------------
static void ringReadInto(uint8_t* dst, size_t n) {
  uint32_t r = g_rd.load(std::memory_order_relaxed);
  size_t off = r % g_ringSize;
  size_t first = min(n, g_ringSize - off);
  memcpy(dst, g_ring + off, first);
  if (n > first) memcpy(dst + first, g_ring, n - first);
  g_rd.store(ringAdv(r, n), std::memory_order_release);
}

static void resetDecoderSide() {
  g_linLen = 0;
  g_rebuffering = false;
  for (int i = 0; i < PCM_SLOTS; i++) g_pcm[i].full.store(false);
  g_pcmW = 0;
  g_pcmR = 0; g_pcmOff = 0;   // callback outputs silence while not PLAYING
}

// Returns true if it produced a PCM frame.
static bool decodeOne() {
  // Top up the linear window from the ring
  if (g_linLen < LIN_SIZE) {
    size_t take = min<size_t>(LIN_SIZE - g_linLen, ringUsed());
    if (take) { ringReadInto(g_lin + g_linLen, take); g_linLen += take; }
  }
  if (g_linLen < 4) return false;

  int sync = MP3FindSyncWord(g_lin, g_linLen);
  if (sync < 0) {                       // no sync: keep last 3 bytes
    memmove(g_lin, g_lin + g_linLen - 3, 3); g_linLen = 3;
    return false;
  }
  if (sync > 0) { memmove(g_lin, g_lin + sync, g_linLen - sync); g_linLen -= sync; }

  PcmSlot& slot = g_pcm[g_pcmW];
  unsigned char* p = g_lin;
  int left = (int)g_linLen;
  int err = MP3Decode(g_mp3, &p, &left, slot.buf, 0);

  if (err == ERR_MP3_INDATA_UNDERFLOW) {
    if (g_linLen >= LIN_SIZE) {          // window full but still underflow: junk
      memmove(g_lin, g_lin + 1, g_linLen - 1); g_linLen--; g_decErrors++;
    }
    return false;                         // wait for more bytes
  }
  size_t consumed = g_linLen - left;
  if (err == ERR_MP3_MAINDATA_UNDERFLOW) { // normal right after (re)connect
    memmove(g_lin, g_lin + consumed, left); g_linLen = left;
    return false;
  }
  if (err != ERR_MP3_NONE) {
    g_decErrors++;
    size_t skip = consumed ? consumed : 1;
    memmove(g_lin, g_lin + skip, g_linLen - skip); g_linLen -= skip;
    return false;
  }
  memmove(g_lin, g_lin + consumed, left); g_linLen = left;

  MP3FrameInfo fi;
  MP3GetLastFrameInfo(g_mp3, &fi);
  if (fi.samprate != (int)g_lastSampleRate) {
    g_lastSampleRate = fi.samprate;
    Serial.printf("[DEC] %d Hz, %d ch, %d kbps%s\n", fi.samprate, fi.nChans, fi.bitrate / 1000,
                  fi.samprate != 44100 ? "  !! not 44.1 kHz: will play at wrong pitch" : "");
  }
  int samples = fi.outputSamps;          // total int16 values
  if (fi.nChans == 1) {                  // expand mono -> stereo in place
    for (int i = samples - 1; i >= 0; i--) { slot.buf[2 * i] = slot.buf[2 * i + 1] = slot.buf[i]; }
    samples *= 2;
  }
  if (samples <= 0 || samples > PCM_SLOT_SAMPLES) return false;
  slot.bytes = samples * 2;
  slot.full.store(true, std::memory_order_release);
  g_pcmW = (g_pcmW + 1) % PCM_SLOTS;
  g_decoded++;
  return true;
}

static void decoderStep() {
  if (g_flushReq.load()) {
    if (!g_flushAck.load()) { resetDecoderSide(); g_flushAck = true; }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
    return;
  }

  uint8_t st = g_state.load();
  uint32_t used = ringUsed();

  if (st == ST_BUFFERING) {
    int pct = g_rebuffering ? REBUF_FILL_PCT : START_FILL_PCT;
    // Pre-decode into the PCM slots while waiting, so playback starts full
    if (used >= g_ringSize * pct / 100) {
      // (callback is not consuming while BUFFERING, so its read index
      //  already points at the oldest slot)
      for (int tries = 0; tries < 16 && !g_pcm[g_pcmW].full.load(); tries++) decodeOne();
      g_rebuffering = false;
      g_state = ST_PLAYING;
      Serial.printf("[PLAY] started with %u ms buffered\n",
                    (unsigned)(used * 8 / max<uint16_t>(g_kbps.load(), 32)));
    } else {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
    }
    return;
  }

  if (st == ST_PLAYING) {
    if (!g_pcm[g_pcmW].full.load()) {
      for (int tries = 0; tries < 4; tries++) if (decodeOne()) return;
      // Couldn't decode: out of compressed data?
      bool pcmEmpty = true;
      for (int i = 0; i < PCM_SLOTS; i++) if (g_pcm[i].full.load()) pcmEmpty = false;
      if (pcmEmpty && ringUsed() < 1024) {
        g_rebuffers++;
        g_rebuffering = true;
        g_state = ST_BUFFERING;
        Serial.println("[PLAY] buffer empty -> rebuffering");
        return;
      }
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));   // woken by callback on slot free
    return;
  }

  ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
}


// ----------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== node_player (radio bridge, Bluetooth only) ===");
  for (int i = 0; i < 64; i++) g_sine[i] = (int16_t)(6000 * sinf(2 * PI * i / 64));
  g_loopTask = xTaskGetCurrentTaskHandle();
  memLine("boot");

  // ---- Bluetooth (same settings that were proven on this board) ----
  a2dp.set_local_name("ESP32-Radio");
  a2dp.set_ssp_enabled(true);
  a2dp.set_pin_code("0000", ESP_BT_PIN_TYPE_FIXED);
  a2dp.set_auto_reconnect(BT_SPEAKER_MAC, 5);
  a2dp.set_avrc_passthru_command_callback(avrcKey);
  a2dp.set_data_callback(a2dpData);
  a2dp.start(BT_SPEAKER_NAME);
  esp_bredr_tx_power_set(ESP_PWR_LVL_N3, ESP_PWR_LVL_P3);
  memLine("after bluetooth");

  Serial.print("[BT] waiting for BT-888 media");
  uint32_t t0 = millis();
  while (g_cbs.load() == 0) {
    delay(250);
    if (millis() - t0 > 5000) { Serial.print("."); t0 = millis(); }
  }
  Serial.println(" started");
  beep(150);
  delay(300);
  memLine("after bt audio (SBC)");

  // ---- UART link (RTS flow control towards the S3) ----
  uart_config_t c = {};
  c.baud_rate = LINK_BAUD;
  c.data_bits = UART_DATA_8_BITS;
  c.parity = UART_PARITY_DISABLE;
  c.stop_bits = UART_STOP_BITS_1;
  c.flow_ctrl = UART_HW_FLOWCTRL_RTS;
  c.rx_flow_ctrl_thresh = 100;          // RTS goes "stop" at 100/128 bytes in FIFO
  c.source_clk = UART_SCLK_APB;
  ESP_ERROR_CHECK(uart_driver_install(LINK_UART, UART_RX_BUF, 0, 0, nullptr, 0));
  ESP_ERROR_CHECK(uart_param_config(LINK_UART, &c));
  ESP_ERROR_CHECK(uart_set_pin(LINK_UART, PIN_TX, PIN_RX, PIN_RTS, UART_PIN_NO_CHANGE));
  gpio_pullup_en((gpio_num_t)PIN_RX);   // idle-high when the Wi-Fi board is absent: no junk bytes
  memLine("after uart");

  // ---- Helix + PCM + linear window ----
  g_mp3 = MP3InitDecoder();
  g_lin = (uint8_t*)heap_caps_malloc(LIN_SIZE, MALLOC_CAP_8BIT);
  for (int i = 0; i < PCM_SLOTS; i++) {
    g_pcm[i].buf = (int16_t*)heap_caps_malloc(PCM_SLOT_SAMPLES * 2, MALLOC_CAP_8BIT);
    g_pcm[i].full = false;
  }
  if (!g_mp3 || !g_lin || !g_pcm[PCM_SLOTS - 1].buf) {
    Serial.println("[FATAL] out of RAM for decoder"); memLine("fatal"); for (;;) delay(1000);
  }
  memLine("after helix + slots");

  xTaskCreatePinnedToCore(linkTask, "link", LINK_TASK_STACK, nullptr, 3, &g_linkTask, 1);
  delay(20);

  size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  size_t want = freeNow > HEAP_RESERVE ? freeNow - HEAP_RESERVE : 0;
  want = min(want, largest - 256);
  want = constrain(want, RING_MIN, RING_MAX) & ~0x3FFu;
  g_ring = (uint8_t*)heap_caps_malloc(want, MALLOC_CAP_8BIT);
  if (!g_ring) { want = RING_MIN; g_ring = (uint8_t*)heap_caps_malloc(want, MALLOC_CAP_8BIT); }
  if (!g_ring) { Serial.println("[FATAL] no RAM for ring"); for (;;) delay(1000); }
  g_ringSize = want;
  Serial.printf("[BUF] MP3 ring = %u B (~%u ms @128k, ~%u ms @160k, ~%u ms @256k)\n",
                (unsigned)g_ringSize, (unsigned)(g_ringSize * 8 / 128),
                (unsigned)(g_ringSize * 8 / 160), (unsigned)(g_ringSize * 8 / 256));
  memLine("after ring");

  vTaskPrioritySet(nullptr, 2);
  xTaskNotifyGive(g_linkTask);
}

static void serialCommands() {
  while (Serial.available()) {
    switch (Serial.read()) {
      case 't': Serial.println("[TEST] 2 s tone -> BT-888"); beep(2000); break;
      case 'm':
        memLine("now");
        Serial.printf("[MEM] ring %u B | stack free: link %u loop %u | BT %s\n", (unsigned)g_ringSize,
                      g_linkTask ? (unsigned)uxTaskGetStackHighWaterMark(g_linkTask) : 0,
                      (unsigned)uxTaskGetStackHighWaterMark(nullptr), a2dp.is_connected() ? "connected" : "DISCONNECTED");
        break;
      case '?': Serial.println("[HELP] t=test tone  m=memory/stack report"); break;
    }
  }
}

void loop() {
  decoderStep();
  serialCommands();

  static uint32_t lastLog = 0, lastCbs = 0, lastRx = 0, lastUnd = 0, lastReb = 0, lastKick = 0;
  uint32_t now = millis();

  if (a2dp.is_connected() && g_cbs.load() > 0 && now - g_lastCbMs.load() > 2000 && now - lastKick > 5000) {
    lastKick = now;
    Serial.printf("[BT] callbacks stalled %u ms (heap %u) -> media START\n",
                  (unsigned)(now - g_lastCbMs.load()), (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
  }

  if (now - lastLog >= 5000) {
    float dt = (now - lastLog) / 1000.0f;
    uint32_t cbs = g_cbs.load(), rx = g_rxBytes.load(), und = g_underrunEvents.load();
    uint32_t used = ringUsed();
    uint16_t kb = max<uint16_t>(g_kbps.load(), 32);
    const char* sn = g_state == ST_PLAYING ? "play" : g_state == ST_BUFFERING ? "buff" : "idle";
    Serial.printf("[%5.1fs] %-14s %s%s%s | buf %3u%% %4ums | in %3.0fkbps | dec=%u und+%u reb+%u err=%u | "
                  "link bad=%u | heap %u min %u | cb/s %.0f | stk link %u loop %u\n",
                  now / 1000.0f, g_name, sn, g_paused ? "(P)" : "", g_discard ? "(D)" : "",
                  (unsigned)(g_ringSize ? used * 100 / g_ringSize : 0), (unsigned)(used * 8 / kb),
                  (rx - lastRx) * 8 / 1000.0f / dt,
                  (unsigned)g_decoded, (unsigned)(und - lastUnd), (unsigned)(g_rebuffers - lastReb),
                  (unsigned)g_decErrors, (unsigned)g_parser.badFrames,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
                  (cbs - lastCbs) / dt,
                  g_linkTask ? (unsigned)uxTaskGetStackHighWaterMark(g_linkTask) : 0,
                  (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    lastLog = now; lastCbs = cbs; lastRx = rx; lastUnd = und; lastReb = g_rebuffers;
  }
}
