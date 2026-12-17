/*
 * SDR_scan - the scanner (see scan.h)
 *
 * g_lock protects the configuration and status. It is never held while
 * calling into radio.c (which calls scan_settings_write with its own lock
 * held), so the two can't wait for each other.
 */

#define __USE_MINGW_ANSI_STDIO 1
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <stdlib.h>
#include <string.h>

#include "scan.h"
#include "radio.h"
#include "audio.h"
#include "record.h"
#include "log.h"

#define MAX_HITS     50
#define PRE_SAMPLES  (AUDIO_RATE / 2)       /* recording starts this much before the signal */
#define TAIL_SAMPLES (AUDIO_RATE * 3 / 10)  /* ... and ends this much after it */
#define MAX_FILE_SAMPLES ((unsigned long long)AUDIO_RATE * 3600 * 4)    /* new file after 4 hours */
#define WAIT_MS      1000       /* pause between attempts when something is missing */
#define LOST_HZ      50000      /* HDSDR this far from the target = it didn't follow */

enum { PH_STOPPED, PH_TUNING, PH_LISTENING, PH_SIGNAL, PH_HANG, PH_WAITING, PH_MEASURING };
static const char *const PHASE[] = { "stopped", "tuning", "listening", "signal", "hang", "waiting", "measuring" };

enum { REC_OFF, REC_PENDING, REC_ON, REC_SAVED, REC_SHORT, REC_FAILED };
static const char *const REC[] = { "off", "pending", "recording", "saved", "short", "failed" };

typedef struct {
    unsigned long id;
    SYSTEMTIME    when;
    long long     hz;
    int           mode;
    char          name[SCAN_NAME_MAX];
    ULONGLONG     start_tick;
    ULONGLONG     ms;           /* length of the signal */
    int           active;
    int           rec;          /* REC_... */
    char          file[RECORD_NAME_MAX];
} scan_hit;

static CRITICAL_SECTION g_lock;
static HANDLE           g_thread;
static volatile LONG    g_stop;         /* program is closing */
static volatile LONG    g_running;
static volatile LONG    g_measuring;    /* this run measures the delay instead of scanning */
static volatile LONG    g_run_id;       /* bumped at every start */
static volatile LONG    g_skip;
static volatile LONG    g_gen;          /* bumped when the configuration changes */

/* Everything below: g_lock */
static scan_config   g_cfg = { 0, 88100000, 107900000, 200000, 0, 1000, 300, 2000, 0, 1, 1000, 0, {{0, 0, 0, ""}} };
static int           g_phase = PH_STOPPED;
static long long     g_hz;              /* current target, 0 = none yet */
static int           g_pos, g_count;    /* step number (from 0) and total */
static int           g_row = -1;        /* list row, -1 in a range */
static char          g_name[SCAN_NAME_MAX];
static char          g_error[256];
static char          g_rec_error[256];  /* last recording problem, "" = none */
static unsigned long g_passes;
static scan_hit      g_hits[MAX_HITS];  /* newest first */
static int           g_nhits;
static unsigned long g_next_id = 1;
static char          g_measure_text[200];       /* outcome of the last measurement */
static unsigned long g_measure_id;              /* counts finished measurements */

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

static int in_range(long long v, long long lo, long long hi) { return v >= lo && v <= hi; }

static int range_count(const scan_config *c)
{
    if (c->step_hz <= 0 || c->stop_hz < c->start_hz)
        return 0;
    return (int)((c->stop_hz - c->start_hz) / c->step_hz) + 1;
}

static int step_count(const scan_config *c)
{
    int i, n = 0;

    if (!c->use_list)
        return range_count(c);
    for (i = 0; i < c->nlist; i++)
        if (c->list[i].on && c->list[i].hz > 0)
            n++;
    return n;
}

