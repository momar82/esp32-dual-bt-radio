// =============================================================================
// 2_wifi_fetcher_esp32 — STEP 2 board: any classic ESP32 = Wi-Fi only
// (ESP32-WROOM-32 DevKit is ideal: its Bluetooth is never used here)
//
//   Internet radio (HTTP/HTTPS MP3) -> RAM ring (~5 s, or ~50 s with PSRAM)
//   -> framed UART 921600 with CTS flow control -> NodeMCU Bluetooth player
//
// Memory plan:
//   * Bluetooth is never linked, so Arduino releases the whole BT controller
//     memory at boot (initArduino -> esp_bt_controller_mem_release(BTDM)).
//   * Wi-Fi starts first; the ring is allocated last and takes the largest
//     free block above a reserve (32 KB, or 56 KB if any station is https,
//     because a TLS handshake needs ~45 KB temporarily). Typically ~100 KB.
//   * With PSRAM (WROVER) the ring is 1 MB in PSRAM instead.
//   * No malloc/free in the streaming path: ring, frame buffer and stacks are
//     fixed after setup(), so the heap cannot fragment over days of playing.
//   * Wi-Fi power save OFF (no Bluetooth to share the radio with here).
//
// Test it alone (before wiring): while no NodeMCU says HELLO, a virtual
// real-time player consumes the stream frame-by-frame and reports gaps.
// Serial Monitor 115200: n/p next/prev, s/r pause/resume, 1..9 station,
// l list, m memory, ? help.  BOOT button: short = next, hold 1 s = pause.
// LED (GPIO2): fast blink = no Wi-Fi, slow blink = connecting/buffering,
// solid = playing, double blink = paused, flicker = underrun just happened.
// Core: Arduino-ESP32 2.0.17 (PlatformIO espressif32@6.9.0)
// =============================================================================

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <atomic>
#include "driver/uart.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Missing src/secrets.h! Copy src/secrets.example.h to src/secrets.h and enter your Wi-Fi credentials."
#endif
#include "stations.h"
#include "link_proto.h"

// ----------------------------------------------------------------------------
// Tunables
// ----------------------------------------------------------------------------
// ---- Board ----
#ifndef LED_PIN
#define LED_PIN 2            // blue LED on most ESP32 DevKit / NodeMCU boards
#endif
static const int BOOT_PIN = 0;

static const uart_port_t LINK_UART = UART_NUM_2;
// WROOM boards: TX17 RX16 CTS18 (same numbers as the NodeMCU -> easy wiring).
// WROVER boards use GPIO16/17 for PSRAM, so with PSRAM we switch to 26/25/27.
static int PIN_TX = 17, PIN_RX = 16, PIN_CTS = 18;

static size_t         RING_BYTES      = 0;            // decided in setup()
static const size_t   RING_PSRAM      = 1024 * 1024;
static const size_t   RING_MIN        = 32 * 1024, RING_MAX = 160 * 1024;
// Prebuffer only after a station change / resume. Total cushion while playing
// = this + the server's connect burst (often 2-3 s) + nothing lost after,
// because data then flows through at real time. In steady state THIS ring is
// near empty and the node's ring is full — that is normal, not starvation.
static const uint32_t PREBUF_MS       = 3000;
static const uint32_t STALL_MS        = 8000;          // no bytes -> reconnect
static const uint32_t CONNECT_TIMEOUT = 6000;

// ----------------------------------------------------------------------------
// State
// ----------------------------------------------------------------------------
static uint8_t*              g_ring = nullptr;
static std::atomic<uint32_t> g_wr{0}, g_rd{0};       // [0, 2*RING_BYTES)
static std::atomic<int>      g_station{0};
static std::atomic<int>      g_reqStation{-1};
static std::atomic<bool>     g_paused{false};
static std::atomic<bool>     g_flushReq{false}, g_flushAck{false};
static std::atomic<bool>     g_needStart{false};
static std::atomic<bool>     g_streamUp{false};
static std::atomic<uint32_t> g_rxBytes{0}, g_txBytes{0};
static uint32_t              g_reconnects = 0;
static TaskHandle_t          g_netTask = nullptr, g_txTask = nullptr;
static SemaphoreHandle_t     g_uartTxMutex;

