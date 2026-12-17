/*
 * SDR_scan - audio input (see audio.h). Uses the Windows waveIn functions.
 */

#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"
#include "log.h"

#define NBUF        8
#define BUF_SAMPLES (AUDIO_RATE / 20)   /* 50 ms */
#define RETRY_MS    3000
#define STALL_MS    2000                /* no sound data this long = device gone */

static CRITICAL_SECTION g_lock;         /* protects the settings and status below */
static HANDLE           g_thread;
static volatile LONG    g_stop;
static volatile LONG    g_gen;          /* bumped when the device changes */
static char             g_device[AUDIO_NAME_MAX];
static audio_status     g_status;
static double           g_threshold = -60.0;
static int              g_loud_blocks;  /* loud blocks in a row */
static short            g_history[AUDIO_RATE * AUDIO_HISTORY_S];
static ULONGLONG        g_pos;          /* samples received; sample p is at g_history[p % size] */

static int device_name(UINT id, char *out, size_t outsz)
{
    WAVEINCAPSW caps;
    size_t      n;

    if (waveInGetDevCapsW(id, &caps, sizeof caps) != MMSYSERR_NOERROR)
        return -1;
    if (!WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, out, (int)outsz, NULL, NULL))
        return -1;
    /* Windows cuts names at 31 characters, which can leave a space at the
     * end ("CABLE Output (VB-Audio Virtual "). Drop it, so the name is the
     * same after a trip through the settings file. */
    n = strlen(out);
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
    return 0;
}

int audio_list_devices(char names[][AUDIO_NAME_MAX], int max)
{
    UINT i, count = waveInGetNumDevs();
    int  n = 0;

    for (i = 0; i < count && n < max; i++)
        if (device_name(i, names[n], AUDIO_NAME_MAX) == 0)
            n++;
    return n;
}

static void set_error(const char *msg)
{
    EnterCriticalSection(&g_lock);
    if (msg[0] && strcmp(msg, g_status.error) != 0)
        log_msg("Audio: %s", msg);      /* log changes only */
    memset(&g_status, 0, sizeof g_status);
    g_status.rms_db = g_status.peak_db = AUDIO_FLOOR_DB;
    snprintf(g_status.error, sizeof g_status.error, "%s", msg);
    LeaveCriticalSection(&g_lock);
}

static double to_db(double v)
{
    double db = v > 0.0 ? 20.0 * log10(v / 32768.0) : AUDIO_FLOOR_DB;
    return db < AUDIO_FLOOR_DB ? AUDIO_FLOOR_DB : db;
}

#define HISTORY_SIZE ((int)(sizeof g_history / sizeof g_history[0]))

/* Handles one block of new sound: history, level and signal detection. */
static void take_block(const short *s, int n)
{
    double sum = 0.0;
    int    i, peak = 0;

    if (n <= 0)
        return;
    for (i = 0; i < n; i++) {
        int a = s[i] < 0 ? -(int)s[i] : s[i];
        if (a > peak)
            peak = a;
        sum += (double)s[i] * s[i];
    }
    EnterCriticalSection(&g_lock);
    for (i = 0; i < n; i++)
        g_history[(g_pos + (ULONGLONG)i) % HISTORY_SIZE] = s[i];
    g_pos += (ULONGLONG)n;
    g_status.open     = 1;
    g_status.error[0] = '\0';
    g_status.rms_db   = to_db(sqrt(sum / n));
    g_status.peak_db  = to_db(peak);
    g_status.silent   = (peak == 0);
    if (g_status.rms_db >= g_threshold) {
        if (++g_loud_blocks >= AUDIO_LOUD_BLOCKS || g_status.signal) {
            g_status.signal        = 1;
            g_status.last_loud     = GetTickCount64();
            g_status.last_loud_pos = g_pos;
        }
    } else {
        g_loud_blocks = 0;
        if (GetTickCount64() - g_status.last_loud > AUDIO_HOLD_MS)
            g_status.signal = 0;
    }
    LeaveCriticalSection(&g_lock);
}

