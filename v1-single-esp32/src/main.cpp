/*
 * Jordan Internet Radio  —  ESP32 (NodeMCU-32S) -> Bluetooth speaker "BT-888"
 *
 *   Lean esp_wifi (STA-only, AMPDU off, BT coex priority)
 *     -> raw LwIP BSD socket (SO_RCVBUF paced)
 *     -> zero-copy libhelix MP3Decode() directly into 2-slot PCM double-buffer
 *     -> Bluetooth Classic A2DP Source + AVRCP Target -> BT-888
 *
 * Speaker buttons (AVRCP):  NEXT = next station, PREV = previous station, PLAY/PAUSE = pause / resume.
 * Serial (115200):          n = next, p = previous, space = pause/resume, l = list, s = status.
 */

#include <Arduino.h>
#include <math.h>
#include <errno.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include "esp_bt.h"
#include "esp_coexist.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "BluetoothA2DPSource.h"
#include "libhelix-mp3/mp3dec.h"
#include "stations.h"

// ---------------------- Configuration ----------------------
#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Missing src/secrets.h! Copy src/secrets.example.h to src/secrets.h and enter your Wi-Fi & Bluetooth speaker details."
#endif
static const int   LED_PIN   = 2;
static const int   OUT_RATE  = 44100;

// ---------------------- Zero-copy 2-slot PCM double-buffer ----------------------
// Each slot holds 1 full 44.1 kHz stereo MP3 frame (1152 * 2 int16 = 4608 bytes).
// MP3Decode() writes directly into g_slots[write_slot] — zero separate pcm_buffer!
static const size_t SLOT_BYTES = 1152 * 2 * sizeof(int16_t);  // 4608 bytes
static const size_t INBUF_SIZE = 4096;  // ~250 ms compressed MP3 jitter buffer

static int16_t*          g_slots[2]    = {nullptr, nullptr};
static volatile uint16_t g_slot_len[2] = {0, 0};   // >0 means full & owned by BT consumer
static uint16_t          g_slot_pos[2] = {0, 0};   // BT consumer read offset (bytes)
static int               g_write_slot  = 0;        // producer slot index (0 or 1)
static int               g_read_slot   = 0;        // consumer slot index (0 or 1)

static uint8_t*          g_inbuf       = nullptr;
static int               g_in_len      = 0;
static HMP3Decoder       g_hmp3        = nullptr;

// ---------------------- State ----------------------
static int               g_sock = -1;
static volatile bool     g_wifi_got_ip  = false;
static char              g_ip_str[20]   = "0.0.0.0";

static volatile bool     g_audio_ready  = false;
static volatile bool     g_pcm_hold     = false;
static volatile bool     g_paused       = false;
static volatile bool     g_bt_connected = false;
static volatile uint32_t g_underruns    = 0;
static volatile uint32_t g_frames_dec   = 0;
static volatile uint32_t g_bt_cbs       = 0;

static volatile int      g_pending_delta  = 0;
static volatile bool     g_pending_toggle = false;
static volatile uint32_t g_last_key_ms    = 0;

static int      g_station      = 0;
static bool     g_stream_ok    = false;
static uint32_t g_last_data_ms = 0;
static int      g_fail_count   = 0;

// Short feedback beep mixed into the output
static volatile uint32_t g_tone_left  = 0;
static volatile uint32_t g_tone_total = 1;
static volatile float    g_tone_phase = 0.0f;
static volatile float    g_tone_inc   = 0.0f;

static void triggerTone(uint16_t freq, uint16_t ms) {
  uint32_t n = (OUT_RATE * (uint32_t)ms) / 1000UL;
  g_tone_phase = 0.0f;
  g_tone_inc   = 2.0f * (float)M_PI * (float)freq / (float)OUT_RATE;
  g_tone_total = n ? n : 1;
  g_tone_left  = n;
}

static bool containsIgnoreCase(const char* hay, const char* needle) {
  if (!hay || !needle || !needle[0]) return false;
  size_t nl = strlen(needle);
  for (size_t i = 0; hay[i]; ++i)
    if (strncasecmp(hay + i, needle, nl) == 0) return true;
  return false;
}