// Stand-alone test mode (virtual real-time player) until a NodeMCU says HELLO
static std::atomic<bool>     g_nodeSeen{false};
static std::atomic<bool>     g_playing{false};        // virtual player or forwarding
static uint32_t              g_vpFrames = 0, g_vpUnderruns = 0, g_vpRebuf = 0, g_vpSyncBytes = 0;
static uint32_t              g_vpBitrate = 0, g_vpRate = 0, g_lastUnderrunMs = 0;
static uint8_t               g_vpVersion = 0, g_vpMono = 0;
static float                 g_vpPlayedSec = 0;

static inline uint32_t ringUsed() {
  uint32_t w = g_wr.load(std::memory_order_acquire), r = g_rd.load(std::memory_order_acquire);
  return w >= r ? w - r : w + 2 * RING_BYTES - r;
}
static inline uint32_t ringFree() { return RING_BYTES - ringUsed(); }
static inline uint32_t ringAdv(uint32_t p, uint32_t n) { p += n; return p >= 2 * RING_BYTES ? p - 2 * RING_BYTES : p; }

static bool stationValid(int i) {
  const char* u = STATIONS[i].url;
  return u && (strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0);
}
static int nextValidStation(int from, int dir) {
  for (int k = 1; k <= STATION_COUNT; k++) {
    int i = ((from + dir * k) % STATION_COUNT + STATION_COUNT) % STATION_COUNT;
    if (stationValid(i)) return i;
  }
  return -1;
}
static uint32_t bytesPerSec() { return max<uint32_t>(STATIONS[g_station.load()].kbps, 32) * 125; }

// ----------------------------------------------------------------------------
// UART link
// ----------------------------------------------------------------------------
static void linkSend(uint8_t type, const uint8_t* p, uint16_t len) {
  uint8_t hdr[5];
  link_build_header(hdr, type, len);
  uint8_t s = link_sum(type, len, p);
  xSemaphoreTake(g_uartTxMutex, portMAX_DELAY);
  uart_write_bytes(LINK_UART, (const char*)hdr, 5);              // blocks under CTS
  if (len) uart_write_bytes(LINK_UART, (const char*)p, len);
  uart_write_bytes(LINK_UART, (const char*)&s, 1);
  xSemaphoreGive(g_uartTxMutex);
}

static void sendStart() {
  uint8_t buf[64];
  int st = g_station.load();
  uint16_t kbps = STATIONS[st].kbps;
  buf[0] = kbps & 0xFF; buf[1] = kbps >> 8;
  size_t n = strlcpy((char*)buf + 2, STATIONS[st].name, sizeof(buf) - 2);
  linkSend(LT_START, buf, 2 + min<size_t>(n, sizeof(buf) - 3));
  Serial.printf("[LINK] START -> node: %s\n", STATIONS[st].name);
}

static void linkInit() {
  uart_config_t c = {};
  c.baud_rate = LINK_BAUD;
  c.data_bits = UART_DATA_8_BITS;
  c.parity = UART_PARITY_DISABLE;
  c.stop_bits = UART_STOP_BITS_1;
  c.flow_ctrl = UART_HW_FLOWCTRL_CTS;
  c.source_clk = UART_SCLK_APB;
  ESP_ERROR_CHECK(uart_driver_install(LINK_UART, 1024, 8192, 0, nullptr, 0));
  ESP_ERROR_CHECK(uart_param_config(LINK_UART, &c));
  ESP_ERROR_CHECK(uart_set_pin(LINK_UART, PIN_TX, PIN_RX, UART_PIN_NO_CHANGE, PIN_CTS));
  // If the CTS wire is missing the pin floats; pull it LOW (= clear to send)
  // so the link still works, just without back-pressure.
  gpio_pulldown_en((gpio_num_t)PIN_CTS);
  gpio_pullup_en((gpio_num_t)PIN_RX);   // idle-high when the NodeMCU is absent
}

