/*
 * SDR_scan - main program and local web server
 *
 * A console .exe that runs a tiny web server on 127.0.0.1 and opens Firefox
 * as its user interface. radio.c keeps the CAT link to HDSDR (cat.c) and the
 * settings file; audio.c listens to HDSDR's sound; scan.c does the scanning.
 * The page polls /api/state
 * and sends commands to the other /api addresses.
 * If the page stops checking in for HEARTBEAT_TIMEOUT_MS,
 * the .exe closes itself.
 *
 * Plain C, Windows API + Winsock2 only. Build with build.bat (w64devkit gcc).
 * The web server part is the same as in QwikPLC_NG.
 */

#define __USE_MINGW_ANSI_STDIO 1   /* %lld works with every MinGW runtime */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601 /* Windows 7+ (GetTickCount64, inet_pton) */
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "log.h"
#include "radio.h"
#include "scan.h"
#include "record.h"

#define APP_NAME             "SDR_scan"
#define APP_VERSION          "0.3.1 - phase 3: recording"
#define BASE_PORT            8064
#define PORT_TRIES           10      /* tries 8064..8073 */
#define HEARTBEAT_TIMEOUT_MS 10000   /* exit if the page is silent this long */
#define HEARTBEAT_SCAN_MS    60000   /* ... while scanning (a background tab can be slow) */
#define LIST_FIELD_MAX       60000   /* the frequency list, one per line */
#define REQ_MAX              262144  /* max size of one HTTP request (headers + body) */
#define BODY_MAX             250000  /* max size of a request body */

static char             g_exe_dir[MAX_PATH];
static unsigned         g_port;
static ULONGLONG        g_last_contact_ms;
static int              g_had_contact;
static unsigned long    g_request_count;
static volatile LONG    g_quit;
static const char      *g_quit_reason = "";
static CRITICAL_SECTION g_log_lock;

/* ------------------------------------------------------------------ */
/* Console logging (used by every thread)                              */
/* ------------------------------------------------------------------ */

void log_msg(const char *fmt, ...)
{
    SYSTEMTIME t;
    va_list    ap;

    GetLocalTime(&t);
    EnterCriticalSection(&g_log_lock);
    printf("[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
    LeaveCriticalSection(&g_log_lock);
}

void json_escape(const char *src, char *out, size_t outsz)
{
    size_t o = 0;

    for (; *src && o + 7 < outsz; src++) {
        unsigned char ch = (unsigned char)*src;
        if (ch == '"' || ch == '\\') {
            out[o++] = '\\';
            out[o++] = (char)ch;
        } else if (ch < 0x20) {
            o += (size_t)snprintf(out + o, outsz - o, "\\u%04x", ch);
        } else {
            out[o++] = (char)ch;
        }
    }
    out[o] = '\0';
}

static BOOL WINAPI ctrl_handler(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_quit_reason = "Ctrl+C pressed in console";
        InterlockedExchange(&g_quit, 1);
        return TRUE;
    }
    return FALSE;
}

static void wait_for_enter(void)
{
    printf("\nPress Enter to close this window...");
    fflush(stdout);
    getchar();
}

/* ------------------------------------------------------------------ */
/* HTTP helpers                                                        */
/* ------------------------------------------------------------------ */

static void find_exe_dir(void)
{
    char *slash;

    GetModuleFileNameA(NULL, g_exe_dir, sizeof g_exe_dir);
    slash = strrchr(g_exe_dir, '\\');
    if (slash)
        *slash = '\0';
}

static int send_all(SOCKET s, const char *data, int len)
{
    while (len > 0) {
        int n = send(s, data, len, 0);
        if (n == SOCKET_ERROR)
            return -1;
        data += n;
        len  -= n;
    }
    return 0;
}

static void send_response(SOCKET s, const char *status, const char *ctype,
                          const char *body, int body_len)
{
    char head[512];
    int  n = snprintf(head, sizeof head,
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Cache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, ctype, body_len);

    if (send_all(s, head, n) == 0 && body_len > 0)
        send_all(s, body, body_len);
}

