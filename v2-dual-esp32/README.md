# Version 2 — Dual-ESP32 Bridge (Gap-Free Internet Radio)

This folder splits Wi-Fi and Bluetooth Classic onto **two dedicated classic ESP32 boards** linked by a 4-wire **921600 baud UART2 bridge with hardware RTS/CTS flow control**.

## Folder Layout
- [`1_bt_player_nodemcu/`](1_bt_player_nodemcu) — **Board #1** (Bluetooth Classic A2DP/AVRCP + Helix MP3 decoder, **no Wi-Fi**).
- [`2_wifi_fetcher_esp32/`](2_wifi_fetcher_esp32) — **Board #2** (Wi-Fi HTTP/HTTPS fetcher + 107 KB internal / 1 MB PSRAM ring buffer + auto-strongest-AP scanner, **no Bluetooth**).
- [`tools/serial_capture.py`](tools/serial_capture.py) — Non-interactive Python serial logger & keystroke sender for verification and soak tests.

## Quick Setup

### 1. Flash Board #1 (Bluetooth Player)
1. Open `1_bt_player_nodemcu/src/main.cpp` and set `BT_SPEAKER_NAME` and `BT_SPEAKER_MAC` for your Bluetooth speaker.
2. Build and upload:
   ```bash
   cd 1_bt_player_nodemcu
   pio run -t upload
   ```
3. Power on your speaker and verify the 2-second test tone (`t`) and memory report (`m`) at `115200` baud.

### 2. Flash Board #2 (Wi-Fi Fetcher)
1. Copy the secrets template and add your Wi-Fi credentials:
   ```bash
   cd 2_wifi_fetcher_esp32
   cp src/secrets.example.h src/secrets.h
   ```
   Supports both `WIFI_SSID` and optional `WIFI_SSID_ALT` — automatically scans and connects to the **strongest AP (BSSID + channel)** across routers/mesh nodes!
2. *(Optional)* Customize stations in `2_wifi_fetcher_esp32/src/stations.h`.
3. Build and upload (`esp32dev` for WROOM, or `-e esp32-wrover` for PSRAM boards):
   ```bash
   pio run -e esp32dev -t upload
   ```

### 3. Wire the Two Boards (Power OFF first!)
- **WROOM fetcher**: `GPIO17 (TX) → GPIO16 (RX)`, `GPIO16 (RX) ← GPIO17 (TX)`, `GPIO18 (CTS) ← GPIO18 (RTS)`, `GND — GND`.
- **WROVER fetcher (PSRAM)**: `GPIO26 (TX) → GPIO16 (RX)`, `GPIO25 (RX) ← GPIO17 (TX)`, `GPIO27 (CTS) ← GPIO18 (RTS)`, `GND — GND`.
- **Single-USB power**: You may link `VIN (5V) ↔ VIN (5V)` **only when a single USB cable powers the pair**. Never connect `VIN` while both boards are plugged into USB.