// ----------------------------------------------------------------------------
// Pipeline flush (net task asks, tx task acknowledges between frames)
// ----------------------------------------------------------------------------
static void flushPipeline() {
  g_flushAck = false;
  g_flushReq = true;
  if (g_txTask) xTaskNotifyGive(g_txTask);
  uint32_t t0 = millis();
  while (!g_flushAck.load() && millis() - t0 < 2000) delay(2);
  g_wr.store(0); g_rd.store(0);
  g_flushReq = false;
}

// ----------------------------------------------------------------------------
// Virtual player: parse one MPEG audio (Layer III) frame from the ring.
// Returns frame duration in us, 0 = need more data. Drops junk bytes.
// ----------------------------------------------------------------------------
static inline uint8_t ringPeek(uint32_t i) { return g_ring[(g_rd.load() + i) % RING_BYTES]; }
static void ringSkip(uint32_t n) { g_rd.store(ringAdv(g_rd.load(), n), std::memory_order_release); }

static uint32_t vpTakeFrame() {
  static const uint16_t BR1[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
  static const uint16_t BR2[16] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
  static const uint32_t SR1[4]  = {44100, 48000, 32000, 0};
  for (int guard = 0; guard < 4096; guard++) {
    if (ringUsed() < 4) return 0;
    uint8_t h0 = ringPeek(0), h1 = ringPeek(1), h2 = ringPeek(2), h3 = ringPeek(3);
    uint8_t ver = (h1 >> 3) & 3, layer = (h1 >> 1) & 3, bri = h2 >> 4, sri = (h2 >> 2) & 3, pad = (h2 >> 1) & 1;
    if (h0 != 0xFF || (h1 & 0xE0) != 0xE0 || ver == 1 || layer != 1 || bri == 0 || bri == 15 || sri == 3) {
      ringSkip(1); g_vpSyncBytes++; continue;
    }
    bool mpeg1 = ver == 3;
    uint32_t br = (mpeg1 ? BR1[bri] : BR2[bri]) * 1000;
    uint32_t sr = SR1[sri] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
    uint32_t len = (mpeg1 ? 144 : 72) * br / sr + pad;
    if (ringUsed() < len) return 0;
    ringSkip(len);
    g_vpBitrate = br / 1000; g_vpRate = sr; g_vpVersion = mpeg1 ? 1 : (ver == 2 ? 2 : 25); g_vpMono = (h3 >> 6) == 3;
    g_vpFrames++;
    return (uint32_t)((mpeg1 ? 1152ull : 576ull) * 1000000ull / sr);
  }
  return 0;
}

// ----------------------------------------------------------------------------
// TX task: PSRAM ring -> UART frames
// ----------------------------------------------------------------------------
static void txTask(void*) {
  static uint8_t chunk[LINK_MAX_PAYLOAD];
  while (!g_ring) vTaskDelay(pdMS_TO_TICKS(20));     // ring is allocated after Wi-Fi
  bool forwarding = false;
  bool vpWasActive = false;
  int64_t vpNextUs = 0;
  for (;;) {
    if (g_flushReq.load()) {
      forwarding = false;
      g_playing = false;
      g_flushAck = true;
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
      continue;
    }
    if (g_needStart.exchange(false)) { sendStart(); }

    uint32_t used = ringUsed();
    if (!forwarding) {
      uint32_t need = min<uint32_t>(bytesPerSec() * PREBUF_MS / 1000, RING_BYTES * 6 / 10);
      if (used >= need || (used > 0 && !g_streamUp.load())) {
        forwarding = true;
        g_playing = true;
        vpNextUs = esp_timer_get_time();
        Serial.printf("[TX] forwarding (%u ms buffered)\n", (unsigned)(used * 1000 / bytesPerSec()));
      } else { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20)); continue; }
    }
    // ---------- stand-alone test mode: real-time virtual player ----------
    if (!g_nodeSeen.load()) {
      vpWasActive = true;
      int64_t now = esp_timer_get_time();
      if (now < vpNextUs) { vTaskDelay(1); continue; }
      uint32_t dur = vpTakeFrame();
      if (dur) {
        vpNextUs += dur;
        g_vpPlayedSec += dur / 1e6f;
        if (now - vpNextUs > 500000) vpNextUs = now;   // don't "catch up" after a pause
      } else if (g_streamUp.load() || ringUsed() == 0) {
        // Due frame not there: this is exactly where the speaker would gap
        g_vpUnderruns++; g_vpRebuf++; g_lastUnderrunMs = millis();
        Serial.printf("[TEST] UNDERRUN at %.1f s played -> rebuffering\n", g_vpPlayedSec);
        forwarding = false; g_playing = false;
      } else {
        vTaskDelay(pdMS_TO_TICKS(5));          // reconnecting: partial frame, wait
      }
      continue;
    }
    if (vpWasActive) {                         // node just appeared: hand over
      vpWasActive = false;
      Serial.println("[MODE] NodeMCU detected -> bridge mode (forwarding to Bluetooth player)");
    }

    if (used == 0) {                           // pass-through: wait for bytes
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
      continue;
    }
    uint32_t n = min<uint32_t>(used, LINK_MAX_PAYLOAD);
    uint32_t r = g_rd.load(std::memory_order_relaxed);
    size_t off = r % RING_BYTES;
    size_t first = min<size_t>(n, RING_BYTES - off);
    memcpy(chunk, g_ring + off, first);
    if (n > first) memcpy(chunk + first, g_ring, n - first);
    if (g_flushReq.load()) continue;           // station changed while copying
    linkSend(LT_DATA, chunk, n);               // blocks while the node is full
    g_rd.store(ringAdv(r, n), std::memory_order_release);
    g_txBytes.fetch_add(n, std::memory_order_relaxed);
  }
}