static void send_text(SOCKET s, const char *status, const char *msg)
{
    send_response(s, status, "text/plain; charset=utf-8", msg, (int)strlen(msg));
}

static void send_json_error(SOCKET s, const char *msg)
{
    char esc[600], body[700];
    int  n;

    json_escape(msg, esc, sizeof esc);
    n = snprintf(body, sizeof body, "{\"ok\":false,\"error\":\"%s\"}", esc);
    send_response(s, "400 Bad Request", "application/json", body, n);
}

/* Copies the value of HTTP header `name` into out. Returns 1 if found. */
static int get_header(const char *req, const char *name, char *out, size_t outsz)
{
    size_t      nlen = strlen(name);
    const char *line = strstr(req, "\r\n");

    while (line) {
        const char *eol;

        line += 2;
        if (line[0] == '\r' && line[1] == '\n')
            break;                              /* end of headers */
        eol = strstr(line, "\r\n");
        if (!eol)
            break;
        if ((size_t)(eol - line) > nlen &&
            _strnicmp(line, name, nlen) == 0 && line[nlen] == ':') {
            const char *v = line + nlen + 1;
            size_t      len;

            while (*v == ' ' || *v == '\t')
                v++;
            len = (size_t)(eol - v);
            while (len && (v[len - 1] == ' ' || v[len - 1] == '\t'))
                len--;
            if (len >= outsz)
                len = outsz - 1;
            memcpy(out, v, len);
            out[len] = '\0';
            return 1;
        }
        line = eol;
    }
    return 0;
}

/* Only accept requests addressed to our own loopback address. */
static int host_ok(const char *host)
{
    char a[64], b[64];
    snprintf(a, sizeof a, "127.0.0.1:%u", g_port);
    snprintf(b, sizeof b, "localhost:%u", g_port);
    return _stricmp(host, a) == 0 || _stricmp(host, b) == 0;
}

/* Reject commands sent by other web pages open in Firefox. */
static int origin_ok(const char *origin)
{
    char a[64], b[64];
    snprintf(a, sizeof a, "http://127.0.0.1:%u", g_port);
    snprintf(b, sizeof b, "http://localhost:%u", g_port);
    return _stricmp(origin, a) == 0 || _stricmp(origin, b) == 0;
}

/* Form body helpers (application/x-www-form-urlencoded, as sent by
 * URLSearchParams in app.js). */
static int hex_value(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, size_t len, char *out, size_t outsz)
{
    size_t i = 0, o = 0;

    while (i < len && o + 1 < outsz) {
        if (src[i] == '+') {
            out[o++] = ' ';
            i++;
        } else if (src[i] == '%' && i + 2 < len &&
                   hex_value(src[i + 1]) >= 0 && hex_value(src[i + 2]) >= 0) {
            out[o++] = (char)(hex_value(src[i + 1]) * 16 + hex_value(src[i + 2]));
            i += 3;
        } else {
            out[o++] = src[i++];
        }
    }
    out[o] = '\0';
}

/* Finds `key` in a form body and decodes its value into out. Returns 1 if found. */
static int form_get(const char *body, const char *key, char *out, size_t outsz)
{
    size_t      klen = strlen(key);
    const char *p    = body;

    while (*p) {
        const char *amp = strchr(p, '&');
        size_t      len = amp ? (size_t)(amp - p) : strlen(p);

        if (len >= klen + 1 && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            url_decode(p + klen + 1, len - klen - 1, out, outsz);
            return 1;
        }
        if (!amp)
            break;
        p = amp + 1;
    }
    return 0;
}

