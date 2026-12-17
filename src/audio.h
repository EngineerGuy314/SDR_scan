/*
 * SDR_scan - audio input (HDSDR's sound through a virtual audio cable)
 *
 * A background thread listens to the chosen Windows recording device and
 * keeps the latest level. Device names are UTF-8.
 */
#ifndef SDR_AUDIO_H
#define SDR_AUDIO_H

#include <stddef.h>

#define AUDIO_RATE        48000   /* samples per second, 16-bit mono */
#define AUDIO_HISTORY_S   30      /* seconds of sound kept for the recorder */
#define AUDIO_NAME_MAX    128
#define AUDIO_MAX_DEVICES 64
#define AUDIO_FLOOR_DB    (-100.0)
#define AUDIO_HOLD_MS     500     /* signal stays "on" this long after the last loud block */
#define AUDIO_LOUD_BLOCKS 2       /* loud 50 ms blocks in a row that make a signal (ignores clicks) */

typedef struct {
    int    open;          /* sound is arriving */
    double rms_db;        /* level of the last 50 ms, dB below full scale */
    double peak_db;
    int    silent;        /* every sample is exactly zero */
    int    signal;        /* level is (or was, within the hold time) at or above the threshold */
    unsigned long long last_loud;  /* GetTickCount64 time it was last that loud, 0 = never */
    unsigned long long pos;            /* samples received since the program started */
    unsigned long long last_loud_pos;  /* value of pos at the end of the last loud block */
    char   error[200];
} audio_status;

int  audio_start(void);
void audio_stop(void);
void audio_set_device(const char *name);        /* "" = none */
void audio_set_threshold(double db);
void audio_clear_signal(void);                  /* forget sound heard so far (after retuning) */
void audio_get_status(audio_status *st);

/* Copies sound from the history, from sample number *pos on, and moves *pos
 * along. Returns the number of samples copied, 0 if there is nothing newer.
 * If *pos is too old, continues with the oldest sound still there. */
int  audio_read(unsigned long long *pos, short *out, int max);

int  audio_list_devices(char names[][AUDIO_NAME_MAX], int max);

#endif