static void printHeap(const char* tag) {
  Serial.printf("[MEM] %-20s free8bit=%u largest=%u cbs=%u\n", tag,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                (unsigned)g_bt_cbs);
}

// ---------------------- Lean ESP-IDF Wi-Fi STA ----------------------
static void wifiEventHandler(void* arg, esp_event_base_t base, int32_t id, void* data) {
  (void)arg;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    g_wifi_got_ip = false;
    esp_wifi_connect();
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t* ev = (ip_event_got_ip_t*)data;
    snprintf(g_ip_str, sizeof(g_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
    g_wifi_got_ip = true;
  }
}

static void startLeanWifi() {
  esp_netif_init();
  esp_event_loop_create_default();
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  cfg.static_rx_buf_num  = 2;
  cfg.dynamic_rx_buf_num = 6;
  cfg.tx_buf_type        = 1;
  cfg.static_tx_buf_num  = 0;
  cfg.dynamic_tx_buf_num = 6;
  cfg.cache_tx_buf_num   = 4;
  cfg.ampdu_rx_enable    = 0;
  cfg.ampdu_tx_enable    = 0;
  cfg.amsdu_tx_enable    = 0;
  cfg.rx_ba_win          = 0;
  cfg.nvs_enable         = 0;

  esp_err_t err = esp_wifi_init(&cfg);
  if (err != ESP_OK) {
    Serial.printf("[WIFI] esp_wifi_init failed: %d\n", (int)err);
    return;
  }

  esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifiEventHandler, nullptr);
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifiEventHandler, nullptr);

  wifi_config_t wcfg = {};
  strncpy((char*)wcfg.sta.ssid, WIFI_SSID, sizeof(wcfg.sta.ssid) - 1);
  strncpy((char*)wcfg.sta.password, WIFI_PASS, sizeof(wcfg.sta.password) - 1);

  esp_wifi_set_storage(WIFI_STORAGE_RAM);
  esp_wifi_set_mode(WIFI_MODE_STA);
  esp_wifi_set_config(WIFI_IF_STA, &wcfg);
  esp_wifi_start();
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
}

static int getWifiRssi() {
  wifi_ap_record_t ap = {};
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) return ap.rssi;
  return 0;
}

// ---------------------- Bluetooth source ----------------------
class RadioA2DPSource : public BluetoothA2DPSource {
 protected:
  bool is_valid_cod_service(uint32_t cod) override { (void)cod; return true; }

  void filter_inquiry_scan_result(esp_bt_gap_cb_param_t* param) override {
    int32_t rssi = -127;
    uint8_t* eir = nullptr;
    char bdname_prop[ESP_BT_GAP_MAX_BDNAME_LEN + 1] = {0};
    for (int i = 0; i < param->disc_res.num_prop; i++) {
      esp_bt_gap_dev_prop_t* p = param->disc_res.prop + i;
      switch (p->type) {
        case ESP_BT_GAP_DEV_PROP_RSSI: rssi = *(int8_t*)(p->val); break;
        case ESP_BT_GAP_DEV_PROP_EIR:  eir = (uint8_t*)(p->val); break;
        case ESP_BT_GAP_DEV_PROP_BDNAME: {
          size_t n = p->len < ESP_BT_GAP_MAX_BDNAME_LEN ? p->len : ESP_BT_GAP_MAX_BDNAME_LEN;
          memcpy(bdname_prop, p->val, n);
          bdname_prop[n] = '\0';
          break;
        }
        default: break;
      }
    }
    s_peer_bdname[0] = '\0';
    if (eir) get_name_from_eir(eir, s_peer_bdname, nullptr);
    if (s_peer_bdname[0] == '\0' && bdname_prop[0] != '\0') {
      strncpy((char*)s_peer_bdname, bdname_prop, ESP_BT_GAP_MAX_BDNAME_LEN);
      s_peer_bdname[ESP_BT_GAP_MAX_BDNAME_LEN] = '\0';
    }
    if (s_peer_bdname[0] == '\0') return;

    bool found = false;
    if (ssid_callback) found = ssid_callback((const char*)s_peer_bdname, param->disc_res.bda, rssi);
    if (found) {
      this->bt_name = (char*)s_peer_bdname;
      s_a2d_state = APP_AV_STATE_DISCOVERED;
      memcpy(peer_bd_addr, param->disc_res.bda, ESP_BD_ADDR_LEN);
      set_last_connection(peer_bd_addr);
      esp_bt_gap_cancel_discovery();
    }
  }
};

