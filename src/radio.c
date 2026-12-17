/*
 * SDR_scan - settings and the link to HDSDR (see radio.h)
 *
 * Two locks:
 *   g_lock      protects the configuration and the latest status.
 *   g_cat_lock  serializes every call into cat.c (one serial port), so a
 *               Tune from the page takes turns with the background reading.
 * Order when both are needed: g_cat_lock first. g_lock is never held while
 * waiting for the serial port.
 */

#define __USE_MINGW_ANSI_STDIO 1   /* %lld works with every MinGW runtime */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radio.h"
#include "cat.h"
#include "scan.h"
#include "log.h"

#define SETTINGS_FILE "sdr_scan_settings.csv"
#define POLL_MS       200
#define RETRY_MS      3000
#define ANSWER_MS     150     /* how long to wait for an answer while polling */
#define TEST_MS       500     /* ... during the link test */
#define MAX_MISSES    3       /* unanswered polls before "not answering" */

static CRITICAL_SECTION g_lock;
static CRITICAL_SECTION g_cat_lock;
static HANDLE           g_thread;
static volatile LONG    g_stop;
static volatile LONG    g_gen;      /* bumped when port or baud changes */
static char             g_settings_path[MAX_PATH + 64];

/* Configuration (g_lock) */
static char      g_port[16]  = "";
static int       g_baud      = 9600;
static char      g_audio_dev[AUDIO_NAME_MAX] = "";
static int       g_threshold = -60;         /* audio level that counts as a signal, dB */
static long long g_tune_hz   = 7200000;     /* last frequency sent */
static int       g_mode      = 0;

/* Status (g_lock) */
static int       g_open;
static int       g_answering;
static long long g_freq = -1;               /* reported by HDSDR, -1 = unknown */
static char      g_error[256];

/* ------------------------------------------------------------------ */
/* Settings file                                                       */
/* ------------------------------------------------------------------ */

static void trim(char *s)
{
    size_t n = strlen(s);
    char  *p = s;

    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
    while (*p == ' ' || *p == '\t')
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
}

static int port_ok(const char *p)
{
    size_t i, n = strlen(p);

    if (n == 0)
        return 1;                           /* none chosen */
    if (n < 4 || n > 6 || _strnicmp(p, "COM", 3) != 0)
        return 0;
    for (i = 3; i < n; i++)
        if (p[i] < '0' || p[i] > '9')
            return 0;
    return 1;
}

static int baud_ok(int b) { return b >= 300 && b <= 921600; }

/* One "name,value" per line; lines starting with # are notes. */
static void settings_load(void)
{
    FILE *f = fopen(g_settings_path, "r");
    char  line[512];

    if (!f) {
        log_msg("No settings file yet (%s); starting with defaults.", SETTINGS_FILE);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char *comma, *val;

        trim(line);
        if (line[0] == '\0' || line[0] == '#' || !(comma = strchr(line, ',')))
            continue;
        *comma = '\0';
        val = comma + 1;
        trim(line);
        trim(val);

        if (_stricmp(line, "cat_port") == 0) {
            if (port_ok(val))
                snprintf(g_port, sizeof g_port, "%.15s", val);
        } else if (_stricmp(line, "cat_baud") == 0) {
            if (baud_ok(atoi(val)))
                g_baud = atoi(val);
        } else if (_stricmp(line, "audio_input") == 0) {
            snprintf(g_audio_dev, sizeof g_audio_dev, "%.127s", val);
        } else if (_stricmp(line, "threshold_db") == 0) {
            int t = atoi(val);
            if (t >= THRESHOLD_MIN_DB && t <= THRESHOLD_MAX_DB)
                g_threshold = t;
        } else if (_stricmp(line, "tune_hz") == 0) {
            long long hz = strtoll(val, NULL, 10);
            if (hz > 0 && hz <= RADIO_MAX_HZ)
                g_tune_hz = hz;
        } else if (_stricmp(line, "mode") == 0) {
            int m = atoi(val);
            if (m >= 0 && m <= 5)
                g_mode = m;
        } else {
            scan_settings_line(line, val);
        }
    }
    fclose(f);
    log_msg("Loaded %s: CAT %s, audio \"%s\".", SETTINGS_FILE,
            g_port[0] ? g_port : "(no port chosen)", g_audio_dev);
}

/* Call with g_lock held. Writes a temporary file, then replaces the old one,
 * so a crash mid-save can't leave a half-written settings file. */
