/*
 * SDR_scan - WAV recordings (see record.h)
 */

#define __USE_MINGW_ANSI_STDIO 1
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include "record.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"

#define HEADER_BYTES   44
#define MIN_FREE_BYTES (200ULL * 1024 * 1024)   /* never fill the disk completely */
#define LEVEL_SAMPLES  (AUDIO_RATE / 20)        /* strength = loudest 50 ms */
#define CHECK_SAMPLES  (AUDIO_RATE * 5)         /* every 5 s: update header, check free space */

static char               g_dir[MAX_PATH + 32];
static HANDLE             g_file = INVALID_HANDLE_VALUE;
static unsigned long long g_samples;
static unsigned long long g_next_check;
static char               g_name[RECORD_NAME_MAX];
static char               g_mhz[24], g_time[8];     /* parts of the final name */
static double             g_sum, g_loudest;         /* mean square of the running / loudest 50 ms */
static int                g_nsum;

void record_init(const char *exe_dir)
{
    snprintf(g_dir, sizeof g_dir, "%s\\recordings", exe_dir);
}

const char *record_dir(void)
{
    CreateDirectoryA(g_dir, NULL);              /* fine if it already exists */
    return g_dir;
}

int record_is_open(void)                  { return g_file != INVALID_HANDLE_VALUE; }
unsigned long long record_length(void)    { return g_samples; }
const char *record_name(void)             { return g_name; }

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)v;         p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

/* (Re)writes the header for the current length, then returns to the end. */
static int write_header(void)
{
    unsigned char h[HEADER_BYTES];
    unsigned long data = (unsigned long)(g_samples * 2);
    LARGE_INTEGER pos;
    DWORD         done = 0;

    memcpy(h, "RIFF....WAVEfmt ", 16);
    put32(h + 4, data + HEADER_BYTES - 8);
    put32(h + 16, 16);                          /* size of the format block */
    h[20] = 1; h[21] = 0;                       /* PCM */
    h[22] = 1; h[23] = 0;                       /* mono */
    put32(h + 24, AUDIO_RATE);
    put32(h + 28, AUDIO_RATE * 2);
    h[32] = 2; h[33] = 0;                       /* bytes per sample */
    h[34] = 16; h[35] = 0;                      /* bits per sample */
    memcpy(h + 36, "data", 4);
    put32(h + 40, data);

    pos.QuadPart = 0;
    if (!SetFilePointerEx(g_file, pos, NULL, FILE_BEGIN) ||
        !WriteFile(g_file, h, sizeof h, &done, NULL) || done != sizeof h)
        return -1;
    pos.QuadPart = (LONGLONG)(HEADER_BYTES + g_samples * 2);
    return SetFilePointerEx(g_file, pos, NULL, FILE_BEGIN) ? 0 : -1;
}

static int disk_ok(char *err, size_t errsz)
{
    ULARGE_INTEGER avail;

    if (GetDiskFreeSpaceExA(g_dir, &avail, NULL, NULL) && avail.QuadPart < MIN_FREE_BYTES) {
        snprintf(err, errsz, "Not recording: less than 200 MB free on the disk");
        return 0;
    }
    return 1;
}

/* Builds g_name, e.g. "162.550_770_155310.wav"; from the second try on with
 * "_2", "_3"... because there is no date in the name to keep it unique. */
static void make_name(const char *middle, int attempt, char *path, size_t pathsz)
{
    char again[8] = "";

    if (attempt > 1)
        snprintf(again, sizeof again, "_%d", attempt);
    snprintf(g_name, sizeof g_name, "%s_%s_%s%s.wav", g_mhz, middle, g_time, again);
    snprintf(path, pathsz, "%s\\%s", g_dir, g_name);
}

int record_open(const SYSTEMTIME *when, long long hz, char *err, size_t errsz)
{
    char      path[MAX_PATH + 160];
    long long khz = (hz + 500) / 1000;
    int       i;

    g_name[0] = '\0';
    record_dir();
    if (!disk_ok(err, errsz))
        return -1;
    snprintf(g_mhz, sizeof g_mhz, "%lld.%03lld", khz / 1000, khz % 1000);
    snprintf(g_time, sizeof g_time, "%02d%02d%02d", when->wHour % 100, when->wMinute % 100, when->wSecond % 100);
    for (i = 1; i < 100; i++) {
        make_name("rec", i, path, sizeof path);
        g_file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_file != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS)
            break;
    }
    if (g_file == INVALID_HANDLE_VALUE) {
        snprintf(err, errsz, "Not recording: could not create a file in %s (error %lu)",
                 g_dir, (unsigned long)GetLastError());
        g_name[0] = '\0';
        return -1;
    }
    g_samples    = 0;
    g_next_check = CHECK_SAMPLES;
    g_sum        = g_loudest = 0.0;
    g_nsum       = 0;
    if (write_header() != 0) {
        snprintf(err, errsz, "Not recording: could not write to %s", g_dir);
        record_close(0);
        return -1;
    }
    return 0;
}

int record_write(const short *s, int n, char *err, size_t errsz)
{
    DWORD bytes = (DWORD)n * 2, done = 0;
    int   i;

    if (!WriteFile(g_file, s, bytes, &done, NULL) || done != bytes) {
        snprintf(err, errsz, "Recording stopped: writing the file failed (error %lu)",
                 (unsigned long)GetLastError());
        record_close(g_samples);
        return -1;
    }
    g_samples += (unsigned long long)n;
    for (i = 0; i < n; i++) {
        g_sum += (double)s[i] * s[i];
        if (++g_nsum == LEVEL_SAMPLES) {
            if (g_sum / LEVEL_SAMPLES > g_loudest)
                g_loudest = g_sum / LEVEL_SAMPLES;
            g_sum  = 0.0;
            g_nsum = 0;
        }
    }
    if (g_samples >= g_next_check) {            /* stays playable even after a crash */
        g_next_check = g_samples + CHECK_SAMPLES;
        write_header();
        if (!disk_ok(err, errsz)) {
            record_close(g_samples);
            return -1;
        }
    }
    return 0;
}

/* 000 (silent) to 999 (full scale), 10 per dB. */
static int strength(void)
{
    double v = g_loudest > 0.0 ? 1000.0 + 100.0 * log10(g_loudest / (32768.0 * 32768.0)) : 0.0;
    return v < 0.0 ? 0 : v > 999.0 ? 999 : (int)(v + 0.5);
}

void record_close(unsigned long long keep)
{
    char old_path[MAX_PATH + 160], old_name[RECORD_NAME_MAX], path[MAX_PATH + 160], level[8];
    int  i;

    if (g_file == INVALID_HANDLE_VALUE)
        return;
    if (keep < g_samples)
        g_samples = keep;
    write_header();                             /* leaves the position at the new end */
    SetEndOfFile(g_file);
    CloseHandle(g_file);
    g_file = INVALID_HANDLE_VALUE;

    snprintf(old_name, sizeof old_name, "%s", g_name);
    snprintf(old_path, sizeof old_path, "%s\\%s", g_dir, g_name);
    snprintf(level, sizeof level, "%03d", strength());
    for (i = 1; i < 100; i++) {
        make_name(level, i, path, sizeof path);
        if (MoveFileExA(old_path, path, 0))     /* never replaces another recording */
            return;
        if (GetLastError() != ERROR_ALREADY_EXISTS && GetLastError() != ERROR_FILE_EXISTS)
            break;
    }
    snprintf(g_name, sizeof g_name, "%s", old_name);    /* keeps its temporary name */
}
