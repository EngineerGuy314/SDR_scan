/*
 * SDR_scan - the scanner
 *
 * Steps HDSDR through a range or a list of frequencies. On each one it waits
 * for HDSDR to settle, listens for audio above the threshold, and stays there
 * while the signal lasts, recording it to a file. Runs in its own thread.
 */
#ifndef SDR_SCAN_H
#define SDR_SCAN_H

#include <stddef.h>
#include <stdio.h>

#define SCAN_MAX_LIST  300      /* rows in the frequency list */
#define SCAN_MAX_STEPS 100000   /* steps in a range */
#define SCAN_MAX_MIN_RECORD_MS 10000    /* must fit in the sound history (audio.h) */
#define SCAN_NAME_MAX  128      /* bytes; the page allows 40 characters */

typedef struct {
    long long hz;               /* 0 = empty row */
    int       mode;             /* 0 = leave as is, 1 LSB, 2 USB, 3 CW, 4 FM, 5 AM */
    int       on;               /* included in the scan */
    char      name[SCAN_NAME_MAX];
} scan_entry;

typedef struct {
    int        use_list;        /* 0 = range, 1 = list */
    long long  start_hz, stop_hz, step_hz;
    int        range_mode;
    int        settle_ms;       /* after tuning, ignore audio this long */
    int        listen_ms;       /* then wait this long for a signal */
    int        hang_ms;         /* stay this long after the signal ends */
    int        max_stay_s;      /* move on after this long even with a signal; 0 = never */
    int        record;          /* save signals to files */
    int        min_record_ms;   /* ... but not signals shorter than this */
    int        nlist;
    scan_entry list[SCAN_MAX_LIST];
} scan_config;

void scan_init(const char *exe_dir);    /* call first */
int  scan_start_thread(void);
void scan_stop_thread(void);

/* Settings file, called by radio.c: one line in, all lines out. */
void scan_settings_line(const char *name, const char *value);
void scan_settings_write(FILE *f);

/* Replaces the configuration (it is copied). Returns 0, or -1 with err set. */
int  scan_set_config(const scan_config *c, char *err, size_t errsz);

int  scan_run(char *err, size_t errsz);     /* start scanning */

/* Measures how late HDSDR's sound arrives after tuning, by switching between
 * the station HDSDR is on now and a quiet frequency, and sets the settle time
 * from it. Runs in the scanner thread; scan_halt() stops it. */
int  scan_measure(char *err, size_t errsz);
void scan_halt(void);                       /* stop scanning */
void scan_skip(void);                       /* leave the current frequency now */
void scan_clear_hits(void);
int  scan_is_running(void);

char *scan_config_json(int *len);           /* malloc'd; caller frees */
void  scan_state_json(char *out, size_t outsz);

#endif