/* Finds step number `pos`. Returns the list row, or -1 for a range. */
static int get_step(const scan_config *c, int pos, long long *hz, int *mode, const char **name)
{
    int i;

    *name = "";
    if (c->use_list) {
        for (i = 0; i < c->nlist; i++) {
            if (c->list[i].on && c->list[i].hz > 0 && pos-- == 0) {
                *hz   = c->list[i].hz;
                *mode = c->list[i].mode;
                *name = c->list[i].name;
                return i;
            }
        }
    }
    *hz   = c->start_hz + (long long)pos * c->step_hz;
    *mode = c->range_mode;
    return -1;
}

static int check_config(const scan_config *c, char *err, size_t errsz)
{
    int i;

    if (!in_range(c->start_hz, 1, RADIO_MAX_HZ) || !in_range(c->stop_hz, 1, RADIO_MAX_HZ)) {
        snprintf(err, errsz, "Enter a start and stop frequency");
        return -1;
    }
    if (c->stop_hz < c->start_hz) {
        snprintf(err, errsz, "The stop frequency must be above the start frequency");
        return -1;
    }
    if (c->step_hz < 1) {
        snprintf(err, errsz, "Enter a step size");
        return -1;
    }
    if ((c->stop_hz - c->start_hz) / c->step_hz >= SCAN_MAX_STEPS) {
        snprintf(err, errsz, "That range has more than %d steps; use a larger step", SCAN_MAX_STEPS);
        return -1;
    }
    if (!in_range(c->range_mode, 0, 5) || !in_range(c->settle_ms, 0, 10000) ||
        !in_range(c->listen_ms, 100, 60000) || !in_range(c->hang_ms, 0, 600000) ||
        !in_range(c->max_stay_s, 0, 86400) || !in_range(c->min_record_ms, 0, SCAN_MAX_MIN_RECORD_MS)) {
        snprintf(err, errsz, "A timing setting is out of range");
        return -1;
    }
    for (i = 0; i < c->nlist; i++) {
        if (!in_range(c->list[i].hz, 0, RADIO_MAX_HZ) || !in_range(c->list[i].mode, 0, 5)) {
            snprintf(err, errsz, "List row %d is not valid", i + 1);
            return -1;
        }
    }
    return 0;
}

int scan_set_config(const scan_config *c, char *err, size_t errsz)
{
    if (check_config(c, err, errsz) != 0)
        return -1;
    EnterCriticalSection(&g_lock);
    g_cfg = *c;
    InterlockedIncrement(&g_gen);
    LeaveCriticalSection(&g_lock);
    return 0;
}

/* "freq,<Hz>,<mode>,<1 = scan it>,<name>" (the name may contain commas) */
static void load_entry(const char *v)
{
    scan_entry e;
    char      *end;

    if (g_cfg.nlist >= SCAN_MAX_LIST)
        return;
    memset(&e, 0, sizeof e);
    e.hz = strtoll(v, &end, 10);
    if (*end != ',') return;
    e.mode = (int)strtol(end + 1, &end, 10);
    if (*end != ',') return;
    e.on = strtol(end + 1, &end, 10) != 0;
    if (*end == ',')
        snprintf(e.name, sizeof e.name, "%.127s", end + 1);
    if (in_range(e.hz, 0, RADIO_MAX_HZ) && in_range(e.mode, 0, 5))
        g_cfg.list[g_cfg.nlist++] = e;
}

static void load_number(const char *v, long long lo, long long hi, int *out)
{
    long long n = strtoll(v, NULL, 10);
    if (in_range(n, lo, hi))
        *out = (int)n;
}