// ----------------------------------------------------------------------------
// HTTP(S) stream open with redirects; returns connected client or nullptr
// ----------------------------------------------------------------------------
static WiFiClient       g_http;
static WiFiClientSecure g_https;

static Client* httpOpen(const char* startUrl) {
  String url = startUrl;
  for (int hop = 0; hop < 5; hop++) {
    bool tls = url.startsWith("https://");
    String rest = url.substring(tls ? 8 : 7);
    int slash = rest.indexOf('/');
    String hostport = slash >= 0 ? rest.substring(0, slash) : rest;
    String path = slash >= 0 ? rest.substring(slash) : "/";
    int colon = hostport.indexOf(':');
    String host = colon >= 0 ? hostport.substring(0, colon) : hostport;
    uint16_t port = colon >= 0 ? hostport.substring(colon + 1).toInt() : (tls ? 443 : 80);

    WiFiClient* c;
    if (tls) { g_https.stop(); g_https.setInsecure(); c = &g_https; }
    else     { g_http.stop(); c = &g_http; }
    c->setTimeout(CONNECT_TIMEOUT / 1000);
    if (!c->connect(host.c_str(), port, CONNECT_TIMEOUT)) {
      Serial.printf("[NET] connect failed %s:%u\n", host.c_str(), port);
      return nullptr;
    }
    c->printf("GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: ESP32Radio-Fetcher/1\r\n"
              "Accept: */*\r\nIcy-MetaData: 0\r\nConnection: close\r\n\r\n",
              path.c_str(), host.c_str());

    String status = c->readStringUntil('\n');
    int sp = status.indexOf(' ');
    int code = sp >= 0 ? status.substring(sp + 1).toInt() : 0;
    String location;
    uint32_t t0 = millis();
    for (;;) {
      String line = c->readStringUntil('\n');
      line.trim();
      if (line.length() == 0) break;
      if (line.substring(0, 9).equalsIgnoreCase("location:")) { location = line.substring(9); location.trim(); }
      if (millis() - t0 > CONNECT_TIMEOUT) { c->stop(); return nullptr; }
    }
    if (code >= 300 && code < 400 && location.length()) {
      Serial.printf("[NET] redirect %d -> %s\n", code, location.c_str());
      c->stop();
      url = location;
      continue;
    }
    if (code != 200) { Serial.printf("[NET] HTTP %d (%s)\n", code, status.c_str()); c->stop(); return nullptr; }
    return c;
  }
  return nullptr;
}

