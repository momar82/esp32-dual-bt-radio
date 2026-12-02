<div align="center">

![ESP32 Dual BT Radio Banner](docs/images/hero-banner.png)

# 📻 ESP32 Dual BT Radio

### Stream Live Internet Radio Over Wi-Fi Directly to Any Bluetooth Speaker — Zero Gaps, Controlled by the Speaker's Own Buttons

[![PlatformIO](https://img.shields.io/badge/PlatformIO-espressif32%406.9.0-FF7F00?style=for-the-badge&logo=platformio&logoColor=white)](https://platformio.org/)
[![ESP32](https://img.shields.io/badge/Hardware-Dual%20ESP32-E7352C?style=for-the-badge&logo=espressif&logoColor=white)](https://www.espressif.com/)
[![Bluetooth A2DP](https://img.shields.io/badge/Bluetooth-A2DP%20%2B%20AVRCP-0082FC?style=for-the-badge&logo=bluetooth&logoColor=white)](#)
[![UART Bridge](https://img.shields.io/badge/Link-921600%20baud%20RTS%2FCTS-7C3AED?style=for-the-badge)](#)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-10B981?style=for-the-badge)](LICENSE)

[Overview](#-the-main-idea) • [Why Two ESP32s?](#-why-two-esp32s-the-breakthrough-idea) • [V1 Single ESP32](#-version-1--single-esp32-v1-single-esp32) • [V2 Dual ESP32](#-version-2--dual-esp32-bridge-v2-dual-esp32) • [Wiring](#-wiring-guide-v2) • [Flowcharts](#-system-flowcharts) • [Edit Stations](#-how-to-add-edit-or-remove-radio-stations) • [Benchmarks](#-verified-benchmarks)

</div>

---

## 🎯 The Main Idea

Turn **any inexpensive Bluetooth speaker** (such as a vintage-style MEIER MD-1317BT / `BT-888`) into a standalone **Wi-Fi Internet Radio** — with:

- **No smartphone or app required** — power it on and music starts playing automatically.
- **No external DAC, amplifier, or speaker soldering** — audio streams wirelessly over **Bluetooth Classic A2DP**.
- **Native physical button control** — press **Next**, **Previous**, or **Play/Pause** directly on the Bluetooth speaker (**AVRCP**) to switch live radio stations!
- **9 pre-configured live Jordan FM MP3 streams** — and trivial 1-file editing to add stations from anywhere in the world.

This repository includes **both complete, ready-to-flash versions** so you can learn from the single-board evolution or jump straight to the rock-solid dual-board architecture:

| Folder | Architecture | Best For |
|---|---|---|
| [`v1-single-esp32/`](v1-single-esp32) | **1 × ESP32** (Wi-Fi + BT Classic on one chip) | Minimal hardware, learning ESP32 coexistence limits |
| [`v2-dual-esp32/`](v2-dual-esp32) | **2 × ESP32** (Dedicated Wi-Fi + Dedicated BT via 921600 UART RTS/CTS) | **Daily gap-free listening** (~10+ s buffer, HTTP + HTTPS, 0 underruns) |

---

## 💡 Why Two ESP32s? (The Breakthrough Idea)

Anyone who has tried building a **Wi-Fi → Bluetooth Classic A2DP** audio streamer on a single classic ESP32 hits the same brick wall: **stuttering, audio gaps, and random Bluetooth stalls.**

Why? Because a classic ESP32 has **only one 2.4 GHz radio** shared between Wi-Fi and Bluetooth Classic via time-division coexistence, AND loading both stacks consumes almost all ~320 KB of internal DRAM — leaving barely **4 KB (~0.25 seconds)** for MP3 buffering and zero room for HTTPS/TLS.

![V1 Single ESP32 vs V2 Dual ESP32 Architecture](docs/images/v1-vs-v2-architecture.png)

### Our Solution: Hardware-Flow-Controlled Dual-ESP32 Bridge

Instead of fighting a losing battle with single-radio coexistence, **Version 2 splits the job across two cheap (~$4) classic ESP32 boards**:

1. **Board #2 (Wi-Fi Fetcher)** never compiles or loads Bluetooth — freeing the entire BT controller memory and keeping the Wi-Fi radio 100% awake (`WiFi.setSleep(false)`). It gets a **107 KB ring buffer in internal RAM** (or **1 MB on a WROVER** with PSRAM), supports **both HTTP and HTTPS**, and automatically scans and locks onto the **strongest Wi-Fi AP (BSSID + channel)** across multiple routers or mesh nodes.
2. **Board #1 (Bluetooth Player)** never compiles or loads Wi-Fi/LwIP — dedicating 100% of its 2.4 GHz radio to Bluetooth Classic A2DP + AVRCP and gaining a **56 KB MP3 ring buffer** on a standard no-PSRAM NodeMCU-32S.
3. **4-Wire UART2 Bridge (`921600 baud` + Hardware `RTS/CTS`)**: Compressed MP3 frames flow from Board #2 → Board #1 with zero packet drops. Whenever Board #1's ring buffer is full, its hardware **RTS** line automatically pauses Board #2's **CTS** transmitter — zero polling, zero buffer overflows, zero audio gaps.

### Side-by-Side Comparison

| Feature | V1: Single ESP32 | V2: Dual ESP32 Bridge |
|---|---|---|
| **2.4 GHz Radio** | Shared Wi-Fi + BT Classic (`esp_coex`) | **100% isolated radios** (zero contention) |
| **Total Compressed Buffer** | `4 KB` (~0.25 s) + `9.2 KB` PCM (~52 ms) | **`107 KB` + `56 KB` = `163 KB` (~10.3 s @ 128 kbps)** *(or 1.05 MB with WROVER)* |
| **HTTPS / TLS Streams** | ❌ Not enough RAM | ✅ Supported (`WiFiClientSecure` + automatic heap reserve) |
| **Multi-AP / Strongest Wi-Fi** | Single SSID | ✅ Auto-scans `WIFI_SSID` & `WIFI_SSID_ALT` and locks onto strongest BSSID |
| **High-Bitrate 256 kbps Streams** | Prone to gaps | ✅ **0 underruns** verified |
| **Speaker Buttons (AVRCP)** | Next / Prev / Play-Pause | Next / Prev / Play-Pause (instant local mute + UART relay) |
| **Hardware Needed** | 1 × ESP32 | 2 × classic ESP32 + 4 short jumper wires |

---

## 🔧 Hardware Requirements

### For Version 2 (Recommended)
- **Board #1 (Bluetooth Player)**: 1 × Classic ESP32 (e.g., **NodeMCU-32S** / ESP32-D0WDQ6). *Must be classic ESP32 — ESP32-S3/C3/C6 do not support Bluetooth Classic A2DP.*
- **Board #2 (Wi-Fi Fetcher)**: 1 × Classic ESP32 (e.g., **ESP32-WROOM-32 DevKit** for 107 KB buffer, or **ESP32-WROVER** with PSRAM for 1 MB buffer).
- **4 short female-to-female jumper wires** (≤ 20 cm recommended for clean 921600 baud signaling).
- **Any Bluetooth Classic speaker** supporting A2DP + AVRCP (tested with MEIER MD-1317BT / `BT-888`).
- **Power**: Two USB cables (for simultaneous debugging), or **one 5 V / ≥ 1 A USB supply** powering both boards via `VIN ↔ VIN` (see safety rules below).

---

## 🧩 Version 1 — Single ESP32 (`v1-single-esp32/`)

Version 1 pushes a single no-PSRAM ESP32 to its absolute physical limit:

- **Lean ESP-IDF Wi-Fi**: Minimal RX/TX buffers, AMPDU/AMSDU disabled, RAM-only storage, `ESP_COEX_PREFER_BALANCE`.
- **Raw LwIP BSD Socket HTTP/1.0 Client**: Avoids Arduino `HTTPClient` overhead, follows up to 5 redirects (including relative paths), and paces TCP via `SO_RCVBUF = 4380`.
- **Zero-Copy Helix MP3 Decoder**: `MP3Decode()` writes directly into a 2-slot PCM double-buffer (`2 × 4,608 B`) with smooth exponential fade-to-silence on underruns so gaps don't click.
- **Custom `RadioA2DPSource`**: Overrides `is_valid_cod_service()` and `filter_inquiry_scan_result()` to connect cleanly to budget Bluetooth speakers with non-standard Class-of-Device flags, plus a callback-stall watchdog.

### V1 Known Limitations
- **Radio contention**: Wi-Fi beacons, TCP retransmits, and station switches compete directly with Bluetooth A2DP packets on the single shared antenna.
- **Tiny jitter cushion**: Only ~250–300 ms of total buffer fits in internal RAM when both stacks are active.
- **HTTP only**: `https://` streams cannot run alongside Bluetooth Classic on a no-PSRAM ESP32.

### V1 Quick Start
```bash
cd v1-single-esp32
cp src/secrets.example.h src/secrets.h
# Edit src/secrets.h -> set WIFI_SSID, WIFI_PASS, and BT_TARGET
pio run -t upload
```

---

## 🚀 Version 2 — Dual ESP32 Bridge (`v2-dual-esp32/`)

### Repository Structure
```text
esp32-dual-bt-radio/
├── docs/images/                      # Colorful architecture & wiring diagrams
├── v1-single-esp32/                  # Complete single-board version
│   ├── platformio.ini
│   └── src/
│       ├── main.cpp
│       ├── secrets.example.h         # Copy -> secrets.h
│       └── stations.h
└── v2-dual-esp32/                    # Complete two-board bridge version (Recommended)
    ├── 1_bt_player_nodemcu/          # Board #1: Bluetooth Classic A2DP/AVRCP + Helix MP3
    │   ├── platformio.ini
    │   └── src/{main.cpp, link_proto.h}
    ├── 2_wifi_fetcher_esp32/         # Board #2: Wi-Fi HTTP(S) + Auto-Best AP + Ring Buffer
    │   ├── platformio.ini
    │   └── src/{main.cpp, link_proto.h, secrets.example.h, stations.h}
    └── tools/
        └── serial_capture.py         # Non-interactive serial logger & test runner
```

### Step 1 — Configure & Flash Board #1 (Bluetooth Player)
1. Open [`v2-dual-esp32/1_bt_player_nodemcu/src/main.cpp`](v2-dual-esp32/1_bt_player_nodemcu/src/main.cpp) and set your Bluetooth speaker's name and MAC address near lines 39–40:
   ```cpp
   static const char* BT_SPEAKER_NAME   = "BT-888";
   static uint8_t     BT_SPEAKER_MAC[6] = {0x41, 0x42, 0x59, 0x20, 0x5F, 0x36};
   ```
2. Flash Board #1 (keep Board #2 unwired):
   ```bash
   cd v2-dual-esp32/1_bt_player_nodemcu
   pio run -t upload
   ```
3. Turn on your speaker and verify standalone operation at `115200` baud:
   - Press **`t`** in Serial Monitor → hear a **2-second confirmation tone** on the Bluetooth speaker.
   - Press **`m`** → check MP3 ring size (`≥ 32 KB`, typically **`56,320 B`**) and stack margins.
   - Press **Next**, **Prev**, and **Play/Pause** on the speaker → confirm `[KEY] 0x4B / 0x4C / 0x44` logs.

### Step 2 — Configure & Flash Board #2 (Wi-Fi Fetcher)
1. Create your local `secrets.h` (never committed to Git):
   ```bash
   cd v2-dual-esp32/2_wifi_fetcher_esp32
   cp src/secrets.example.h src/secrets.h
   ```
   Edit `src/secrets.h`:
   ```cpp
   #pragma once
   #define WIFI_SSID     "YourPrimaryWiFi"
   #define WIFI_SSID_ALT "YourSecondWiFi"   // Optional: auto-switches to strongest AP!
   #define WIFI_PASS     "YourWiFiPassword"
   ```
2. *(Optional)* Edit [`v2-dual-esp32/2_wifi_fetcher_esp32/src/stations.h`](v2-dual-esp32/2_wifi_fetcher_esp32/src/stations.h) to customize your radio stations.
3. Flash Board #2:
   ```bash
   # Standard ESP32-WROOM-32 (no PSRAM):
   pio run -e esp32dev -t upload

   # ESP32-WROVER (with PSRAM -> 1 MB ring buffer):
   pio run -e esp32-wrover -t upload
   ```
4. **Standalone stream test (before wiring)**: When Board #1 isn't attached, Board #2 automatically runs a built-in **virtual real-time MP3 frame player** that reports bitrate, sample rate (`44100 Hz`), and underruns every 5 seconds! Press `1`–`9` in Serial Monitor to verify each station.

---

## 🔌 Wiring Guide (V2)

> **⚠️ Power BOTH boards OFF before wiring!** Keep jumper wires short (**≤ 20 cm**) for clean 921600 baud signaling.

![Dual ESP32 Wiring Diagram](docs/images/wiring-diagram.svg)

### Standard WROOM-32 Fetcher (`PSRAM = 0 KB`)

| Board #2: Wi-Fi ESP32 DevKit | Direction | Board #1: NodeMCU-32S (BT Player) | Signal |
|---|:---:|---|---|
| **GPIO 17 (`TX2`)** | ➔ | **GPIO 16 (`RX2`)** | Framed MP3 audio data |
| **GPIO 16 (`RX2`)** | ⬅ | **GPIO 17 (`TX2`)** | Speaker buttons (`KEY`) & `HELLO` |
| **GPIO 18 (`CTS`)** | ⬅ | **GPIO 18 (`RTS`)** | Hardware flow control ("pause when full") |
| **GND** | ━━ | **GND** | Common ground *(mandatory)* |

*(If Board #2 is an **ESP32-WROVER with PSRAM**, the firmware automatically moves UART2 off GPIO 16/17 onto **GPIO 26 TX → 16**, **GPIO 25 RX ← 17**, **GPIO 27 CTS ← 18**.)*

### ⚡ Powering Both Boards From ONE USB Cable (`VIN ↔ VIN`)

| Setup | Connect `VIN (5V)` ↔ `VIN (5V)`? | Safety |
|---|:---:|---|
| **1 USB cable total** (plugged into ONE board; the other board has **no USB**) | **YES** (`VIN ↔ VIN` + `GND ↔ GND`) | ✅ Safe — ideal for standalone radio enclosure (use ≥ 1 A 5 V adapter) |
| **2 USB cables** (both boards plugged into your computer at once) | **NO — remove the `VIN` jumper!** | ❌ Never connect `VIN ↔ VIN` while both boards have USB plugged in |

---

## 🗺️ System Flowcharts

### 1. End-to-End Audio & Control Pipeline

```mermaid
flowchart LR
    subgraph NET["Internet Radio Servers"]
        S["HTTP / HTTPS MP3 Streams<br/>(44.1 kHz, 128–256 kbps)"]
    end

    subgraph B2["Board #2: Wi-Fi ESP32 (No BT)"]
        W["Wi-Fi STA<br/>Auto-Strongest AP"]
        R2["107 KB Ring Buffer<br/>(1 MB on WROVER)"]
        TX["UART2 TX Framing<br/>0xA5 0x5A + Checksum"]
    end

    subgraph B1["Board #1: NodeMCU-32S (No Wi-Fi)"]
        RX["UART2 RX Parser<br/>Hardware RTS Control"]
        R1["56 KB MP3 Ring Buffer"]
        DEC["Helix MP3 Decoder<br/>2-Slot PCM Double Buffer"]
        BT["Bluetooth Classic<br/>A2DP Source + AVRCP"]
    end

    subgraph SPK["Bluetooth Speaker (e.g. BT-888)"]
        AUDIO["🔊 Gap-Free Stereo Audio"]
        BTN["⏮ Prev | ⏯ Play/Pause | ⏭ Next"]
    end

    S -->|"TCP / TLS"| W --> R2 --> TX
    TX -->|"GPIO17 TX -> GPIO16 RX<br/>921600 baud MP3 Frames"| RX
    RX -.->|"GPIO18 RTS -> GPIO18 CTS<br/>Pause when Ring Full"| TX
    RX --> R1 --> DEC --> BT
    BT -->|"A2DP SBC Audio"| AUDIO
    BTN -->|"AVRCP Key Event"| BT
    BT -->|"GPIO17 TX -> GPIO16 RX<br/>LT_KEY (N / P / S / R)"| W
```

### 2. Real-Time Backpressure & Speaker Button Sequence

```mermaid
sequenceDiagram
    autonumber
    participant Spk as 🔊 BT Speaker
    participant B1 as 🟦 Board #1 (BT Player)
    participant B2 as 🟩 Board #2 (Wi-Fi Fetcher)
    participant Net as 🌐 Radio Stream

    B1->>B2: LT_HELLO (boot / ready)
    B2->>Net: HTTP(S) GET current station
    Net-->>B2: MP3 stream bytes
    B2->>B1: LT_START (kbps + station name)
    loop Continuous Gap-Free Playback
        B2->>B1: LT_DATA (1024 B MP3 chunks @ 921600 baud)
        B1->>Spk: Decoded 44.1 kHz PCM -> A2DP SBC
        Note over B1,B2: When B1 56 KB ring fills, UART RX FIFO hits 100/128 B
        B1-->>B2: Hardware RTS HIGH (CTS pauses B2 TX — zero drops!)
    end
    Spk->>B1: AVRCP Next Button (0x4B)
    Note over B1: Instant mute + flush ring + discard old DATA
    B1->>B2: LT_KEY ('N')
    B2->>Net: Close old stream & open Next station
    B2->>B1: LT_START (new station)
    B2->>B1: LT_DATA (new station MP3 bytes)
    B1->>Spk: Confirmation beep + smooth playback (~2–3 s)
```

### 3. Auto-Strongest Wi-Fi AP Selection & Failover

```mermaid
flowchart TD
    A["Boot / Disconnect > 12s / Weak-Signal Stall"] --> B["WiFi.scanNetworks()"]
    B --> C{"Scan all visible APs matching<br/>WIFI_SSID or WIFI_SSID_ALT"}
    C -->|"Candidates found"| D["Compare RSSI across ALL BSSIDs & Channels<br/>(handles multi-AP mesh & 2 routers)"]
    D --> E["Lock onto Highest-RSSI AP<br/>WiFi.begin(bestSsid, pass, bestChan, bestBssid)"]
    C -->|"None visible"| F["Fallback WiFi.begin(WIFI_SSID, pass)"]
    E --> G["Free scan memory (WiFi.scanDelete)<br/>Stream smoothly at max signal"]
    F --> G
```

---

## 🎛️ How to Add, Edit, or Remove Radio Stations

You can customize the station list in **one single header file** (no other code changes required!):

- **For Version 2 (Dual ESP32)**: edit [`v2-dual-esp32/2_wifi_fetcher_esp32/src/stations.h`](v2-dual-esp32/2_wifi_fetcher_esp32/src/stations.h) and reflash **Board #2 only**.
- **For Version 1 (Single ESP32)**: edit [`v1-single-esp32/src/stations.h`](v1-single-esp32/src/stations.h) and reflash.

### Station Format (`v2-dual-esp32/2_wifi_fetcher_esp32/src/stations.h`)

```cpp
struct Station {
  const char* name;   // Shown in serial logs (max ~45 chars)
  const char* url;    // Direct HTTP or HTTPS MP3 stream URL
  uint16_t kbps;      // Nominal bitrate (used for buffer-seconds telemetry)
};

static const Station STATIONS[] = {
  {"Play 99.5 FM",   "http://play995.radioca.st/stream",                 128},
  {"Noon FM 103.1",  "http://radionoon.radioca.st/;",                    128},
  {"Alnas FM",       "http://stream.zeno.fm/yawenmfp64zuv",              128},
  {"Radio Hala",     "http://hala-alrayamedia.radioca.st/;",             160},
  {"Jeish FM 107.9", "http://jeishfm-alrayamedia.radioca.st/;",          160},
  {"Mazaj FM",       "http://mazajfm.ice.infomaniak.ch/mazajfm-192.mp3", 192},
  {"Radio Dahab",    "http://dahab.ice.infomaniak.ch/dahab-192.mp3",     192},
  {"Nai FM 101.5",   "http://naifm.radioca.st/;",                        192},
  {"Bliss 104.3 FM", "http://bliss1-alrayamedia.radioca.st/;",           256},
};
```

### Quick Rules for Editing Stations
1. **Add a station**: Add a new `{ "Station Name", "http://...", 128 },` line anywhere inside `STATIONS[]`. `STATION_COUNT` updates automatically!
2. **Remove a station**: Delete or comment out (`//`) its line.
3. **Reorder stations**: Move your favorite station to the **first line** — that's the station played automatically on boot.
4. **Audio format requirement**: Streams must be **MP3 at `44.1 kHz`** (standard Bluetooth A2DP rate; mono or stereo both work — mono is automatically expanded to stereo). Avoid AAC-only or 12/22/48 kHz streams, which will play at the wrong pitch.
5. **Test any new URL in 10 seconds**: Flash Board #2 without Board #1 attached and watch Serial Monitor (`115200` baud) — the built-in tester prints:
   ```text
   [TEST alone] played 15 s | MPEG-1 L3 128 kbps 44100 Hz stereo (OK for node) | underruns 0 | junk bytes 0
   ```
   *(If a stream is not `44100 Hz`, it immediately flags `(!! node expects 44100 Hz)`!)*
6. **Where to find stream URLs**: Search [radio-browser.info](https://www.radio-browser.info/) and filter by codec = `MP3`.

---

## 📊 Verified Benchmarks

Measured on real hardware (**NodeMCU-32S `ESP32-D0WDQ6`** + **ESP32-WROOM-32 `ESP32-D0WD-V3`**, no PSRAM, MEIER `BT-888` speaker):

### Memory & Buffer Footprint
- **Board #1 (Bluetooth Player)**: Flash `36.3%` (1.14 MB), MP3 Ring = **`56,320 B`** (~3.5 s @ 128 kbps), `minEver` heap `16,232 B`, stack margins `link 2512` / `loop 4028`.
- **Board #2 (Wi-Fi Fetcher)**: Flash `28.4%` (894 KB), MP3 Ring = **`107 KB`** (~6.8 s @ 128 kbps), `minEver` heap `52,504 B`, stack margins `net 6436` / `tx 2640` / `loop 6236`.
- **Auto-Strongest AP Gain**: On a multi-AP `"Home 2"` mesh, locking onto the strongest BSSID jumped RSSI from `-81 dBm` (5 underruns/min) to **`-41 dBm` (0 underruns across all 9 stations)**.

### Standalone 9-Station Verification (`v2-dual-esp32`)

| # | Station | Bitrate & Format | Tested Duration | Underruns | Junk Bytes | Status |
|---|---|---|---:|---:|---:|:---:|
| 1 | Play 99.5 FM | MPEG-1 L3 · 128 kbps · 44.1 kHz Stereo | 58 s | 0 | 0 | ✅ PASS |
| 2 | Noon FM 103.1 | MPEG-1 L3 · 128 kbps · 44.1 kHz Stereo | 63 s | 0 | 0 | ✅ PASS |
| 3 | Alnas FM | MPEG-1 L3 · 128 kbps · 44.1 kHz Stereo | 62 s | 0 | 0 | ✅ PASS |
| 4 | Radio Hala | MPEG-1 L3 · 160 kbps · 44.1 kHz Stereo | 61 s | 0 | 0 | ✅ PASS |
| 5 | Jeish FM 107.9 | MPEG-1 L3 · 160 kbps · 44.1 kHz Stereo | 60 s | 0 | 0 | ✅ PASS |
| 6 | Mazaj FM | MPEG-1 L3 · 192 kbps · 44.1 kHz Stereo | 60 s | 0 | 0 | ✅ PASS |
| 7 | Radio Dahab | MPEG-1 L3 · 192 kbps · 44.1 kHz Stereo | 62 s | 0 | 0 | ✅ PASS |
| 8 | Nai FM 101.5 | MPEG-1 L3 · 192 kbps · 44.1 kHz Stereo | 63 s | 0 | 0 | ✅ PASS |
| 9 | Bliss 104.3 FM | MPEG-1 L3 · 256 kbps · 44.1 kHz Stereo | 67 s | 0 | 0 | ✅ PASS |

---

## 🛠️ Troubleshooting

| Symptom | Likely Cause & Fix |
|---|---|
| Upload says `Failed to connect` | Hold **BOOT**, tap **EN/RST**, release **BOOT**, and keep `upload_speed = 115200`. |
| Stuck at `[BT] waiting for BT-888 media` | Power-cycle the speaker, put it in pairing mode within 1 m, and verify `BT_SPEAKER_NAME` / `BT_SPEAKER_MAC` in Board #1 `main.cpp`. |
| Board #1 never receives `[LINK] START` | TX/RX swapped or `GND` missing — verify `17 → 16`, `16 ← 17`, `GND — GND`. |
| `link bad=` counter increasing | Jumper wires too long or loose. Shorten wires (≤ 20 cm), or lower `LINK_BAUD` from `921600` to `460800` in **both** `link_proto.h` files. |
| Audio buffers drop (`reb+ > 0`) | Check the `GPIO 18 ↔ GPIO 18` CTS/RTS wire and check Wi-Fi RSSI (target better than `-75 dBm`). |
| Speaker buttons do nothing | Check the return wire: NodeMCU **GPIO 17 (TX)** → Wi-Fi ESP32 **GPIO 16 (RX)**. |
| Compile error `Missing src/secrets.h` | Run `cp src/secrets.example.h src/secrets.h` and fill in your Wi-Fi credentials. |

---

## 👤 Author & Credits

- **Author**: Dr. Mohammed Salameh — GitHub [@momar82](https://github.com/momar82) · 📧 `m.omar82@gmail.com`
- **Libraries**:
  - [pschatzmann/ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) (`v1.8.12`, Apache-2.0)
  - [pschatzmann/arduino-libhelix](https://github.com/pschatzmann/arduino-libhelix) (`v0.9.4`, GPL-3.0)
- **License**: Copyright © 2026 Dr. Mohammed Salameh. Released under the [GNU General Public License v3.0 (GPL-3.0)](LICENSE).