void scan_settings_line(const char *name, const char *v)
{
    scan_config *c = &g_cfg;    /* only called at startup, before the thread runs */
    long long    hz = strtoll(v, NULL, 10);

    if      (_stricmp(name, "scan_source") == 0) c->use_list = _stricmp(v, "list") == 0;
    else if (_stricmp(name, "range_start_hz") == 0) { if (in_range(hz, 1, RADIO_MAX_HZ)) c->start_hz = hz; }
    else if (_stricmp(name, "range_stop_hz")  == 0) { if (in_range(hz, 1, RADIO_MAX_HZ)) c->stop_hz  = hz; }
    else if (_stricmp(name, "range_step_hz")  == 0) { if (in_range(hz, 1, RADIO_MAX_HZ)) c->step_hz  = hz; }
    else if (_stricmp(name, "range_mode") == 0) load_number(v, 0, 5, &c->range_mode);
    else if (_stricmp(name, "settle_ms")  == 0) load_number(v, 0, 10000, &c->settle_ms);
    else if (_stricmp(name, "listen_ms")  == 0) load_number(v, 100, 60000, &c->listen_ms);
    else if (_stricmp(name, "hang_ms")    == 0) load_number(v, 0, 600000, &c->hang_ms);
    else if (_stricmp(name, "max_stay_s") == 0) load_number(v, 0, 86400, &c->max_stay_s);
    else if (_stricmp(name, "record")     == 0) load_number(v, 0, 1, &c->record);
    else if (_stricmp(name, "min_record_ms") == 0) load_number(v, 0, SCAN_MAX_MIN_RECORD_MS, &c->min_record_ms);
    else if (_stricmp(name, "freq")       == 0) load_entry(v);
}

void scan_settings_write(FILE *f)
{
    int i;

    EnterCriticalSection(&g_lock);
    fprintf(f, "scan_source,%s\n", g_cfg.use_list ? "list" : "range");
    fprintf(f, "range_start_hz,%lld\nrange_stop_hz,%lld\nrange_step_hz,%lld\nrange_mode,%d\n",
            g_cfg.start_hz, g_cfg.stop_hz, g_cfg.step_hz, g_cfg.range_mode);
    fprintf(f, "settle_ms,%d\nlisten_ms,%d\nhang_ms,%d\nmax_stay_s,%d\n",
            g_cfg.settle_ms, g_cfg.listen_ms, g_cfg.hang_ms, g_cfg.max_stay_s);
    fprintf(f, "record,%d\nmin_record_ms,%d\n", g_cfg.record, g_cfg.min_record_ms);
    fprintf(f, "# Frequency list: freq,Hz,mode (0 as is, 1 LSB, 2 USB, 3 CW, 4 FM, 5 AM),1 = scan it,name\n");
    for (i = 0; i < g_cfg.nlist; i++)
        fprintf(f, "freq,%lld,%d,%d,%s\n", g_cfg.list[i].hz, g_cfg.list[i].mode,
                g_cfg.list[i].on, g_cfg.list[i].name);
    LeaveCriticalSection(&g_lock);
}

/* ------------------------------------------------------------------ */
/* Scanner thread                                                      */
/* ------------------------------------------------------------------ */

static void set_phase(int phase)
{
    EnterCriticalSection(&g_lock);
    g_phase = phase;
    if (phase != PH_WAITING)
        g_error[0] = '\0';
    LeaveCriticalSection(&g_lock);
}

/* True while this run goes on and the user hasn't clicked Skip. */
static int carry_on(LONG run)
{
    return !g_stop && g_running && g_run_id == run && !g_skip;
}

/* Waits until the given time. Returns 0 if interrupted. */
static int wait_until(ULONGLONG until, LONG run)
{
    while (carry_on(run)) {
        if (GetTickCount64() >= until)
            return 1;
        Sleep(10);
    }
    return 0;
}

/* Something needed for scanning is missing: show why, try again shortly. */
static void wait_for(const char *why, LONG run)
{
    EnterCriticalSection(&g_lock);
    if (strcmp(g_error, why) != 0)
        log_msg("Scan is waiting: %s", why);
    snprintf(g_error, sizeof g_error, "%s", why);
    g_phase = PH_WAITING;
    LeaveCriticalSection(&g_lock);
    wait_until(GetTickCount64() + WAIT_MS, run);
}