static const char* const WIFI_SSIDS[] = {
  WIFI_SSID,
#ifdef WIFI_SSID_ALT
  WIFI_SSID_ALT,
#endif
};
static const int WIFI_SSID_COUNT = sizeof(WIFI_SSIDS) / sizeof(WIFI_SSIDS[0]);

static void connectBestWifi() {
  WiFi.disconnect(false);
  int n = WiFi.scanNetworks(false, false);
  int bestIdx = -1;
  int32_t bestRssi = -999;
  const char* bestSsid = WIFI_SSIDS[0];
  int32_t bestChan = 0;
  uint8_t bestBssid[6] = {0};

  Serial.printf("[WIFI] scan found %d networks:\n", n);
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    for (int k = 0; k < WIFI_SSID_COUNT; k++) {
      if (s == WIFI_SSIDS[k]) {
        int32_t r = WiFi.RSSI(i);
        int32_t ch = WiFi.channel(i);
        Serial.printf("       candidate \"%s\" ch=%d RSSI=%d (%s)\n",
                      s.c_str(), (int)ch, (int)r, WiFi.BSSIDstr(i).c_str());
        if (r > bestRssi) {
          bestRssi = r;
          bestIdx = i;
          bestSsid = WIFI_SSIDS[k];
          bestChan = ch;
          const uint8_t* b = WiFi.BSSID(i);
          if (b) memcpy(bestBssid, b, 6);
        }
        break;
      }
    }
  }
  WiFi.scanDelete();

  if (bestIdx >= 0) {
    Serial.printf("[WIFI] connecting \"%s\" (ch %d, best RSSI %d)", bestSsid, (int)bestChan, (int)bestRssi);
    WiFi.begin(bestSsid, WIFI_PASS, bestChan, bestBssid);
  } else {
    Serial.printf("[WIFI] connecting \"%s\" (fallback)", bestSsid);
    WiFi.begin(bestSsid, WIFI_PASS);
  }
}