/* Parses a whole number from a form field. Returns 1 if valid. */
static int form_get_int(const char *body, const char *key, long lo, long hi, long *out)
{
    char  buf[32], *end;
    long  v;

    if (!form_get(body, key, buf, sizeof buf) || buf[0] == '\0')
        return 0;
    v = strtol(buf, &end, 10);
    if (*end != '\0' || v < lo || v > hi)
        return 0;
    *out = v;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Request handlers                                                    */
/* ------------------------------------------------------------------ */

static void serve_file(SOCKET s, const char *name, const char *ctype)
{
    char  path[MAX_PATH + 64];
    FILE *f;
    long  size;
    char *data;

    snprintf(path, sizeof path, "%s\\%s", g_exe_dir, name);
    f = fopen(path, "rb");
    if (!f) {
        log_msg("ERROR: cannot open %s (it must be in the same folder as the .exe)", path);
        send_text(s, "404 Not Found", "File not found next to SDR_scan.exe");
        return;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = (char *)malloc(size > 0 ? (size_t)size : 1);
    if (!data) {
        fclose(f);
        send_text(s, "500 Internal Server Error", "Out of memory");
        return;
    }
    size = (long)fread(data, 1, (size_t)size, f);
    fclose(f);
    send_response(s, "200 OK", ctype, data, (int)size);
    free(data);
}

static void send_json(SOCKET c, char *json, int len)
{
    if (!json) {
        send_text(c, "500 Internal Server Error", "Out of memory");
        return;
    }
    send_response(c, "200 OK", "application/json", json, len);
    free(json);
}

/* POST /api/config  body: port, baud, audio, threshold */
static void handle_config(SOCKET c, const char *body)
{
    char port[32], audio[AUDIO_NAME_MAX], err[256];
    long baud, threshold;

    if (!form_get(body, "port", port, sizeof port) ||
        !form_get(body, "audio", audio, sizeof audio) ||
        !form_get_int(body, "baud", 300, 921600, &baud) ||
        !form_get_int(body, "threshold", THRESHOLD_MIN_DB, THRESHOLD_MAX_DB, &threshold)) {
        send_json_error(c, "Missing or invalid setting");
        return;
    }
    if (radio_set_config(port, (int)baud, audio, (int)threshold, err, sizeof err) != 0) {
        send_json_error(c, err);
        return;
    }
    send_response(c, "200 OK", "application/json", "{\"ok\":true}", 11);
}

/* POST /api/tune  body: hz, mode (0 = leave as is) */
static void handle_tune(SOCKET c, const char *body)
{
    char      buf[32], err[256], resp[128], *end;
    long long hz, after;
    long      mode;
    int       n;

    if (!form_get(body, "hz", buf, sizeof buf) || buf[0] < '0' || buf[0] > '9') {
        send_json_error(c, "Enter a frequency");
        return;
    }
    hz = strtoll(buf, &end, 10);
    if (*end != '\0' || hz <= 0 || hz > RADIO_MAX_HZ || !form_get_int(body, "mode", 0, 5, &mode)) {
        send_json_error(c, "Invalid frequency or mode");
        return;
    }
    if (radio_tune(hz, (int)mode, &after, err, sizeof err) != 0) {
        log_msg("Tune failed: %s", err);
        send_json_error(c, err);
        return;
    }
    log_msg("Tuned to %lld Hz, HDSDR reports %lld", hz, after);
    n = snprintf(resp, sizeof resp, "{\"ok\":true,\"after\":%lld}", after);
    send_response(c, "200 OK", "application/json", resp, n);
}

/* POST /api/cat  body: cmd. Sends one typed-in command. */
static void handle_cat(SOCKET c, const char *body)
{
    char   cmd[64], reply[128], err[256], esc[800], resp[900];
    size_t i, n;
    int    r;

    if (!form_get(body, "cmd", cmd, sizeof cmd - 1) || (n = strlen(cmd)) < 2) {
        send_json_error(c, "Type a command, for example FA;");
        return;
    }
    for (i = 0; i < n; i++) {
        if (cmd[i] < 0x20 || cmd[i] > 0x7E || (cmd[i] == ';' && i != n - 1)) {
            send_json_error(c, "One command at a time, plain characters only");
            return;
        }
    }
    if (cmd[n - 1] != ';') {
        cmd[n]     = ';';
        cmd[n + 1] = '\0';
    }
    if (_strnicmp(cmd, "TX", 2) == 0) {     /* receive-only program */
        send_json_error(c, "TX (transmit) commands are blocked");
        return;
    }
    r = radio_raw(cmd, reply, sizeof reply, err, sizeof err);
    if (r < 0) {
        send_json_error(c, err);
        return;
    }
    log_msg("CAT: %s -> %s", cmd, r > 0 ? reply : "(no answer)");
    json_escape(reply, esc, sizeof esc);
    r = snprintf(resp, sizeof resp, "{\"ok\":true,\"reply\":\"%s\"}", esc);
    send_response(c, "200 OK", "application/json", resp, r);
}

/* POST /api/test: try every read command HDSDR might answer. */
static void handle_test(SOCKET c)
{
    char  err[256];
    int   len  = 0;
    char *json = radio_test_json(&len, err, sizeof err);

    if (!json) {
        send_json_error(c, err);
        return;
    }
    send_json(c, json, len);
}

/* Tuning and tests from the page would disturb a scan. */
static int refuse_if_scanning(SOCKET c)
{
    if (!scan_is_running())
        return 0;
    send_json_error(c, "Stop the scan first");
    return 1;
}

static int form_get_hz(const char *body, const char *key, long long *out)
{
    char buf[32], *end;

    if (!form_get(body, key, buf, sizeof buf) || buf[0] < '0' || buf[0] > '9')
        return 0;
    *out = strtoll(buf, &end, 10);
    return *end == '\0';
}

/* POST /api/scan/config  body: source, start, stop, step (Hz), range_mode,
 * settle, listen, hang (ms), max_stay (s), record (0/1), min_record (ms), list (lines "hz,mode,on,name") */
static void handle_scan_config(SOCKET c, const char *body)
{
    static char        text[LIST_FIELD_MAX];    /* web server thread only */
    static scan_config cfg;
    char               source[16], err[256], *line, *next;
    long               mode, settle, listen_ms, hang, stay, record, min_record;

    memset(&cfg, 0, sizeof cfg);
    if (!form_get(body, "source", source, sizeof source) || !form_get(body, "list", text, sizeof text) ||
        !form_get_hz(body, "start", &cfg.start_hz) || !form_get_hz(body, "stop", &cfg.stop_hz) ||
        !form_get_hz(body, "step", &cfg.step_hz) || !form_get_int(body, "range_mode", 0, 5, &mode)) {
        send_json_error(c, "Enter valid start, stop and step frequencies");
        return;
    }
    if (!form_get_int(body, "settle", 0, 10000, &settle) || !form_get_int(body, "listen", 100, 60000, &listen_ms) ||
        !form_get_int(body, "hang", 0, 600000, &hang) || !form_get_int(body, "max_stay", 0, 86400, &stay) ||
        !form_get_int(body, "record", 0, 1, &record) ||
        !form_get_int(body, "min_record", 0, SCAN_MAX_MIN_RECORD_MS, &min_record)) {
        send_json_error(c, "A timing setting is empty or out of range");
        return;
    }
    cfg.use_list   = strcmp(source, "list") == 0;
    cfg.range_mode = (int)mode;
    cfg.settle_ms  = (int)settle;
    cfg.listen_ms  = (int)listen_ms;
    cfg.hang_ms    = (int)hang;
    cfg.max_stay_s = (int)stay;
    cfg.record     = (int)record;
    cfg.min_record_ms = (int)min_record;

    for (line = text; *line; line = next) {
        scan_entry *e = &cfg.list[cfg.nlist];
        char       *end;

        next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        else
            next = line + strlen(line);
        if (cfg.nlist >= SCAN_MAX_LIST) {
            send_json_error(c, "The list is full (300 frequencies)");
            return;
        }
        e->hz = strtoll(line, &end, 10);
        if (*end == ',') e->mode = (int)strtol(end + 1, &end, 10);
        if (*end == ',') e->on = strtol(end + 1, &end, 10) != 0;
        if (*end != ',') {
            send_json_error(c, "The frequency list could not be read");
            return;
        }
        snprintf(e->name, sizeof e->name, "%.127s", end + 1);
        cfg.nlist++;
    }
    if (scan_set_config(&cfg, err, sizeof err) != 0) {
        send_json_error(c, err);
        return;
    }
    radio_save_settings();
    send_response(c, "200 OK", "application/json", "{\"ok\":true}", 11);
}

/* POST /api/scan/run  body: cmd = start, stop, skip, clear, measure or folder
 * (= open the recordings folder in Windows Explorer) */
static void handle_scan_run(SOCKET c, const char *body)
{
    char cmd[16], err[256];

    if (!form_get(body, "cmd", cmd, sizeof cmd))
        cmd[0] = '\0';
    if (strcmp(cmd, "start") == 0) {
        if (scan_run(err, sizeof err) != 0) {
            send_json_error(c, err);
            return;
        }
    } else if (strcmp(cmd, "measure") == 0) {
        if (scan_measure(err, sizeof err) != 0) {
            send_json_error(c, err);
            return;
        }
    } else if (strcmp(cmd, "stop") == 0) {
        scan_halt();
    } else if (strcmp(cmd, "skip") == 0) {
        scan_skip();
    } else if (strcmp(cmd, "folder") == 0) {
        if ((INT_PTR)ShellExecuteA(NULL, "explore", record_dir(), NULL, NULL, SW_SHOWNORMAL) <= 32) {
            send_json_error(c, "Could not open the recordings folder");
            return;
        }
    } else if (strcmp(cmd, "clear") == 0) {
        scan_clear_hits();
    } else {
        send_json_error(c, "Unknown scan command");
        return;
    }
    send_response(c, "200 OK", "application/json", "{\"ok\":true}", 11);
}

static void handle_client(SOCKET c)
{
    static char buf[REQ_MAX + 1];       /* only the web server thread uses this */
    char        method[8], path[1024], host[128], origin[128], clen_s[32];
    char       *q, *body;
    int         total = 0, header_len = -1;
    long        clen = 0;
    DWORD       timeout_ms = 2000;
    ULONGLONG   now;

    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof timeout_ms);

    /* Read the request headers, then the body (if Content-Length says so). */
    while (total < REQ_MAX) {
        int n = recv(c, buf + total, REQ_MAX - total, 0);
        if (n <= 0)
            break;
        total += n;
        buf[total] = '\0';
        if (header_len < 0) {
            char *e = strstr(buf, "\r\n\r\n");
            if (e) {
                header_len = (int)(e - buf) + 4;
                if (get_header(buf, "Content-Length", clen_s, sizeof clen_s))
                    clen = strtol(clen_s, NULL, 10);
                if (clen < 0 || clen > BODY_MAX || header_len + clen > REQ_MAX) {
                    send_text(c, "413 Payload Too Large", "Request too large");
                    return;
                }
            }
        }
        if (header_len >= 0 && total >= header_len + clen)
            break;
    }
    if (total <= 0)
        return;
    buf[total] = '\0';
    if (header_len < 0 || total < header_len + clen ||
        sscanf(buf, "%7s %1023s", method, path) != 2) {
        send_text(c, "400 Bad Request", "Bad request");
        return;
    }
    body = buf + header_len;
    body[clen] = '\0';

    if (!get_header(buf, "Host", host, sizeof host) || !host_ok(host)) {
        log_msg("Rejected request with unexpected Host header");
        send_text(c, "403 Forbidden", "Forbidden");
        return;
    }
    if (get_header(buf, "Origin", origin, sizeof origin) && !origin_ok(origin)) {
        log_msg("Rejected request from another web page (Origin: %s)", origin);
        send_text(c, "403 Forbidden", "Forbidden");
        return;
    }

    q = strchr(path, '?');
    if (q)
        *q = '\0';

    /* Any valid request from the page counts as a heartbeat. */
    now = GetTickCount64();
    if (!g_had_contact)
        log_msg("Browser connected.");
    else if (now - g_last_contact_ms > 3000)
        log_msg("Browser back in contact after %lu ms.",
                (unsigned long)(now - g_last_contact_ms));
    g_had_contact     = 1;
    g_last_contact_ms = now;
    g_request_count++;

    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/api/state") == 0) {
            int   len  = 0;
            static char scan[65536];            /* web server thread only */
            char *json;
            scan_state_json(scan, sizeof scan);
            json = radio_state_json(APP_VERSION, scan, &len);
            send_json(c, json, len);            /* not logged: runs constantly */
            return;
        }
        log_msg("GET %s", path);
        if (strcmp(path, "/api/scan") == 0) {
            int   len  = 0;
            char *json = scan_config_json(&len);
            send_json(c, json, len);
            return;
        }
        if (strcmp(path, "/api/devices") == 0) {
            int   len  = 0;
            char *json = radio_devices_json(&len);
            send_json(c, json, len);
            return;
        }
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)
            serve_file(c, "index.html", "text/html; charset=utf-8");
        else if (strcmp(path, "/style.css") == 0)
            serve_file(c, "style.css", "text/css; charset=utf-8");
        else if (strcmp(path, "/app.js") == 0)
            serve_file(c, "app.js", "text/javascript; charset=utf-8");
        else if (strcmp(path, "/favicon.ico") == 0)
            send_response(c, "204 No Content", "text/plain", "", 0);
        else
            send_text(c, "404 Not Found", "Not found");
    } else if (strcmp(method, "POST") == 0) {
        if (strcmp(path, "/api/config") == 0) {
            handle_config(c, body);
        } else if (strcmp(path, "/api/tune") == 0) {
            if (!refuse_if_scanning(c)) handle_tune(c, body);
        } else if (strcmp(path, "/api/scan/config") == 0) {
            handle_scan_config(c, body);
        } else if (strcmp(path, "/api/scan/run") == 0) {
            handle_scan_run(c, body);
        } else if (strcmp(path, "/api/test") == 0) {
            if (!refuse_if_scanning(c)) handle_test(c);
        } else if (strcmp(path, "/api/cat") == 0) {
            if (!refuse_if_scanning(c)) handle_cat(c, body);
        } else if (strcmp(path, "/api/quit") == 0) {
            log_msg("POST %s", path);
            send_response(c, "200 OK", "application/json", "{\"ok\":true}", 11);
            g_quit_reason = "Quit button clicked in the browser";
            InterlockedExchange(&g_quit, 1);
        } else {
            send_text(c, "404 Not Found", "Not found");
        }
    } else {
        send_text(c, "405 Method Not Allowed", "Method not allowed");
    }
}

