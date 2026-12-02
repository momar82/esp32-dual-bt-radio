// stations.h — Jordan radio station list (lives on the S3 fetcher)
//
// Paste the 9 verified plain-HTTP URLs from your existing
//   esp32_radio/src/stations.h
// into the url fields below. Any entry whose url does not start with
// "http://" or "https://" is skipped automatically, so it still runs while
// some are blank. HTTPS works here (the S3 has PSRAM), so https:// streams are OK.
//
// kbps is used only for the "buffer = N ms" telemetry and for the
// low-bitrate-first ordering advice; it does not affect decoding.

#pragma once

struct Station {
  const char* name;
  const char* url;
  uint16_t kbps;
};

// Lower-bitrate stations first: each switch starts there, and they use
// less Wi-Fi airtime, which directly reduces BT/Wi-Fi radio contention.
static const Station STATIONS[] = {
  {"Play 99.5 FM",   "http://play995.radioca.st/stream",               128},
  {"Noon FM 103.1",  "http://radionoon.radioca.st/;",                  128},
  {"Alnas FM",       "http://stream.zeno.fm/yawenmfp64zuv",            128},
  {"Radio Hala",     "http://hala-alrayamedia.radioca.st/;",           160},
  {"Jeish FM 107.9", "http://jeishfm-alrayamedia.radioca.st/;",        160},
  {"Mazaj FM",       "http://mazajfm.ice.infomaniak.ch/mazajfm-192.mp3", 192},
  {"Radio Dahab",    "http://dahab.ice.infomaniak.ch/dahab-192.mp3",   192},
  {"Nai FM 101.5",   "http://naifm.radioca.st/;",                      192},
  {"Bliss 104.3 FM", "http://bliss1-alrayamedia.radioca.st/;",         256},  // heaviest: most likely to gap
};

static const int STATION_COUNT = sizeof(STATIONS) / sizeof(STATIONS[0]);