// ----------------------------------------------------------------------------
// Net task: Wi-Fi stream -> PSRAM ring
// ----------------------------------------------------------------------------
static void netTask(void*) {
  Client* c = nullptr;
  uint32_t lastRx = 0, backoff = 1000;
  auto closeIt = [&]() { if (c) { c->stop(); c = nullptr; } g_streamUp = false; };
  while (!g_ring) vTaskDelay(pdMS_TO_TICKS(20));

  for (;;) {
    int req = g_reqStation.exchange(-1);
    if (req >= 0) {
      closeIt();
      g_station = req;
      flushPipeline();
      g_needStart = true;           // node discards everything until this frame
      g_vpFrames = 0; g_vpUnderruns = 0; g_vpSyncBytes = 0; g_vpPlayedSec = 0;
      backoff = 1000;
      Serial.printf("[NET] -> station %d: %s\n", req, STATIONS[req].name);
    }
    if (g_paused.load()) {
      if (c) { closeIt(); flushPipeline(); linkSend(LT_IDLE, nullptr, 0); }
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
      continue;
    }
    static uint32_t discSince = 0, lastRoam = 0;
    if (WiFi.status() != WL_CONNECTED) {
      closeIt();
      if (!discSince) discSince = millis();
      else if (millis() - discSince > 12000) {
        discSince = millis();
        connectBestWifi();
      }
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
      continue;
    }
    discSince = 0;
    if (!c) {
      int st = g_station.load();
      if (!stationValid(st)) {
        int n = nextValidStation(st, +1);
        if (n < 0) { Serial.println("[NET] no valid URLs in stations.h"); delay(5000); continue; }
        g_station = n; st = n;
      }
      Serial.printf("[NET] connecting %s\n", STATIONS[st].name);
      c = httpOpen(STATIONS[st].url);
      if (!c) {
        Serial.printf("[NET] failed, retry in %u ms\n", (unsigned)backoff);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(backoff));
        backoff = min<uint32_t>(backoff * 2, 15000);
        continue;
      }
      g_streamUp = true;
      g_reconnects++;
      backoff = 1000;
      lastRx = millis();
    }

    uint32_t freeB = ringFree();
    if (freeB < 4096) { lastRx = millis(); delay(20); continue; }   // 50 s buffered: fine
    int avail = c->available();
    if (avail > 0) {
      uint32_t w = g_wr.load(std::memory_order_relaxed);
      size_t off = w % RING_BYTES;
      size_t n = min<size_t>(min<size_t>(freeB, RING_BYTES - off), min(avail, 8192));
      int got = c->read(g_ring + off, n);
      if (got > 0) {
        g_wr.store(ringAdv(w, got), std::memory_order_release);
        g_rxBytes.fetch_add(got, std::memory_order_relaxed);
        lastRx = millis();
        if (g_txTask) xTaskNotifyGive(g_txTask);
      }
      continue;
    }
    if (!c->connected()) {
      Serial.println("[NET] server closed, reconnecting (buffer keeps playing)");
      closeIt();
      continue;
    }
    if (millis() - lastRx > STALL_MS) {
      Serial.println("[NET] stall, reconnecting (buffer keeps playing)");
      closeIt();
      if (WiFi.RSSI() < -78 && millis() - lastRoam > 60000) {
        lastRoam = millis();
        Serial.printf("[WIFI] weak RSSI %d on stall -> checking stronger AP\n", WiFi.RSSI());
        connectBestWifi();
      }
      continue;
    }
    delay(5);
  }
}

// ----------------------------------------------------------------------------
// Commands from the node (AVRCP keys, hello)
// ----------------------------------------------------------------------------
static LinkParser g_rxParser;

static void onNodeFrame(uint8_t type, const uint8_t* p, uint16_t len) {
  if (type == LT_HELLO || type == LT_KEY) g_nodeSeen = true;
  if (type == LT_HELLO) {
    Serial.println("[LINK] HELLO from node");
    g_needStart = true;
    if (g_txTask) xTaskNotifyGive(g_txTask);
    return;
  }
  if (type != LT_KEY || len < 1) return;
  int cur = g_reqStation.load() >= 0 ? g_reqStation.load() : g_station.load();
  switch (p[0]) {
    case 'N': { int n = nextValidStation(cur, +1); if (n >= 0) { g_paused = false; g_reqStation = n; } break; }
    case 'P': { int n = nextValidStation(cur, -1); if (n >= 0) { g_paused = false; g_reqStation = n; } break; }
    case 'S': g_paused = true; break;
    case 'R': if (g_paused) { g_paused = false; g_reqStation = g_station.load(); } break;
  }
  Serial.printf("[KEY] '%c' from node\n", p[0]);
  if (g_netTask) xTaskNotifyGive(g_netTask);
}

