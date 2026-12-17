/*
 * SDR_scan - settings and the link to HDSDR
 *
 * Holds the configuration (saved in sdr_scan_settings.csv next to the .exe)
 * and runs a background thread that keeps the CAT port open and reads back
 * HDSDR's frequency.
 */
#ifndef SDR_RADIO_H
#define SDR_RADIO_H

#include <stddef.h>
#include "audio.h"

#define THRESHOLD_MIN_DB (-80)
#define THRESHOLD_MAX_DB 0
#define RADIO_MAX_HZ 99999999999LL   /* 11 digits in the CAT command */

int  radio_start(const char *exe_dir);
void radio_stop(void);

/* These return malloc'd JSON (caller frees), length in *len; NULL = no memory. */
char *radio_state_json(const char *version, const char *scan_json, int *len);
char *radio_devices_json(int *len);          /* COM ports and audio inputs on this PC */

/* Changes and saves the connection settings. Returns 0, or -1 with err set. */
int  radio_set_config(const char *port, int baud, const char *audio_dev, int threshold_db,
                      char *err, size_t errsz);

/* Tunes HDSDR. mode: 0 = leave as is, 1 LSB, 2 USB, 3 CW, 4 FM, 5 AM.
 * *after = the frequency HDSDR reports afterwards, or -1 if it doesn't. */
int  radio_tune(long long hz, int mode, long long *after, char *err, size_t errsz);

/* Saves all settings, the scanner's included. */
void radio_save_settings(void);

/* For the scanner: tune without saving it as the last typed frequency, and
 * ask HDSDR where it is. Return 0, or -1 with err set. */
int  radio_scan_tune(long long hz, int mode, char *err, size_t errsz);
int  radio_scan_freq(long long *hz, char *err, size_t errsz);

/* Asks HDSDR a fixed set of harmless read commands and reports every answer. */
char *radio_test_json(int *len, char *err, size_t errsz);

/* Sends one typed-in command. Returns answer length, 0 = no answer, -1 = error. */
int  radio_raw(const char *cmd, char *reply, size_t replysz, char *err, size_t errsz);

#endif