/* ------------------------------------------------------------------ */
/* Startup                                                             */
/* ------------------------------------------------------------------ */

static SOCKET open_listener(void)
{
    unsigned i;

    for (i = 0; i < PORT_TRIES; i++) {
        struct sockaddr_in addr;
        BOOL   excl = TRUE;
        SOCKET s    = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

        if (s == INVALID_SOCKET)
            return INVALID_SOCKET;
        /* Stop any other program from sharing our port. */
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof excl);

        memset(&addr, 0, sizeof addr);
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* 127.0.0.1 only */
        addr.sin_port        = htons((u_short)(BASE_PORT + i));

        if (bind(s, (struct sockaddr *)&addr, sizeof addr) == 0 &&
            listen(s, SOMAXCONN) == 0) {
            g_port = BASE_PORT + i;
            return s;
        }
        log_msg("Port %u is busy (error %d), trying the next one...",
                BASE_PORT + i, WSAGetLastError());
        closesocket(s);
    }
    return INVALID_SOCKET;
}

static void open_firefox(void)
{
    char      url[64];
    HINSTANCE r;

    snprintf(url, sizeof url, "http://127.0.0.1:%u/", g_port);
    r = ShellExecuteA(NULL, "open", "firefox.exe", url, NULL, SW_SHOWNORMAL);
    if ((INT_PTR)r > 32) {
        log_msg("Opened Firefox at %s", url);
        return;
    }
    log_msg("WARNING: could not start Firefox (code %d). Trying the default browser...",
            (int)(INT_PTR)r);
    r = ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32)
        log_msg("WARNING: could not open a browser. Open %s in Firefox yourself.", url);
}