static void settings_save(void)
{
    char  tmp[MAX_PATH + 80];
    FILE *f;

    snprintf(tmp, sizeof tmp, "%s.tmp", g_settings_path);
    f = fopen(tmp, "w");
    if (!f) {
        log_msg("ERROR: could not save settings to %s", tmp);
        return;
    }
    fprintf(f, "# SDR_scan settings - saved automatically. One setting per line: name,value\n");
    fprintf(f, "cat_port,%s\n", g_port);
    fprintf(f, "cat_baud,%d\n", g_baud);
    fprintf(f, "audio_input,%s\n", g_audio_dev);
    fprintf(f, "threshold_db,%d\n", g_threshold);
    fprintf(f, "tune_hz,%lld\n", g_tune_hz);
    fprintf(f, "mode,%d\n", g_mode);
    scan_settings_write(f);
    if (fclose(f) != 0 ||
        !MoveFileExA(tmp, g_settings_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        log_msg("ERROR: could not save settings to %s (error %lu)",
                g_settings_path, (unsigned long)GetLastError());
}

/* ------------------------------------------------------------------ */
/* Background reading                                                  */
/* ------------------------------------------------------------------ */

/* "FA00007200000;" -> 7200000, or -1 if it isn't a frequency answer. */
static long long parse_freq(const char *reply)
{
    char     *end;
    long long v;

    if (strncmp(reply, "FA", 2) != 0 || reply[2] < '0' || reply[2] > '9')
        return -1;
    v = strtoll(reply + 2, &end, 10);
    return *end == ';' ? v : -1;
}

/* Call with g_lock held. Logs changes only. */
static void set_error(const char *msg)
{
    if (msg[0] && strcmp(msg, g_error) != 0)
        log_msg("CAT: %s", msg);
    snprintf(g_error, sizeof g_error, "%s", msg);
}

static void nap(int ms, LONG gen)
{
    int waited;
    for (waited = 0; waited < ms && !g_stop && g_gen == gen; waited += 20)
        Sleep(20);
}

static DWORD WINAPI link_thread(LPVOID arg)
{
    LONG open_gen = -1;
    int  misses = 0;

    (void)arg;
    while (!g_stop) {
        char      port[16], reply[64], err[256] = "";
        int       baud, r, just_opened = 0;
        long long freq = -1;
        LONG      gen;

        EnterCriticalSection(&g_lock);
        snprintf(port, sizeof port, "%s", g_port);
        baud = g_baud;
        gen  = g_gen;
        LeaveCriticalSection(&g_lock);

        EnterCriticalSection(&g_cat_lock);
        if (open_gen != gen)
            cat_close();
        open_gen = gen;
        r = 0;
        if (port[0] && !cat_is_open()) {
            r = cat_open(port, baud, err, sizeof err);
            just_opened = (r == 0);
            misses = MAX_MISSES;            /* unknown until the first answer */
        }
        if (port[0] && r == 0) {
            r = cat_ask("FA;", reply, sizeof reply, ANSWER_MS, err, sizeof err);
            if (r > 0) {
                misses = 0;
                freq   = parse_freq(reply);
            } else if (misses < MAX_MISSES) {
                misses++;
            }
        }
        EnterCriticalSection(&g_lock);
        if (g_gen == gen) {
            int answering = port[0] && cat_is_open() && misses < MAX_MISSES;

            if (just_opened)
                log_msg("CAT: %s is open.", port);
            if (answering != g_answering)
                log_msg(answering ? "CAT: HDSDR is answering." : "CAT: no answer from HDSDR.");
            g_open      = cat_is_open();
            g_answering = answering;
            if (freq >= 0 || !answering) g_freq = freq;
            set_error(r < 0 ? err : "");
        }
        LeaveCriticalSection(&g_lock);
        /* A vanished port (unplugged, pair removed) must be reopened. */
        if (r < 0 && cat_is_open() && strstr(err, "failed"))
            cat_close();
        LeaveCriticalSection(&g_cat_lock);

        nap(r < 0 ? RETRY_MS : POLL_MS, gen);
    }
    EnterCriticalSection(&g_cat_lock);
    cat_close();
    LeaveCriticalSection(&g_cat_lock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Commands from the page                                              */
/* ------------------------------------------------------------------ */

int radio_set_config(const char *port, int baud, const char *audio_dev, int threshold_db,
                     char *err, size_t errsz)
{
    if (threshold_db < THRESHOLD_MIN_DB || threshold_db > THRESHOLD_MAX_DB) {
        snprintf(err, errsz, "Invalid threshold");
        return -1;
    }
    if (!port_ok(port)) {
        snprintf(err, errsz, "\"%s\" is not a COM port name", port);
        return -1;
    }
    if (!baud_ok(baud)) {
        snprintf(err, errsz, "Invalid baud rate");
        return -1;
    }
    if (strpbrk(audio_dev, "\r\n") || strlen(audio_dev) >= AUDIO_NAME_MAX) {
        snprintf(err, errsz, "Invalid audio device name");
        return -1;
    }
    EnterCriticalSection(&g_lock);
    if (strcmp(port, g_port) != 0 || baud != g_baud) {
        snprintf(g_port, sizeof g_port, "%.15s", port);
        g_baud      = baud;
        g_open      = 0;
        g_answering = 0;
        g_freq      = -1;
        g_error[0]  = '\0';
        InterlockedIncrement(&g_gen);
    }
    snprintf(g_audio_dev, sizeof g_audio_dev, "%s", audio_dev);
    g_threshold = threshold_db;
    settings_save();
    LeaveCriticalSection(&g_lock);
    audio_set_threshold(threshold_db);
    audio_set_device(audio_dev);
    return 0;
}

int radio_tune(long long hz, int mode, long long *after, char *err, size_t errsz)
{
    char cmd[32], reply[64];
    int  r;

    *after = -1;
    EnterCriticalSection(&g_cat_lock);
    r = 0;
    if (mode > 0) {
        snprintf(cmd, sizeof cmd, "MD%d;", mode);
        r = cat_send(cmd, err, errsz);
    }
    if (r == 0) {
        snprintf(cmd, sizeof cmd, "FA%011lld;", hz);
        r = cat_send(cmd, err, errsz);
    }
    if (r == 0) {
        Sleep(100);                         /* let HDSDR retune before asking */
        if (cat_ask("FA;", reply, sizeof reply, TEST_MS, err, errsz) > 0)
            *after = parse_freq(reply);
    }
    LeaveCriticalSection(&g_cat_lock);

    if (r == 0) {
        EnterCriticalSection(&g_lock);
        g_tune_hz = hz;
        g_mode    = mode;
        if (*after >= 0)
            g_freq = *after;
        settings_save();
        LeaveCriticalSection(&g_lock);
    }
    return r;
}

void radio_save_settings(void)
{
    EnterCriticalSection(&g_lock);
    settings_save();
    LeaveCriticalSection(&g_lock);
}

int radio_scan_tune(long long hz, int mode, char *err, size_t errsz)
{
    char cmd[32];
    int  r = 0;

    EnterCriticalSection(&g_cat_lock);
    if (mode > 0) {
        snprintf(cmd, sizeof cmd, "MD%d;", mode);
        r = cat_send(cmd, err, errsz);
    }
    if (r == 0) {
        snprintf(cmd, sizeof cmd, "FA%011lld;", hz);
        r = cat_send(cmd, err, errsz);
    }
    LeaveCriticalSection(&g_cat_lock);
    return r;
}

int radio_scan_freq(long long *hz, char *err, size_t errsz)
{
    char reply[64];
    int  r;

    *hz = -1;
    EnterCriticalSection(&g_cat_lock);
    r = cat_ask("FA;", reply, sizeof reply, TEST_MS, err, errsz);
    LeaveCriticalSection(&g_cat_lock);
    if (r > 0)
        *hz = parse_freq(reply);
    if (r >= 0 && *hz < 0)
        snprintf(err, errsz, "HDSDR is not answering");
    return *hz >= 0 ? 0 : -1;
}

int radio_raw(const char *cmd, char *reply, size_t replysz, char *err, size_t errsz)
{
    int r;

    EnterCriticalSection(&g_cat_lock);
    r = cat_ask(cmd, reply, replysz, TEST_MS, err, errsz);
    LeaveCriticalSection(&g_cat_lock);
    return r;
}

char *radio_test_json(int *len, char *err, size_t errsz)
{
    static const struct { const char *cmd, *what; } steps[] = {
        { "FA;",  "Read the tuned frequency" },
        { "MD;",  "Read the mode" },
        { "SM;",  "Read the signal level (HDSDR only ever answers 0)" },
        { "IF;",  "Read the combined status" },
        { "ID;",  "Read the radio model number" },
    };
    enum { NSTEPS = sizeof steps / sizeof steps[0] };
    size_t size = 4096, o;
    char  *out = (char *)malloc(size);
    int    i;

    if (!out) {
        snprintf(err, errsz, "Out of memory");
        return NULL;
    }
    o = (size_t)snprintf(out, size, "{\"ok\":true,\"steps\":[");
    EnterCriticalSection(&g_cat_lock);
    for (i = 0; i < NSTEPS; i++) {
        char      reply[128], esc[800];
        ULONGLONG t0 = GetTickCount64();
        int       r  = cat_ask(steps[i].cmd, reply, sizeof reply, TEST_MS, err, errsz);

        if (r < 0) {
            LeaveCriticalSection(&g_cat_lock);
            free(out);
            return NULL;
        }
        log_msg("CAT test: %-5s -> %s", steps[i].cmd, r > 0 ? reply : "(no answer)");
        json_escape(reply, esc, sizeof esc);
        o += (size_t)snprintf(out + o, size - o, "%s{\"cmd\":\"%s\",\"what\":\"%s\",\"reply\":\"%.300s\",\"ms\":%lu}",
                              i ? "," : "", steps[i].cmd, steps[i].what, esc,
                              (unsigned long)(GetTickCount64() - t0));
    }
    LeaveCriticalSection(&g_cat_lock);

    o += (size_t)snprintf(out + o, size - o, "]}");
    *len = (int)o;
    return out;
}

/* ------------------------------------------------------------------ */
/* JSON for the page                                                   */
/* ------------------------------------------------------------------ */

char *radio_state_json(const char *version, const char *scan_json, int *len)
{
    size_t       size = 8192 + strlen(scan_json);
    char        *out = (char *)malloc(size), dev[800], cerr[1600], aerr[1300];
    audio_status a;

    if (!out)
        return NULL;
    audio_get_status(&a);
    json_escape(a.error, aerr, sizeof aerr);
    EnterCriticalSection(&g_lock);
    json_escape(g_audio_dev, dev, sizeof dev);
    json_escape(g_error, cerr, sizeof cerr);
    *len = snprintf(out, size,
        "{\"version\":\"%s\",\"port\":\"%s\",\"baud\":%d,\"audio_input\":\"%s\","
        "\"threshold_db\":%d,\"tune_hz\":%lld,\"mode\":%d,"
        "\"cat\":{\"open\":%s,\"answering\":%s,\"freq\":%lld,\"error\":\"%s\"},"
        "\"audio\":{\"open\":%s,\"rms_db\":%.1f,\"peak_db\":%.1f,\"silent\":%s,\"signal\":%s,\"error\":\"%s\"},\"scan\":%s}",
        version, g_port, g_baud, dev, g_threshold, g_tune_hz, g_mode,
        g_open ? "true" : "false", g_answering ? "true" : "false", g_freq, cerr,
        a.open ? "true" : "false", a.rms_db, a.peak_db, a.silent ? "true" : "false",
        a.signal ? "true" : "false", aerr, scan_json);
    LeaveCriticalSection(&g_lock);
    return out;
}

char *radio_devices_json(int *len)
{
    static char ports[CAT_MAX_PORTS][16];       /* web server thread only */
    static char devs[AUDIO_MAX_DEVICES][AUDIO_NAME_MAX];
    size_t      size = 65536, o;
    char       *out = (char *)malloc(size), esc[800];
    int         i, n;

    if (!out)
        return NULL;
    o = (size_t)snprintf(out, size, "{\"ok\":true,\"ports\":[");
    n = cat_list_ports(ports, CAT_MAX_PORTS);
    for (i = 0; i < n; i++)
        o += (size_t)snprintf(out + o, size - o, "%s\"%s\"", i ? "," : "", ports[i]);
    o += (size_t)snprintf(out + o, size - o, "],\"audio\":[");
    n = audio_list_devices(devs, AUDIO_MAX_DEVICES);
    for (i = 0; i < n; i++) {
        json_escape(devs[i], esc, sizeof esc);
        o += (size_t)snprintf(out + o, size - o, "%s\"%s\"", i ? "," : "", esc);
    }
    o += (size_t)snprintf(out + o, size - o, "]}");
    *len = (int)o;
    return out;
}

/* ------------------------------------------------------------------ */

int radio_start(const char *exe_dir)
{
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_cat_lock);
    snprintf(g_settings_path, sizeof g_settings_path, "%s\\%s", exe_dir, SETTINGS_FILE);
    settings_load();
    if (audio_start() != 0) {
        log_msg("ERROR: could not start the audio thread.");
        return -1;
    }
    audio_set_threshold(g_threshold);
    audio_set_device(g_audio_dev);
    g_thread = CreateThread(NULL, 0, link_thread, NULL, 0, NULL);
    if (!g_thread) {
        log_msg("ERROR: could not start the CAT thread.");
        audio_stop();
        return -1;
    }
    return 0;
}

void radio_stop(void)
{
    InterlockedExchange(&g_stop, 1);
    if (g_thread) {
        WaitForSingleObject(g_thread, 5000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    audio_stop();
}
