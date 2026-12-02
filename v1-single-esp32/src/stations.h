#pragma once

struct RadioStation {
  const char* name;
  const char* url;
};

// Verified live plain-HTTP 44.1 kHz stereo MP3 Jordan radio streams
static const RadioStation JORDAN_STATIONS[] = {
    {"Radio Hala",     "http://hala-alrayamedia.radioca.st/;"},
    {"Play 99.5 FM",   "http://play995.radioca.st/stream"},
    {"Mazaj FM",       "http://mazajfm.ice.infomaniak.ch/mazajfm-192.mp3"},
    {"Radio Dahab",    "http://dahab.ice.infomaniak.ch/dahab-192.mp3"},
    {"Noon FM 103.1",  "http://radionoon.radioca.st/;"},
    {"Nai FM 101.5",   "http://naifm.radioca.st/;"},
    {"Jeish FM 107.9", "http://jeishfm-alrayamedia.radioca.st/;"},
    {"Bliss 104.3 FM", "http://bliss1-alrayamedia.radioca.st/;"},
    {"Alnas FM",       "http://stream.zeno.fm/yawenmfp64zuv"},
};

static const int NUM_STATIONS = sizeof(JORDAN_STATIONS) / sizeof(JORDAN_STATIONS[0]);