int main(void)
{
    WSADATA wsa;
    SOCKET  listener;
    char    title[128];

    InitializeCriticalSection(&g_log_lock);
    SetConsoleCtrlHandler(ctrl_handler, TRUE);
    find_exe_dir();

    log_msg("%s %s", APP_NAME, APP_VERSION);
    log_msg("Program folder: %s", g_exe_dir);

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        log_msg("ERROR: Winsock failed to start.");
        wait_for_enter();
        return 1;
    }

    listener = open_listener();
    if (listener == INVALID_SOCKET) {
        log_msg("ERROR: no free port between %u and %u.",
                BASE_PORT, BASE_PORT + PORT_TRIES - 1);
        WSACleanup();
        wait_for_enter();
        return 1;
    }

    snprintf(title, sizeof title, "%s - http://127.0.0.1:%u/", APP_NAME, g_port);
    SetConsoleTitleA(title);
    log_msg("Web server listening on http://127.0.0.1:%u/ (this PC only)", g_port);
    log_msg("Closes itself %d s after the browser page stops checking in (%d s while scanning).",
            HEARTBEAT_TIMEOUT_MS / 1000, HEARTBEAT_SCAN_MS / 1000);

    timeBeginPeriod(1);   /* 1 ms timer resolution, so short waits are accurate */
    scan_init(g_exe_dir);
    if (radio_start(g_exe_dir) != 0 || scan_start_thread() != 0) {
        timeEndPeriod(1);
        closesocket(listener);
        WSACleanup();
        wait_for_enter();
        return 1;
    }

    open_firefox();

    while (!g_quit) {
        fd_set         rd;
        struct timeval tv = { 1, 0 };   /* wake at least once a second */
        int            r;

        FD_ZERO(&rd);
        FD_SET(listener, &rd);
        r = select(0, &rd, NULL, NULL, &tv);
        if (r == SOCKET_ERROR) {
            log_msg("ERROR: select failed (%d)", WSAGetLastError());
            g_quit_reason = "network error";
            break;
        }
        if (r > 0) {
            SOCKET c = accept(listener, NULL, NULL);
            if (c != INVALID_SOCKET) {
                unsigned long before = g_request_count;
                handle_client(c);
                /* A command can take a few seconds; count the page as in
                 * contact up to the moment we finished answering it. */
                if (g_request_count != before)
                    g_last_contact_ms = GetTickCount64();
                shutdown(c, SD_SEND);
                closesocket(c);
            }
        }
        if (g_had_contact &&
            GetTickCount64() - g_last_contact_ms >
                (scan_is_running() ? HEARTBEAT_SCAN_MS : HEARTBEAT_TIMEOUT_MS)) {
            g_quit_reason = "browser page stopped checking in (tab closed?)";
            break;
        }
    }

    log_msg("Stopping: %s.", g_quit_reason);
    scan_stop_thread();
    radio_stop();
    timeEndPeriod(1);
    closesocket(listener);
    WSACleanup();
    Sleep(2000);   /* leave the last message visible briefly */
    return 0;
}