static void hit_begin(long long hz, int mode, const char *name, int rec, SYSTEMTIME *when)
{
    EnterCriticalSection(&g_lock);
    memmove(&g_hits[1], &g_hits[0], sizeof g_hits[0] * (MAX_HITS - 1));
    memset(&g_hits[0], 0, sizeof g_hits[0]);
    g_hits[0].id   = g_next_id++;
    g_hits[0].hz   = hz;
    g_hits[0].mode = mode;
    /* the signal was already there while it was being recognized */
    g_hits[0].start_tick = GetTickCount64() - AUDIO_LOUD_BLOCKS * 50;
    g_hits[0].rec        = rec;
    g_hits[0].active     = 1;
    GetLocalTime(when);
    g_hits[0].when = *when;
    snprintf(g_hits[0].name, sizeof g_hits[0].name, "%s", name);
    if (g_nhits < MAX_HITS)
        g_nhits++;
    g_phase = PH_SIGNAL;
    LeaveCriticalSection(&g_lock);
    log_msg("Signal on %.6f MHz %s", hz / 1e6, name);
}

/* Updates the current signal (the newest). Returns its length in ms. */
static int hit_update(ULONGLONG last_loud, int active)
{
    int ms = 0;

    EnterCriticalSection(&g_lock);
    if (g_nhits > 0 && g_hits[0].active) {
        if (last_loud > g_hits[0].start_tick)
            g_hits[0].ms = last_loud - g_hits[0].start_tick;
        g_hits[0].active = active;
        ms = g_hits[0].ms > 0x7FFFFFFF ? 0x7FFFFFFF : (int)g_hits[0].ms;
    }
    LeaveCriticalSection(&g_lock);
    return ms;
}

static void hit_set_rec(int rec, const char *file, const char *err)
{
    EnterCriticalSection(&g_lock);
    if (g_nhits > 0) {
        g_hits[0].rec = rec;
        if (file)
            snprintf(g_hits[0].file, sizeof g_hits[0].file, "%s", file);
    }
    if (err) {
        if (err[0] && strcmp(err, g_rec_error) != 0)
            log_msg("%s", err);
        snprintf(g_rec_error, sizeof g_rec_error, "%s", err);
    }
    LeaveCriticalSection(&g_lock);
}

/* The recording of one signal. The file is only created once the signal has
 * lasted long enough; until then its sound waits in the audio history. */
typedef struct {
    int                wanted;      /* still to be recorded (no failure so far) */
    unsigned long long pos;         /* next sample to save */
    unsigned long long file_start;  /* sample number of the file's beginning */
} recording;

static void recording_open(recording *r, const SYSTEMTIME *when, long long hz)
{
    char err[256] = "";

    r->file_start = r->pos;
    if (record_open(when, hz, err, sizeof err) != 0) {
        r->wanted = 0;
        hit_set_rec(REC_FAILED, NULL, err);
    } else {
        hit_set_rec(REC_ON, record_name(), "");
    }
}

/* Saves the sound that has arrived since the last call. */
static void recording_feed(recording *r, long long hz)
{
    static short buf[AUDIO_RATE];
    char         err[256];
    int          n;

    while (record_is_open()) {
        unsigned long long before = r->pos;

        n = audio_read(&r->pos, buf, AUDIO_RATE);
        if (n == 0)
            return;
        if (r->pos - (unsigned long long)n > before) {
            log_msg("WARNING: the disk was too slow; some sound is missing from %s", record_name());
            r->file_start += r->pos - (unsigned long long)n - before;
        }
        if (record_write(buf, n, err, sizeof err) != 0) {
            r->wanted = 0;
            hit_set_rec(REC_FAILED, record_name(), err);
        } else if (record_length() >= MAX_FILE_SAMPLES) {
            SYSTEMTIME now;

            record_close(record_length());
            log_msg("Saved %s, continuing in a new file.", record_name());
            GetLocalTime(&now);
            recording_open(r, &now, hz);
        }
    }
}

static void recording_finish(recording *r, unsigned long long last_loud_pos, long long hz)
{
    unsigned long long end = last_loud_pos + TAIL_SAMPLES;

    recording_feed(r, hz);
    if (!record_is_open())
        return;
    record_close(end > r->file_start ? end - r->file_start : 0);
    log_msg("Saved %s (%.1f s).", record_name(), (double)record_length() / AUDIO_RATE);
    hit_set_rec(REC_SAVED, record_name(), NULL);
}

/* Stays on a frequency while the signal lasts, and records it.
 * first_pos = first sample that certainly belongs to this frequency. */