static RadioA2DPSource g_a2dp;

// ---------------------- A2DP data callback (runs in Bluetooth task) ----------------------
static int16_t g_last_l = 0, g_last_r = 0;

static int32_t getAudioData(uint8_t* data, int32_t len) {
  if (!data || len <= 0) return 0;
  g_bt_cbs++;

  if (!g_audio_ready || g_paused || g_pcm_hold) {
    memset(data, 0, len);
    g_last_l = g_last_r = 0;
  } else {
    int32_t filled = 0;
    while (filled < len) {
      int s = g_read_slot;
      uint16_t slen = g_slot_len[s];
      if (slen == 0) {
        // Fade smoothly to silence instead of clicking on underrun
        int16_t* rem = (int16_t*)(data + filled);
        int32_t rem_frames = (len - filled) / 4;
        for (int32_t i = 0; i < rem_frames; i++) {
          g_last_l = (int16_t)((g_last_l * 31) >> 5);
          g_last_r = (int16_t)((g_last_r * 31) >> 5);
          rem[2 * i]     = g_last_l;
          rem[2 * i + 1] = g_last_r;
        }
        g_underruns++;
        break;
      }
      uint16_t avail = slen - g_slot_pos[s];
      int32_t want = len - filled;
      int32_t take = (avail < want) ? (int32_t)avail : want;
      memcpy(data + filled, ((const uint8_t*)g_slots[s]) + g_slot_pos[s], take);
      g_slot_pos[s] += take;
      filled += take;
      if (g_slot_pos[s] >= slen) {
        g_slot_pos[s] = 0;
        __sync_synchronize();
        g_slot_len[s] = 0;       // release slot back to decoder!
        g_read_slot = s ^ 1;
      }
    }
    if (filled >= 4) {
      int16_t* sp = (int16_t*)data;
      int32_t f = filled / 4;
      g_last_l = sp[2 * (f - 1)];
      g_last_r = sp[2 * (f - 1) + 1];
    }
  }

  // Mix short button/connect tone
  uint32_t left = g_tone_left;
  if (left > 0) {
    int16_t* s = (int16_t*)data;
    int32_t frames = len / 4;
    float phase = g_tone_phase, inc = g_tone_inc;
    uint32_t total = g_tone_total;
    for (int32_t i = 0; i < frames && left > 0; i++) {
      float env = sinf((1.0f - (float)left / (float)total) * (float)M_PI);
      int32_t beep = (int32_t)(sinf(phase) * env * 4000.0f);
      phase += inc;
      if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
      int32_t l = s[2 * i] + beep, r = s[2 * i + 1] + beep;
      if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
      if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
      s[2 * i] = (int16_t)l;
      s[2 * i + 1] = (int16_t)r;
      left--;
    }
    g_tone_phase = phase;
    g_tone_left = left;
  }
  return len;
}

// ---------------------- Bluetooth callbacks ----------------------
static bool onDeviceFound(const char* name, esp_bd_addr_t addr, int rssi) {
  bool match = containsIgnoreCase(name, BT_TARGET);
  Serial.printf("[BT] saw \"%s\" %02X:%02X:%02X:%02X:%02X:%02X rssi=%d%s\n", name ? name : "?",
                addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], rssi, match ? "  <-- target" : "");
  return match;
}

static void onConnState(esp_a2d_connection_state_t state, void*) {
  g_bt_connected = (state == ESP_A2D_CONNECTION_STATE_CONNECTED);
  Serial.printf("[BT] connection: %s\n", g_a2dp.to_str(state));
  if (g_bt_connected) triggerTone(660, 70);
}

static void onAudioState(esp_a2d_audio_state_t state, void*) {
  Serial.printf("[BT] audio state code=%d\n", (int)state);
}

