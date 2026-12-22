#pragma once

#include <stdint.h>

typedef struct {
    int frnr;
    char id[11];
    int week; int gpssec; int gpsms;
    int jahr; int monat; int tag;
    int wday;
    int std; int min; float sek;
    double lat; double lon; double alt;
    double vH; double vD; double vU;
    int k;
    int sats[4];
    double dop;
    int freq;
    unsigned short aux[4];
    double diter;
    int cfg_crc_ok;   // CFG block (frame number, serial, calibration) CRC good
} gpx_t;

extern gpx_t gpx;

// Decodes one corrected 240-byte RS92 frame into gpx. Returns 0 when the
// frame number and serial are good, non-zero otherwise.
int rs92ParseFrame(uint8_t *data, int len);

// Reads a RINEX navigation file into memory. True when it could be used.
bool rs92LoadEphemeris(const char *file);

// Whether ephemeris data is loaded: without it there is no position.
bool rs92HaveEphemeris();