/* Listens to one device until told to stop, the choice changes or it fails. */
static void listen_device(const char *name, LONG gen)
{
    static short samples[NBUF][BUF_SAMPLES];
    WAVEHDR      hdr[NBUF];
    WAVEFORMATEX fmt;
    HWAVEIN      in = NULL;
    HANDLE       ev;
    MMRESULT     r;
    UINT         id, count = waveInGetNumDevs();
    char         nm[AUDIO_NAME_MAX], msg[200];
    ULONGLONG    last;
    int          i, next = 0;

    for (id = 0; id < count; id++)
        if (device_name(id, nm, sizeof nm) == 0 && strcmp(nm, name) == 0)
            break;
    if (id == count) {
        snprintf(msg, sizeof msg, "\"%s\" is not present on this PC", name);
        set_error(msg);
        return;
    }

    memset(&fmt, 0, sizeof fmt);
    fmt.wFormatTag      = WAVE_FORMAT_PCM;
    fmt.nChannels       = 1;
    fmt.nSamplesPerSec  = AUDIO_RATE;
    fmt.wBitsPerSample  = 16;
    fmt.nBlockAlign     = 2;
    fmt.nAvgBytesPerSec = AUDIO_RATE * 2;

    ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    r  = waveInOpen(&in, id, &fmt, (DWORD_PTR)ev, 0, CALLBACK_EVENT);
    if (r != MMSYSERR_NOERROR) {
        snprintf(msg, sizeof msg, "Could not open \"%s\" (error %u; check Windows microphone privacy settings)",
                 name, (unsigned)r);
        set_error(msg);
        CloseHandle(ev);
        return;
    }
    memset(hdr, 0, sizeof hdr);
    for (i = 0; i < NBUF; i++) {
        hdr[i].lpData         = (LPSTR)samples[i];
        hdr[i].dwBufferLength = sizeof samples[i];
        waveInPrepareHeader(in, &hdr[i], sizeof hdr[i]);
        waveInAddBuffer(in, &hdr[i], sizeof hdr[i]);
    }
    waveInStart(in);
    log_msg("Audio: listening to \"%s\" (%d Hz, 16-bit mono).", name, AUDIO_RATE);

    last = GetTickCount64();
    while (!g_stop && g_gen == gen) {
        WaitForSingleObject(ev, 100);
        while (hdr[next].dwFlags & WHDR_DONE) {
            take_block(samples[next], (int)(hdr[next].dwBytesRecorded / 2));
            hdr[next].dwFlags &= ~(DWORD)WHDR_DONE;
            waveInAddBuffer(in, &hdr[next], sizeof hdr[next]);
            next = (next + 1) % NBUF;
            last = GetTickCount64();
        }
        if (GetTickCount64() - last > STALL_MS) {
            set_error("The audio device stopped delivering sound");
            break;
        }
    }
    waveInReset(in);
    for (i = 0; i < NBUF; i++)
        waveInUnprepareHeader(in, &hdr[i], sizeof hdr[i]);
    waveInClose(in);
    CloseHandle(ev);
}

static DWORD WINAPI audio_thread(LPVOID arg)
{
    (void)arg;
    while (!g_stop) {
        char name[AUDIO_NAME_MAX];
        LONG gen;
        int  waited;

        EnterCriticalSection(&g_lock);
        snprintf(name, sizeof name, "%s", g_device);
        gen = g_gen;
        LeaveCriticalSection(&g_lock);

        if (name[0])
            listen_device(name, gen);
        else
            set_error("");
        for (waited = 0; waited < RETRY_MS && !g_stop && g_gen == gen; waited += 50)
            Sleep(50);
    }
    return 0;
}

int audio_start(void)
{
    InitializeCriticalSection(&g_lock);
    g_status.rms_db = g_status.peak_db = AUDIO_FLOOR_DB;
    g_thread = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
    return g_thread ? 0 : -1;
}

void audio_stop(void)
{
    InterlockedExchange(&g_stop, 1);
    if (g_thread) {
        WaitForSingleObject(g_thread, 5000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
}

void audio_set_device(const char *name)
{
    EnterCriticalSection(&g_lock);
    if (strcmp(name, g_device) != 0) {
        snprintf(g_device, sizeof g_device, "%s", name);
        InterlockedIncrement(&g_gen);
    }
    LeaveCriticalSection(&g_lock);
}

void audio_set_threshold(double db)
{
    EnterCriticalSection(&g_lock);
    g_threshold = db;
    LeaveCriticalSection(&g_lock);
}

void audio_clear_signal(void)
{
    EnterCriticalSection(&g_lock);
    g_status.signal = 0;
    g_loud_blocks   = 0;
    LeaveCriticalSection(&g_lock);
}

void audio_get_status(audio_status *st)
{
    EnterCriticalSection(&g_lock);
    *st = g_status;
    st->pos = g_pos;
    LeaveCriticalSection(&g_lock);
}

int audio_read(unsigned long long *pos, short *out, int max)
{
    int i, n;

    EnterCriticalSection(&g_lock);
    if (g_pos > HISTORY_SIZE && *pos < g_pos - HISTORY_SIZE)
        *pos = g_pos - HISTORY_SIZE;
    n = *pos >= g_pos ? 0 : g_pos - *pos > (ULONGLONG)max ? max : (int)(g_pos - *pos);
    for (i = 0; i < n; i++)
        out[i] = g_history[(*pos + (ULONGLONG)i) % HISTORY_SIZE];
    *pos += (ULONGLONG)n;
    LeaveCriticalSection(&g_lock);
    return n;
}