static void onAvrcKey(uint8_t key, bool released) {
  if (released) return;
  uint32_t now = millis();
  if (now - g_last_key_ms < 300) return;
  g_last_key_ms = now;
  switch (key) {
    case 0x4B: case 0x49: g_pending_delta = +1; Serial.println("[KEY] NEXT"); break;
    case 0x4C: case 0x48: g_pending_delta = -1; Serial.println("[KEY] PREV"); break;
    case 0x44: case 0x46: g_pending_toggle = true; Serial.println("[KEY] PLAY/PAUSE"); break;
    default: Serial.printf("[KEY] unmapped 0x%02X\n", key); break;
  }
}

// ---------------------- Raw LwIP BSD Socket HTTP Client ----------------------
static void sockClose() {
  if (g_sock >= 0) {
    close(g_sock);
    g_sock = -1;
  }
}

static bool sockReadLine(int fd, char* buf, size_t n) {
  size_t i = 0;
  char c;
  while (true) {
    int r = recv(fd, &c, 1, 0);
    if (r <= 0) { buf[i] = '\0'; return false; }
    if (c == '\n') { buf[i] = '\0'; return true; }
    if (c != '\r' && i + 1 < n) buf[i++] = c;
  }
}

static bool httpOpen(const char* start_url) {
  char url[384], loc[384], line[256], req[320];
  strncpy(url, start_url, sizeof(url) - 1);
  url[sizeof(url) - 1] = '\0';

  for (int hop = 0; hop < 5; hop++) {
    if (strncasecmp(url, "http://", 7) != 0) { Serial.println("[NET] not http://"); return false; }
    const char* hp = url + 7;
    const char* slash = strchr(hp, '/');
    size_t hlen = slash ? (size_t)(slash - hp) : strlen(hp);
    char host[96];
    if (hlen == 0 || hlen >= sizeof(host)) return false;
    memcpy(host, hp, hlen);
    host[hlen] = '\0';
    char portStr[8] = "80";
    char* colon = strchr(host, ':');
    if (colon) {
      strncpy(portStr, colon + 1, sizeof(portStr) - 1);
      portStr[sizeof(portStr) - 1] = '\0';
      *colon = '\0';
    }
    const char* path = slash ? slash : "/";

    sockClose();

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int err = getaddrinfo(host, portStr, &hints, &res);
    if (err != 0 || !res) {
      Serial.printf("[NET] DNS failed for %s (err=%d)\n", host, err);
      return false;
    }

    int fd = socket(res->ai_family, res->ai_socktype, 0);
    if (fd < 0) {
      freeaddrinfo(res);
      Serial.printf("[NET] socket() failed errno=%d\n", errno);
      return false;
    }

    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int rcvbuf = 4380;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
      Serial.printf("[NET] connect failed %s:%s errno=%d\n", host, portStr, errno);
      close(fd);
      freeaddrinfo(res);
      return false;
    }
    freeaddrinfo(res);

    int reqLen = snprintf(req, sizeof(req),
                          "GET %s HTTP/1.0\r\n"
                          "Host: %s\r\n"
                          "User-Agent: ESP32-JordanRadio/1.0\r\n"
                          "Icy-MetaData: 0\r\n"
                          "Connection: close\r\n\r\n",
                          path, host);
    if (send(fd, req, reqLen, 0) != reqLen) {
      Serial.println("[NET] send failed");
      close(fd);
      return false;
    }

    if (!sockReadLine(fd, line, sizeof(line))) {
      Serial.println("[NET] no HTTP response");
      close(fd);
      return false;
    }
    const char* sp = strchr(line, ' ');
    int code = sp ? atoi(sp + 1) : 0;

    loc[0] = '\0';
    while (sockReadLine(fd, line, sizeof(line))) {
      if (line[0] == '\0') break;
      if (strncasecmp(line, "Location:", 9) == 0) {
        const char* v = line + 9;
        while (*v == ' ') v++;
        strncpy(loc, v, sizeof(loc) - 1);
        loc[sizeof(loc) - 1] = '\0';
      }
    }

    if (code == 200) {
      int flags = fcntl(fd, F_GETFL, 0);
      fcntl(fd, F_SETFL, flags | O_NONBLOCK);
      g_sock = fd;
      return true;
    }

    close(fd);
    if (code >= 300 && code < 400 && loc[0]) {
      if (strncasecmp(loc, "http://", 7) == 0) {
        strncpy(url, loc, sizeof(url) - 1);
      } else if (loc[0] == '/') {
        snprintf(url, sizeof(url), "http://%s:%s%s", host, portStr, loc);
      } else {
        Serial.println("[NET] https redirect unsupported");
        return false;
      }
      url[sizeof(url) - 1] = '\0';
      continue;
    }
    Serial.printf("[NET] HTTP status %d\n", code);
    return false;
  }
  return false;
}