static void follow_signal(long long hz, int mode, const char *name, unsigned long long first_pos, LONG run)
{
    ULONGLONG    t0 = GetTickCount64(), last_loud = t0, loud_pos;
    const char  *why = "stopped";
    recording    rec;
    SYSTEMTIME   when;
    audio_status a;
    int          min_ms, ms = 0;

    EnterCriticalSection(&g_lock);
    rec.wanted = g_cfg.record;
    min_ms     = g_cfg.min_record_ms;
    LeaveCriticalSection(&g_lock);

    /* Start a little before the signal, but never with the previous frequency's sound. */
    audio_get_status(&a);
    rec.pos = a.pos > first_pos + PRE_SAMPLES ? a.pos - PRE_SAMPLES : first_pos;
    rec.file_start = rec.pos;
    loud_pos       = a.last_loud_pos;

    hit_begin(hz, mode, name, rec.wanted ? REC_PENDING : REC_OFF, &when);
    while (carry_on(run)) {
        ULONGLONG now;
        int       hang, max_s;

        EnterCriticalSection(&g_lock);      /* timing changes apply at once */
        hang  = g_cfg.hang_ms;
        max_s = g_cfg.max_stay_s;
        LeaveCriticalSection(&g_lock);

        audio_get_status(&a);
        now = GetTickCount64();
        if (a.last_loud > last_loud)
            last_loud = a.last_loud;
        if (a.last_loud_pos > loud_pos)
            loud_pos = a.last_loud_pos;
        set_phase(a.signal ? PH_SIGNAL : PH_HANG);
        ms = hit_update(last_loud, 1);
        if (rec.wanted && !record_is_open() && ms >= min_ms)
            recording_open(&rec, &when, hz);
        recording_feed(&rec, hz);

        if (!a.open) {
            why = "audio lost";
            break;
        }
        if (!a.signal && now - last_loud >= (ULONGLONG)hang) {
            why = "signal ended";
            break;
        }
        if (max_s > 0 && now - t0 >= (ULONGLONG)max_s * 1000) {
            why = "longest stay reached";
            break;
        }
        Sleep(20);
    }
    if (g_skip)
        why = "skipped";
    if (record_is_open())
        recording_finish(&rec, loud_pos, hz);
    else if (rec.wanted)
        hit_set_rec(REC_SHORT, NULL, NULL);
    hit_update(last_loud, 0);
    log_msg("Leaving %.6f MHz: %s.", hz / 1e6, why);
}

/* Waits for quiet (want = 0) or a signal (want = 1) after tuning at time t.
 * Returns the delay in ms, or -1 if it didn't happen within max_ms. */
static int time_change(int want, ULONGLONG t, int max_ms, LONG run)
{
    while (carry_on(run) && GetTickCount64() - t < (ULONGLONG)max_ms) {
        audio_status a;
        ULONGLONG    now;

        Sleep(5);
        audio_get_status(&a);
        now = GetTickCount64();
        if (want && a.signal)
            return (int)(now - t);
        if (!want && !a.signal && now - t > AUDIO_HOLD_MS)
            return a.last_loud > t ? (int)(a.last_loud - t) : 0;
    }
    return -1;
}

