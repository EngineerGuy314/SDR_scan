/*
 * SDR_scan - WAV recordings (16-bit mono), one file per signal
 *
 * Files go to the "recordings" folder next to the .exe and are named
 * <MHz>_<strength>_<hhmmss>.wav, for example 162.550_770_155310.wav
 *
 * Strength is the loudest 50 ms of the recording, as 1000 + 10 x dB below
 * full scale: 770 = -23.0 dB, 10 more = 1 dB louder. (HDSDR does not report
 * its real signal level.) It is only known at the end, so the file is called
 * <MHz>_rec_<hhmmss>.wav until it is finished.
 * Used by the scanner thread only (one file at a time).
 */
#ifndef SDR_RECORD_H
#define SDR_RECORD_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>

#define RECORD_NAME_MAX 96

void        record_init(const char *exe_dir);
const char *record_dir(void);           /* creates the folder if needed */

/* Starts a file. Returns 0, or -1 with err set. */
int  record_open(const SYSTEMTIME *when, long long hz, char *err, size_t errsz);
int  record_is_open(void);

/* Adds samples. On -1 (err set) the file has been closed; what was written
 * before the problem stays playable. */
int  record_write(const short *s, int n, char *err, size_t errsz);

/* Samples written to the current file so far. */
unsigned long long record_length(void);

/* Name of the current file, or of the last one once it is closed. */
const char *record_name(void);

/* Finishes the file, gives it its final name, keeping at most `keep` samples (cuts silence at the end). */
void record_close(unsigned long long keep);

#endif