// ----------------------------------------------------------------------------
static void memLine(const char* tag) {
  Serial.printf("[MEM] %-16s free=%6u largest=%6u minEver=%6u psram=%u\n", tag,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
                (unsigned)ESP.getFreePsram());
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== 2_wifi_fetcher_esp32 (Wi-Fi side of the radio) ===");
  bool psram = psramFound();
  if (psram) { PIN_TX = 26; PIN_RX = 25; PIN_CTS = 27; }
  Serial.printf("[BOARD] %s rev%d | flash %u MB | PSRAM %u KB | link TX%d RX%d CTS%d\n",
                ESP.getChipModel(), ESP.getChipRevision(), (unsigned)(ESP.getFlashChipSize() >> 20),
                (unsigned)(ESP.getPsramSize() >> 10), PIN_TX, PIN_RX, PIN_CTS);
  memLine("boot (BT freed)");
  pinMode(BOOT_PIN, INPUT_PULLUP);
  pinMode(LED_PIN, OUTPUT);

  g_uartTxMutex = xSemaphoreCreateMutex();
  linkInit();
  memLine("after uart");

  // ---- Wi-Fi first (it needs its own heap) ----
  WiFi.persistent(false);               // no flash writes on every boot
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                 // no BT here: keep the radio fully awake
  WiFi.setAutoReconnect(true);
  connectBestWifi();
  for (int i = 0; i < 100 && WiFi.status() != WL_CONNECTED; i++) { delay(200); Serial.print("."); }
  Serial.printf(" %s  SSID \"%s\"  IP %s  RSSI %d\n", WiFi.status() == WL_CONNECTED ? "ok" : "not yet",
                WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
  memLine("after wifi");

  xTaskCreatePinnedToCore(txTask, "tx", 4096, nullptr, 4, &g_txTask, 1);
  xTaskCreatePinnedToCore(netTask, "net", 8192, nullptr, 3, &g_netTask, 1);  // 8 KB: TLS handshake
  delay(20);

  // ---- Ring last: everything above the reserve ----
  bool anyHttps = false;
  for (int i = 0; i < STATION_COUNT; i++) if (STATIONS[i].url && !strncmp(STATIONS[i].url, "https://", 8)) anyHttps = true;
  uint8_t* ring = nullptr;
  if (psram) { ring = (uint8_t*)ps_malloc(RING_PSRAM); if (ring) RING_BYTES = RING_PSRAM; }
  if (!ring) {
    size_t reserve = anyHttps ? 56 * 1024 : 32 * 1024;
    size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    size_t want = freeNow > reserve ? freeNow - reserve : 0;
    want = min(want, largest - 512);
    want = constrain(want, RING_MIN, RING_MAX) & ~0x3FFu;
    ring = (uint8_t*)heap_caps_malloc(want, MALLOC_CAP_8BIT);
    if (!ring) { want = RING_MIN; ring = (uint8_t*)heap_caps_malloc(want, MALLOC_CAP_8BIT); }
    RING_BYTES = ring ? want : 0;
  }
  if (!ring) { Serial.println("[FATAL] no RAM for buffer"); for (;;) delay(1000); }
  Serial.printf("[BUF] ring %u KB in %s (~%.1f s @128k, ~%.1f s @160k, ~%.1f s @256k)%s\n",
                (unsigned)(RING_BYTES / 1024), RING_BYTES == RING_PSRAM ? "PSRAM" : "internal RAM",
                RING_BYTES / 16000.0f, RING_BYTES / 20000.0f, RING_BYTES / 32000.0f,
                anyHttps ? " | https reserve kept" : "");
  g_ring = ring;                        // tasks start streaming now
  memLine("after ring");

  int first = nextValidStation(-1, +1);
  if (first >= 0) g_reqStation = first;
  else Serial.println("[WARN] stations.h has no URLs yet");
  if (g_netTask) xTaskNotifyGive(g_netTask);
}

// ----------------------------------------------------------------------------
// Local controls (Serial Monitor + BOOT button) and RGB LED
// ----------------------------------------------------------------------------
static void localKey(char k) {
  uint8_t key = (uint8_t)k;
  bool wasSeen = g_nodeSeen.load();
  onNodeFrame(LT_KEY, &key, 1);
  g_nodeSeen = wasSeen;                       // local keys don't imply a NodeMCU
}

static void listStations() {
  for (int i = 0; i < STATION_COUNT; i++)
    Serial.printf("  %d %s %-15s %3u kbps %s\n", i + 1, i == g_station.load() ? ">" : " ",
                  STATIONS[i].name, STATIONS[i].kbps, stationValid(i) ? "" : "(no URL yet)");
}

static void handleLocalControls() {
  while (Serial.available()) {
    char c = Serial.read();
    switch (c) {
      case 'n': localKey('N'); break;
      case 'p': localKey('P'); break;
      case 's': localKey('S'); break;
      case 'r': localKey('R'); break;
      case 'l': listStations(); break;
      case 'm': memLine("now");
                Serial.printf("[MEM] ring %u KB used %u%% | stack free: net %u tx %u loop %u\n",
                              (unsigned)(RING_BYTES / 1024), (unsigned)(RING_BYTES ? ringUsed() * 100 / RING_BYTES : 0),
                              (unsigned)uxTaskGetStackHighWaterMark(g_netTask), (unsigned)uxTaskGetStackHighWaterMark(g_txTask),
                              (unsigned)uxTaskGetStackHighWaterMark(nullptr));
                break;
      case '?': Serial.println("[HELP] n=next p=prev s=pause r=resume 1..9=station l=list m=memory"); break;
      default:
        if (c >= '1' && c <= '9' && c - '1' < STATION_COUNT && stationValid(c - '1')) {
          g_paused = false; g_reqStation = c - '1';
          if (g_netTask) xTaskNotifyGive(g_netTask);
        }
    }
  }
  static uint32_t downAt = 0; static bool longDone = false;
  bool down = digitalRead(BOOT_PIN) == LOW;
  uint32_t now = millis();
  if (down && !downAt) { downAt = now; longDone = false; }
  if (down && downAt && !longDone && now - downAt > 1000) { longDone = true; localKey(g_paused ? 'R' : 'S'); }
  if (!down && downAt) { if (!longDone && now - downAt > 40) localKey('N'); downAt = 0; }
}

static void updateLed() {
  uint32_t now = millis();
  bool on;
  if (g_lastUnderrunMs && now - g_lastUnderrunMs < 3000) on = (now / 60) & 1;        // flicker
  else if (WiFi.status() != WL_CONNECTED)                 on = (now / 100) & 1;      // fast blink
  else if (g_paused) { uint32_t t = now % 1200; on = t < 100 || (t > 250 && t < 350); } // double blink
  else if (!g_streamUp || !g_playing)                     on = (now / 500) & 1;      // slow blink
  else                                                    on = true;                 // solid
  digitalWrite(LED_PIN, on);
}

void loop() {
  handleLocalControls();
  updateLed();
  static uint8_t buf[256];
  int n = uart_read_bytes(LINK_UART, buf, sizeof buf, pdMS_TO_TICKS(20));
  if (n > 0) g_rxParser.feed(buf, n, [](const uint8_t*, size_t) {}, onNodeFrame);

  static uint32_t lastLog = 0, lastRx = 0, lastTx = 0;
  uint32_t now = millis();
  if (now - lastLog >= 5000) {
    float dt = (now - lastLog) / 1000.0f;
    uint32_t rx = g_rxBytes.load(), tx = g_txBytes.load();
    Serial.printf("[%6.1fs] %-14s %s | buffer %5.1f s | in %3.0f kbps  out %3.0f kbps | rc %u | rssi %d | heap %u psram %u\n",
                  now / 1000.0f, STATIONS[g_station.load()].name,
                  g_paused ? "PAUSED" : g_streamUp ? "live" : "conn..",
                  ringUsed() / (float)bytesPerSec(),
                  (rx - lastRx) * 8 / 1000.0f / dt, (tx - lastTx) * 8 / 1000.0f / dt,
                  (unsigned)g_reconnects, WiFi.RSSI(),
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
    if (!g_nodeSeen.load() && g_vpFrames) {
      Serial.printf("         [TEST alone] played %.0f s | MPEG-%s L3 %u kbps %u Hz %s%s | underruns %u | junk bytes %u\n",
                    g_vpPlayedSec, g_vpVersion == 1 ? "1" : g_vpVersion == 2 ? "2" : "2.5",
                    (unsigned)g_vpBitrate, (unsigned)g_vpRate, g_vpMono ? "mono" : "stereo",
                    g_vpRate == 44100 ? " (OK for node)" : " (!! node expects 44100 Hz)",
                    (unsigned)g_vpUnderruns, (unsigned)g_vpSyncBytes);
    }
    lastLog = now; lastRx = rx; lastTx = tx;
  }
}