static void measure_delay(LONG run)
{
    static const int away_khz[] = { 300, -300, 500, -500, 700, -700, 1100, -1100, 100, -100, 2300, -2300 };
    enum { WAIT = 4000, ROUNDS = 3 };
    char         text[200] = "", err[256];
    long long    home = 0, quiet = 0;
    int          i, d, worst = 0, settle = 0;
    audio_status a;
    ULONGLONG    t;

    set_phase(PH_MEASURING);
    audio_get_status(&a);
    if (radio_scan_freq(&home, err, sizeof err) != 0) {
        snprintf(text, sizeof text, "%.190s", err);
        goto done;
    }
    if (!a.open) {
        snprintf(text, sizeof text, "%.190s", a.error[0] ? a.error : "No audio input is chosen");
        goto done;
    }
    if (!a.signal) {
        snprintf(text, sizeof text, "First tune HDSDR to a strong, steady station, so the box shows SIGNAL");
        goto done;
    }
    log_msg("Measuring the sound delay around %.6f MHz...", home / 1e6);

    /* Find a quiet frequency nearby. */
    for (i = 0; i < (int)(sizeof away_khz / sizeof away_khz[0]) && !quiet; i++) {
        long long hz = home + away_khz[i] * 1000LL;

        if (hz <= 0)
            continue;
        t = GetTickCount64();
        if (radio_scan_tune(hz, 0, err, sizeof err) != 0)
            break;
        if (time_change(0, t, WAIT, run) >= 0)
            quiet = hz;
        if (!carry_on(run))
            break;
    }
    if (!quiet) {
        snprintf(text, sizeof text, "Found no quiet frequency nearby. Is HDSDR's squelch set?");
        goto back;
    }

    for (i = 0; i < ROUNDS; i++) {
        audio_clear_signal();
        t = GetTickCount64();
        if (radio_scan_tune(home, 0, err, sizeof err) != 0 || (d = time_change(1, t, WAIT, run)) < 0)
            break;
        if (d > worst) worst = d;
        Sleep(300);
        t = GetTickCount64();
        if (radio_scan_tune(quiet, 0, err, sizeof err) != 0 || (d = time_change(0, t, WAIT, run)) < 0)
            break;
        if (d > worst) worst = d;
    }
    if (i < ROUNDS) {
        snprintf(text, sizeof text, "The sound did not follow the tuning. Try a stronger, steadier station");
    } else {
        settle = (worst + 100 + 49) / 50 * 50;      /* some margin, rounded up */
        snprintf(text, sizeof text, "Sound arrives up to %d ms after tuning; settle time set to %d ms", worst, settle);
    }
back:
    radio_scan_tune(home, 0, err, sizeof err);
done:
    if (g_stop || !g_running || g_run_id != run)
        snprintf(text, sizeof text, "Measurement stopped");
    else if (settle)
        log_msg("%s.", text);
    EnterCriticalSection(&g_lock);
    if (settle) {
        g_cfg.settle_ms = settle;
        InterlockedIncrement(&g_gen);
    }
    snprintf(g_measure_text, sizeof g_measure_text, "%s", text);
    g_measure_id++;
    LeaveCriticalSection(&g_lock);
    if (settle)
        radio_save_settings();
}

