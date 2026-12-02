// link_proto.h — framing shared by the Wi-Fi fetcher and the Bluetooth player (keep both copies identical)
//
// Physical link (UART2, 921600 8N1, hardware flow control Fetcher<-Player):
//   Wi-Fi ESP32 GPIO17 TX  ---> NodeMCU GPIO16 RX   (audio data)
//   Wi-Fi ESP32 GPIO16 RX  <--- NodeMCU GPIO17 TX   (buttons, HELLO)
//   Wi-Fi ESP32 GPIO18 CTS <--- NodeMCU GPIO18 RTS  ("my buffer is full, wait")
//   GND ----------------------- GND
//   (WROVER fetcher with PSRAM: use its GPIO26 TX / 25 RX / 27 CTS instead)
//
// Frame: 0xA5 0x5A type lenLo lenHi payload[len] sum
//   sum = 8-bit sum of type, lenLo, lenHi and payload bytes
#pragma once
#include <stdint.h>
#include <string.h>

#define LINK_BAUD        921600
#define LINK_MAGIC0      0xA5
#define LINK_MAGIC1      0x5A
#define LINK_MAX_PAYLOAD 1024

// S3 -> Node
#define LT_DATA   0x01   // MP3 bytes
#define LT_START  0x02   // new stream begins after this frame: [kbps lo][kbps hi][name...]
#define LT_IDLE   0x03   // stream stopped (paused / Wi-Fi down)

// Node -> S3
#define LT_KEY    0x10   // [key]  'N' next, 'P' prev, 'S' pause, 'R' resume
#define LT_HELLO  0x11   // node (re)booted or starving: please send LT_START for current stream

static inline uint8_t link_sum(uint8_t type, uint16_t len, const uint8_t* p) {
  uint8_t s = type + (uint8_t)(len & 0xFF) + (uint8_t)(len >> 8);
  for (uint16_t i = 0; i < len; i++) s += p[i];
  return s;
}

static inline size_t link_build_header(uint8_t* hdr, uint8_t type, uint16_t len) {
  hdr[0] = LINK_MAGIC0; hdr[1] = LINK_MAGIC1; hdr[2] = type;
  hdr[3] = (uint8_t)(len & 0xFF); hdr[4] = (uint8_t)(len >> 8);
  return 5;
}

// Incremental parser. Feed bytes; on_frame is called for every valid frame.
// DATA payload is delivered via on_data(ptr,len) in pieces as bytes arrive
// (no 1 KB copy), and only committed when the checksum matches is NOT
// possible without buffering — so DATA bytes are delivered optimistically;
// a bad checksum only costs a few corrupt MP3 bytes, which Helix resyncs on.
struct LinkParser {
  enum { S_M0, S_M1, S_TYPE, S_L0, S_L1, S_PAY, S_SUM } st = S_M0;
  uint8_t  type = 0;
  uint16_t len = 0, got = 0;
  uint8_t  sum = 0;
  uint8_t  small[128];             // payload buffer for non-DATA frames
  uint32_t badFrames = 0, frames = 0;

  // returns number of bytes consumed (always all)
  template <class OnData, class OnFrame>
  void feed(const uint8_t* b, size_t n, OnData on_data, OnFrame on_frame) {
    size_t i = 0;
    while (i < n) {
      switch (st) {
        case S_M0: if (b[i++] == LINK_MAGIC0) st = S_M1; break;
        case S_M1: { uint8_t c = b[i++]; st = c == LINK_MAGIC1 ? S_TYPE : (c == LINK_MAGIC0 ? S_M1 : S_M0); break; }
        case S_TYPE: type = b[i++]; sum = type; st = S_L0; break;
        case S_L0: len = b[i]; sum += b[i++]; st = S_L1; break;
        case S_L1:
          len |= (uint16_t)b[i] << 8; sum += b[i++]; got = 0;
          if (len > LINK_MAX_PAYLOAD || (type != LT_DATA && len > sizeof(small))) { badFrames++; st = S_M0; break; }
          st = len ? S_PAY : S_SUM;
          break;
        case S_PAY: {
          size_t take = n - i; if (take > (size_t)(len - got)) take = len - got;
          for (size_t k = 0; k < take; k++) sum += b[i + k];
          if (type == LT_DATA) on_data(b + i, take);
          else memcpy(small + got, b + i, take);
          got += take; i += take;
          if (got == len) st = S_SUM;
          break;
        }
        case S_SUM:
          if (b[i++] == sum) { frames++; if (type != LT_DATA) on_frame(type, small, len); }
          else badFrames++;
          st = S_M0;
          break;
      }
    }
  }
};