// ---------------------- Station control ----------------------
static void flushAudio() {
  g_pcm_hold = true;
  vTaskDelay(pdMS_TO_TICKS(25));
  g_slot_len[0] = g_slot_len[1] = 0;
  g_slot_pos[0] = g_slot_pos[1] = 0;
  g_write_slot = g_read_slot = 0;
  g_in_len = 0;
  g_pcm_hold = false;
}

static bool tuneStation(int idx) {
  g_station = ((idx % NUM_STATIONS) + NUM_STATIONS) % NUM_STATIONS;
  const RadioStation& st = JORDAN_STATIONS[g_station];
  Serial.printf("\n[RADIO] Tuning %d/%d: %s\n[RADIO] %s\n", g_station + 1, NUM_STATIONS, st.name, st.url);

  g_stream_ok = false;
  sockClose();
  flushAudio();
  triggerTone(880, 60);

  bool ok = httpOpen(st.url);
  g_last_data_ms = millis();
  g_stream_ok = ok;
  Serial.printf("[RADIO] %s (free8bit=%u cbs=%u)\n", ok ? "stream open" : "FAILED",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)g_bt_cbs);
  return ok;
}

static void tuneWithFallback(int start_idx, int dir) {
  int idx = start_idx;
  for (int tries = 0; tries < NUM_STATIONS; tries++) {
    if (tuneStation(idx)) { g_fail_count = 0; return; }
    idx += dir;
  }
  Serial.println("[RADIO] no station could be opened");
}