static DWORD WINAPI scan_thread(LPVOID arg)
{
    static scan_config cfg;             /* this thread's copy */
    LONG      run = 0, gen = -1;
    int       pos = 0, last_mode = 0;
    long long last_freq = -1, last_target = -1;

    (void)arg;
    while (!g_stop) {
        char         err[256] = "";
        const char  *name;
        long long    hz, after;
        int          mode, row, n, attempt, ok, heard = 0;
        audio_status a;
        ULONGLONG    t, first_pos;

        if (!g_running) {
            if (g_phase != PH_STOPPED)
                set_phase(PH_STOPPED);
            Sleep(20);
            continue;
        }
        if (run != g_run_id) {          /* a new start */
            run       = g_run_id;
            pos       = 0;
            last_mode = 0;
        }
        InterlockedExchange(&g_skip, 0);
        if (g_measuring) {
            measure_delay(run);
            InterlockedExchange(&g_measuring, 0);
            InterlockedExchange(&g_running, 0);
            continue;
        }
        if (gen != g_gen) {
            EnterCriticalSection(&g_lock);
            cfg = g_cfg;
            gen = g_gen;
            LeaveCriticalSection(&g_lock);
        }
        n = step_count(&cfg);
        if (n == 0) {
            wait_for("there are no frequencies to scan", run);
            continue;
        }
        if (pos >= n)
            pos = 0;
        audio_get_status(&a);
        if (!a.open) {
            snprintf(err, sizeof err, "%s", a.error[0] ? a.error : "no audio input is chosen");
            wait_for(err, run);
            continue;
        }
        row = get_step(&cfg, pos, &hz, &mode, &name);

        EnterCriticalSection(&g_lock);
        g_hz    = hz;
        if (g_phase != PH_WAITING)
            g_phase = PH_TUNING;        /* never show the last signal with the new frequency */
        g_pos   = pos;
        g_count = n;
        g_row   = row;
        snprintf(g_name, sizeof g_name, "%s", name);
        LeaveCriticalSection(&g_lock);

        /* Tune, let HDSDR settle, and check that it really went there. */
        ok = 0;
        for (attempt = 0; attempt < 2 && !ok; attempt++) {
            t = GetTickCount64();
            if (radio_scan_tune(hz, mode != last_mode ? mode : 0, err, sizeof err) != 0)
                break;
            if (g_phase != PH_WAITING)      /* keep showing a problem until it's solved */
                set_phase(PH_TUNING);
            if (!wait_until(t + (ULONGLONG)cfg.settle_ms, run))
                break;
            if (radio_scan_freq(&after, err, sizeof err) != 0)
                break;
            if (llabs(after - hz) > LOST_HZ || (hz != last_target && after == last_freq && llabs(after - hz) > 1))
                snprintf(err, sizeof err, "HDSDR did not follow to %.6f MHz (it is on %.6f MHz)",
                         hz / 1e6, after / 1e6);
            else
                ok = 1;
            last_freq = after;
        }
        if (!carry_on(run)) {
            if (g_skip)
                pos++;
            continue;
        }
        if (!ok) {
            wait_for(err, run);
            if (attempt == 2 || g_skip) /* HDSDR can't go there: try the next one */
                pos++;
            continue;
        }
        last_target = hz;
        if (mode > 0)
            last_mode = mode;

        /* Listen. Only sound that arrives from now on counts. */
        audio_clear_signal();
        audio_get_status(&a);
        first_pos = a.pos;
        set_phase(PH_LISTENING);
        t = GetTickCount64() + (ULONGLONG)cfg.listen_ms;
        while (carry_on(run) && GetTickCount64() < t) {
            audio_get_status(&a);
            if (a.signal) {
                heard = 1;
                break;
            }
            Sleep(10);
        }
        if (heard)
            follow_signal(hz, mode, name, first_pos, run);

        if (++pos >= n) {
            pos = 0;
            EnterCriticalSection(&g_lock);
            g_passes++;
            LeaveCriticalSection(&g_lock);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

int scan_run(char *err, size_t errsz)
{
    int n;

    EnterCriticalSection(&g_lock);
    n = step_count(&g_cfg);
    if (n > 0 && !g_running && !g_measuring) {
        g_passes   = 0;
        g_error[0] = '\0';
        g_rec_error[0] = '\0';
        g_phase    = PH_TUNING;
        InterlockedIncrement(&g_run_id);
        InterlockedExchange(&g_running, 1);
        log_msg("Scan started: %d frequencies.", n);
    }
    LeaveCriticalSection(&g_lock);
    if (n == 0) {
        snprintf(err, errsz, "The list has no frequencies switched on");
        return -1;
    }
    return 0;
}

int scan_measure(char *err, size_t errsz)
{
    if (g_running || g_measuring) {
        snprintf(err, errsz, "Stop the scan first");
        return -1;
    }
    EnterCriticalSection(&g_lock);
    g_error[0] = '\0';
    g_phase    = PH_MEASURING;
    InterlockedExchange(&g_measuring, 1);
    InterlockedIncrement(&g_run_id);
    InterlockedExchange(&g_running, 1);
    LeaveCriticalSection(&g_lock);
    return 0;
}

void scan_halt(void)
{
    if (InterlockedExchange(&g_running, 0))
        log_msg("Scan stopped.");
}

void scan_skip(void)       { InterlockedExchange(&g_skip, 1); }
int  scan_is_running(void) { return g_running != 0; }

void scan_clear_hits(void)
{
    EnterCriticalSection(&g_lock);
    /* Keep a signal that is still on. */
    g_nhits = (g_nhits > 0 && g_hits[0].active) ? 1 : 0;
    LeaveCriticalSection(&g_lock);
}

void scan_init(const char *exe_dir)
{
    record_init(exe_dir);
    InitializeCriticalSection(&g_lock);
}

int scan_start_thread(void)
{
    g_thread = CreateThread(NULL, 0, scan_thread, NULL, 0, NULL);
    return g_thread ? 0 : -1;
}

void scan_stop_thread(void)
{
    InterlockedExchange(&g_stop, 1);
    if (g_thread) {
        WaitForSingleObject(g_thread, 5000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* JSON for the page                                                   */
/* ------------------------------------------------------------------ */

char *scan_config_json(int *len)
{
    size_t size = 1024 + SCAN_MAX_LIST * 900, o;
    char  *out  = (char *)malloc(size), esc[800];
    int    i;

    if (!out)
        return NULL;
    EnterCriticalSection(&g_lock);
    o = (size_t)snprintf(out, size,
        "{\"ok\":true,\"source\":\"%s\",\"start_hz\":%lld,\"stop_hz\":%lld,\"step_hz\":%lld,"
        "\"range_mode\":%d,\"settle_ms\":%d,\"listen_ms\":%d,\"hang_ms\":%d,\"max_stay_s\":%d,"
        "\"record\":%s,\"min_record_ms\":%d,\"list\":[",
        g_cfg.use_list ? "list" : "range", g_cfg.start_hz, g_cfg.stop_hz, g_cfg.step_hz,
        g_cfg.range_mode, g_cfg.settle_ms, g_cfg.listen_ms, g_cfg.hang_ms, g_cfg.max_stay_s,
        g_cfg.record ? "true" : "false", g_cfg.min_record_ms);
    for (i = 0; i < g_cfg.nlist; i++) {
        json_escape(g_cfg.list[i].name, esc, sizeof esc);
        o += (size_t)snprintf(out + o, size - o, "%s{\"hz\":%lld,\"mode\":%d,\"on\":%s,\"name\":\"%s\"}",
                              i ? "," : "", g_cfg.list[i].hz, g_cfg.list[i].mode,
                              g_cfg.list[i].on ? "true" : "false", esc);
    }
    o += (size_t)snprintf(out + o, size - o, "]}");
    LeaveCriticalSection(&g_lock);
    *len = (int)o;
    return out;
}

void scan_state_json(char *out, size_t outsz)
{
    char   name[800], err[1600], text[1300], rerr[1600];
    size_t o;
    int    i;

    EnterCriticalSection(&g_lock);
    json_escape(g_name, name, sizeof name);
    json_escape(g_error, err, sizeof err);
    json_escape(g_measure_text, text, sizeof text);
    json_escape(g_rec_error, rerr, sizeof rerr);
    o = (size_t)snprintf(out, outsz,
        "{\"running\":%s,\"phase\":\"%s\",\"hz\":%lld,\"pos\":%d,\"count\":%d,\"row\":%d,"
        "\"name\":\"%s\",\"passes\":%lu,\"error\":\"%s\",\"settle_ms\":%d,"
        "\"measure_id\":%lu,\"measure_text\":\"%s\",\"rec_error\":\"%s\",\"hits\":[",
        g_running ? "true" : "false", g_running ? PHASE[g_phase] : PHASE[PH_STOPPED],
        g_hz, g_pos, g_count, g_row, name, g_passes, err, g_cfg.settle_ms, g_measure_id, text, rerr);
    for (i = 0; i < g_nhits && o + 1000 < outsz; i++) {
        const scan_hit *h = &g_hits[i];
        json_escape(h->name, name, sizeof name);
        o += (size_t)snprintf(out + o, outsz - o,
            "%s{\"id\":%lu,\"time\":\"%02d:%02d:%02d\",\"hz\":%lld,\"mode\":%d,\"ms\":%llu,\"active\":%s,\"name\":\"%s\",\"rec\":\"%s\",\"file\":\"%s\"}",
            i ? "," : "", h->id, h->when.wHour, h->when.wMinute, h->when.wSecond,
            h->hz, h->mode, h->ms, h->active ? "true" : "false", name, REC[h->rec], h->file);
    }
    snprintf(out + o, outsz - o, "]}");
    LeaveCriticalSection(&g_lock);
}
