# Version 1 — Single-ESP32 Bluetooth Internet Radio

This folder contains the **single-board** implementation: one classic ESP32 (no PSRAM required) running Wi-Fi, raw LwIP HTTP streaming, Helix MP3 decoding, and Bluetooth Classic A2DP + AVRCP all on a single chip.

## Setup

1. Copy the template secrets file:
   ```bash
   cp src/secrets.example.h src/secrets.h
   ```
2. Edit `src/secrets.h` with your Wi-Fi SSID, password, and Bluetooth speaker name (`BT_TARGET`).
3. *(Optional)* Edit `src/stations.h` to customize your radio stations (plain `http://`, 44.1 kHz MP3).
4. Build and flash with PlatformIO:
   ```bash
   pio run -t upload
   ```

## Serial Controls (`115200` baud)
- `n` — Next station
- `p` — Previous station
- `Space` — Pause / Resume
- `l` — List stations
- `s` — Print status (BT, Wi-Fi RSSI, frames decoded, underruns, free heap)

## Key Optimizations & Hardware Limits
- **Lean `esp_wifi`**: STA-only, AMPDU/AMSDU off, RAM-only storage, `ESP_COEX_PREFER_BALANCE`.
- **Zero-copy MP3 decode**: `MP3Decode()` writes directly into a 2-slot PCM double-buffer (`9.2 KB` total) with smooth fade-to-silence on underruns.
- **Hard physical limits**: Because Wi-Fi and Bluetooth Classic share **one 2.4 GHz radio** and internal DRAM (~320 KB), the compressed MP3 buffer is capped at `4 KB` (~250 ms) and TLS (`https://`) does not fit alongside A2DP. For **zero-gap daily listening**, use [`../v2-dual-esp32`](../v2-dual-esp32).