static void printStatus() {
  uint32_t queued = (uint32_t)(g_slot_len[0] - g_slot_pos[0]) + (uint32_t)(g_slot_len[1] - g_slot_pos[1]);
  Serial.printf("[STATUS] BT=%s(cbs=%u) WiFi=%s(%d) st=%d \"%s\" %s | q=%u dec=%u und=%u | free=%u\n",
                g_bt_connected ? "OK" : "DOWN", (unsigned)g_bt_cbs,
                g_wifi_got_ip ? "OK" : "DOWN", getWifiRssi(),
                g_station + 1, JORDAN_STATIONS[g_station].name,
                g_paused ? "PAUSED" : "play",
                (unsigned)queued, (unsigned)g_frames_dec, (unsigned)g_underruns,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
}

static void printList() {
  Serial.println("\n=== Jordan stations ===");
  for (int i = 0; i < NUM_STATIONS; i++)
    Serial.printf(" %s[%d] %s\n", i == g_station ? ">" : " ", i + 1, JORDAN_STATIONS[i].name);
  Serial.println("BT-888: NEXT / PREV / PLAY-PAUSE | Serial: n p space l s");
}

// ---------------------- Setup / loop ----------------------
void setup() {
  pinMode(LED_PIN, OUTPUT);
  Serial.begin(115200);
  delay(800);
  Serial.println("\n==========================================");
  Serial.println("  Jordan Internet Radio -> BT-888");
  Serial.println("==========================================");
  printHeap("boot");

  // 1) Bluetooth first (before Wi-Fi)
  g_a2dp.set_default_bt_mode(ESP_BT_MODE_CLASSIC_BT);
  g_a2dp.set_ssp_enabled(true);
  g_a2dp.set_pin_code("0000", ESP_BT_PIN_TYPE_FIXED);
  g_a2dp.set_auto_reconnect(true, 10);
  g_a2dp.set_local_name("ESP32-JordanRadio");
  g_a2dp.set_avrc_passthru_command_callback(onAvrcKey);
  g_a2dp.set_ssid_callback(onDeviceFound);
  g_a2dp.set_on_connection_state_changed(onConnState);
  g_a2dp.set_on_audio_state_changed(onAudioState);
  g_a2dp.set_data_callback(getAudioData);
  g_a2dp.set_volume(100);
  Serial.printf("[BT] looking for \"%s\"...\n", BT_TARGET);
  g_a2dp.start(BT_TARGET);
  delay(800);
  esp_bredr_tx_power_set(ESP_PWR_LVL_N3, ESP_PWR_LVL_P3);
  printHeap("after bluetooth");

  uint32_t t0 = millis();
  while (!g_bt_connected && millis() - t0 < 120000) {
    digitalWrite(LED_PIN, (millis() / 300) % 2);
    delay(100);
  }

  // Wait for A2DP media stream (SBC encoder + audio callback) to start BEFORE Wi-Fi
  if (g_bt_connected) {
    Serial.println("[BT] waiting for A2DP audio stream to start...");
    uint32_t a0 = millis(), lastKick = 0;
    while (g_bt_cbs == 0 && millis() - a0 < 20000) {
      if (millis() - lastKick > 1500) {
        lastKick = millis();
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
      }
      delay(50);
    }
  }
  printHeap("after bt audio");

  // 2) Lean Wi-Fi STA
  Serial.printf("[WIFI] connecting to \"%s\"...\n", WIFI_SSID);
  startLeanWifi();
  t0 = millis();
  while (!g_wifi_got_ip) {
    delay(250);
    Serial.print(".");
    if (millis() - t0 > 25000) {
      Serial.println("\n[WIFI] retry");
      esp_wifi_disconnect();
      esp_wifi_connect();
      t0 = millis();
    }
  }
  Serial.printf("\n[WIFI] connected, IP %s, RSSI %d dBm\n", g_ip_str, getWifiRssi());
  printHeap("after wifi");

  // 3) Zero-copy Helix MP3 C decoder + 2-slot PCM double-buffer (saves +6.5 KB DRAM!)
  g_hmp3     = MP3InitDecoder();
  g_inbuf    = (uint8_t*)malloc(INBUF_SIZE);
  g_slots[0] = (int16_t*)malloc(SLOT_BYTES);
  g_slots[1] = (int16_t*)malloc(SLOT_BYTES);
  printHeap("after decoder+slots");

  if (!g_hmp3 || !g_inbuf || !g_slots[0] || !g_slots[1]) {
    Serial.println("[FATAL] not enough memory for decoder/slots");
    for (;;) delay(1000);
  }

  g_audio_ready = true;
  g_pending_delta = 0;
  g_pending_toggle = false;

  printList();
  tuneWithFallback(0, +1);
}

void loop() {
  static uint32_t last_status = 0, last_led = 0;
  static uint32_t last_cbs = 0, last_cbs_ms = 0;
  uint32_t now = millis();

  // Watchdog: restart A2DP media if callbacks stall
  if (g_bt_connected) {
    uint32_t cur_cbs = g_bt_cbs;
    if (cur_cbs != last_cbs) {
      last_cbs = cur_cbs;
      last_cbs_ms = now;
    } else if (now - last_cbs_ms > 3500) {
      last_cbs_ms = now;
      Serial.println("[BT] A2DP callbacks stalled -> kicking media START");
      esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
    }
  }

  // Serial commands
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'n') g_pending_delta = +1;
    else if (c == 'p') g_pending_delta = -1;
    else if (c == ' ') g_pending_toggle = true;
    else if (c == 'l') printList();
    else if (c == 's') printStatus();
  }

  // Speaker buttons / serial: next, previous, pause
  if (g_pending_delta != 0) {
    int d = g_pending_delta;
    g_pending_delta = 0;
    g_paused = false;
    tuneWithFallback(g_station + d, d);
  }
  if (g_pending_toggle) {
    g_pending_toggle = false;
    if (!g_paused) {
      g_paused = true;
      g_stream_ok = false;
      sockClose();
      flushAudio();
      Serial.println("[RADIO] paused");
    } else {
      g_paused = false;
      Serial.println("[RADIO] resumed");
      tuneWithFallback(g_station, +1);
    }
  }

  // Zero-copy streaming: socket -> g_inbuf -> MP3Decode() directly into free slot
  bool worked = false;
  if (g_stream_ok && !g_paused && g_audio_ready && g_sock >= 0) {
    // 1. Always keep g_inbuf topped up so LwIP TCP RX drains immediately
    if (g_in_len < (int)INBUF_SIZE) {
      int got = recv(g_sock, g_inbuf + g_in_len, INBUF_SIZE - g_in_len, MSG_DONTWAIT);
      if (got > 0) {
        g_in_len += got;
        g_last_data_ms = now;
        worked = true;
      } else if (got == 0) {
        Serial.println("[NET] stream closed by server");
        g_stream_ok = false;
        sockClose();
      } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        Serial.printf("[NET] recv error errno=%d\n", errno);
        g_stream_ok = false;
        sockClose();
      }
    }

    // 2. If write slot is free and we have enough MP3 bytes, decode 1 frame directly into slot
    if (g_stream_ok && g_slot_len[g_write_slot] == 0 && g_in_len >= 512) {
      int sync = MP3FindSyncWord(g_inbuf, g_in_len);
      if (sync < 0) {
        // Keep last 1 byte in case 0xFF is split across reads
        g_inbuf[0] = g_inbuf[g_in_len - 1];
        g_in_len = 1;
      } else {
        if (sync > 0) {
          memmove(g_inbuf, g_inbuf + sync, g_in_len - sync);
          g_in_len -= sync;
        }
        if (g_in_len >= 512) {
          unsigned char* ptr = g_inbuf;
          int left = g_in_len;
          int err = MP3Decode(g_hmp3, &ptr, &left, g_slots[g_write_slot], 0);
          if (err == ERR_MP3_NONE) {
            MP3FrameInfo fi;
            MP3GetLastFrameInfo(g_hmp3, &fi);
            int consumed = g_in_len - left;
            if (consumed > 0 && left > 0) memmove(g_inbuf, ptr, left);
            g_in_len = left;

            if (fi.outputSamps > 0) {
              uint16_t outBytes = (uint16_t)(fi.outputSamps * sizeof(int16_t));
              // Expand mono -> stereo in-place if needed
              if (fi.nChans == 1 && (size_t)fi.outputSamps * 4 <= SLOT_BYTES) {
                int16_t* s = g_slots[g_write_slot];
                for (int i = fi.outputSamps - 1; i >= 0; i--) {
                  s[2 * i] = s[2 * i + 1] = s[i];
                }
                outBytes = (uint16_t)(fi.outputSamps * 4);
              }
              if (outBytes <= SLOT_BYTES) {
                g_slot_pos[g_write_slot] = 0;
                __sync_synchronize();
                g_slot_len[g_write_slot] = outBytes;
                g_write_slot ^= 1;
                g_frames_dec++;
              }
            }
            worked = true;
          } else if (err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
            // Wait for more bytes from socket
          } else {
            // Bad sync / garbage header: skip 2 bytes and resync
            memmove(g_inbuf, g_inbuf + 2, g_in_len - 2);
            g_in_len -= 2;
          }
        }
      }
    }

    if (g_stream_ok && now - g_last_data_ms > 8000) {
      Serial.println("[NET] stream stalled");
      g_stream_ok = false;
      sockClose();
    }
  }

  // Reconnect if stream dropped
  if (!g_stream_ok && !g_paused && g_audio_ready && g_wifi_got_ip) {
    static uint32_t last_try = 0;
    if (now - last_try > 1500) {
      last_try = now;
      if (++g_fail_count >= 3) { g_fail_count = 0; tuneWithFallback(g_station + 1, +1); }
      else tuneStation(g_station);
    }
  }

  if (now - last_status > 5000) { last_status = now; printStatus(); }
  if (now - last_led > 200) { last_led = now; digitalWrite(LED_PIN, g_bt_connected ? HIGH : ((now / 400) % 2)); }

  if (!worked) vTaskDelay(1);
}
