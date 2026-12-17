/*
 * SDR_scan - CAT link to HDSDR over a (virtual) serial port (see cat.h)
 */

#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cat.h"

static HANDLE g_port = INVALID_HANDLE_VALUE;
static char   g_name[16];

int cat_is_open(void)
{
    return g_port != INVALID_HANDLE_VALUE;
}

void cat_close(void)
{
    if (g_port != INVALID_HANDLE_VALUE)
        CloseHandle(g_port);
    g_port = INVALID_HANDLE_VALUE;
}

int cat_open(const char *port, int baud, char *err, size_t errsz)
{
    char         path[32];
    DCB          dcb;
    COMMTIMEOUTS to;

    cat_close();
    snprintf(g_name, sizeof g_name, "%s", port);
    snprintf(path, sizeof path, "\\\\.\\%s", g_name);   /* needed above COM9 */
    g_port = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (g_port == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            snprintf(err, errsz, "%s does not exist on this PC", g_name);
        else if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION)
            snprintf(err, errsz, "%s is in use by another program (HDSDR must use the other port of the pair)", g_name);
        else
            snprintf(err, errsz, "Could not open %s (error %lu)", g_name, (unsigned long)e);
        return -1;
    }

    memset(&dcb, 0, sizeof dcb);
    dcb.DCBlength = sizeof dcb;
    if (!GetCommState(g_port, &dcb))
        goto fail;
    dcb.BaudRate     = (DWORD)baud;
    dcb.ByteSize     = 8;
    dcb.Parity       = NOPARITY;
    dcb.StopBits     = ONESTOPBIT;
    dcb.fBinary      = TRUE;
    dcb.fParity      = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fOutX        = FALSE;
    dcb.fInX         = FALSE;
    dcb.fNull        = FALSE;
    dcb.fAbortOnError = FALSE;
    dcb.fDsrSensitivity = FALSE;
    /* Keep both lines LOW: a virtual port pair connects them to CTS and DCD
     * on the other side, and HDSDR takes a high level there as "transmit". */
    dcb.fDtrControl  = DTR_CONTROL_DISABLE;
    dcb.fRtsControl  = RTS_CONTROL_DISABLE;
    if (!SetCommState(g_port, &dcb))
        goto fail;

    /* Reads return as soon as anything arrives, or after 20 ms. */
    memset(&to, 0, sizeof to);
    to.ReadIntervalTimeout        = MAXDWORD;
    to.ReadTotalTimeoutMultiplier = MAXDWORD;
    to.ReadTotalTimeoutConstant   = 20;
    to.WriteTotalTimeoutConstant  = 300;
    if (!SetCommTimeouts(g_port, &to))
        goto fail;
    PurgeComm(g_port, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return 0;

fail:
    snprintf(err, errsz, "Could not configure %s at %d baud (error %lu)",
             g_name, baud, (unsigned long)GetLastError());
    cat_close();
    return -1;
}

int cat_send(const char *cmd, char *err, size_t errsz)
{
    DWORD len = (DWORD)strlen(cmd), done = 0;

    if (!cat_is_open()) {
        snprintf(err, errsz, "The CAT port is not open");
        return -1;
    }
    if (!WriteFile(g_port, cmd, len, &done, NULL)) {
        snprintf(err, errsz, "Writing to %s failed (error %lu)", g_name, (unsigned long)GetLastError());
        return -1;
    }
    if (done != len) {
        /* A virtual port can stall when nobody has the other end open. */
        PurgeComm(g_port, PURGE_TXABORT | PURGE_TXCLEAR);
        snprintf(err, errsz, "Nothing is taking data from %s - is CAT activated in HDSDR?", g_name);
        return -1;
    }
    return 0;
}

int cat_ask(const char *cmd, char *reply, size_t replysz, int timeout_ms, char *err, size_t errsz)
{
    ULONGLONG until;
    size_t    n = 0;

    reply[0] = '\0';
    if (cat_is_open())
        PurgeComm(g_port, PURGE_RXCLEAR);
    if (cat_send(cmd, err, errsz) != 0)
        return -1;

    until = GetTickCount64() + (ULONGLONG)timeout_ms;
    while (GetTickCount64() < until) {
        char  ch;
        DWORD got = 0;

        if (!ReadFile(g_port, &ch, 1, &got, NULL)) {
            snprintf(err, errsz, "Reading from %s failed (error %lu)", g_name, (unsigned long)GetLastError());
            return -1;
        }
        if (got == 0 || (unsigned char)ch < 0x20)
            continue;
        if (n + 1 < replysz)
            reply[n++] = ch;
        reply[n] = '\0';
        if (ch == ';') {
            /* Accept the answer to this command or "?;" (not understood);
             * skip anything HDSDR sends on its own. */
            if (reply[0] == '?' || strncmp(reply, cmd, 2) == 0)
                return (int)n;
            n = 0;
            reply[0] = '\0';
        }
    }
    reply[0] = '\0';
    return 0;
}

static int by_port_number(const void *a, const void *b)
{
    return atoi((const char *)a + 3) - atoi((const char *)b + 3);
}

int cat_list_ports(char ports[][16], int max)
{
    HKEY  key;
    DWORD i;
    int   n = 0;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key) != ERROR_SUCCESS)
        return 0;
    for (i = 0; n < max; i++) {
        char  name[256], data[64];
        DWORD nlen = sizeof name, dlen = sizeof data - 1, type = 0;
        LONG  r = RegEnumValueA(key, i, name, &nlen, NULL, &type, (BYTE *)data, &dlen);

        if (r == ERROR_NO_MORE_ITEMS)
            break;
        if (r != ERROR_SUCCESS || type != REG_SZ)
            continue;
        data[dlen] = '\0';
        if (_strnicmp(data, "COM", 3) == 0 && strlen(data) < 16)
            snprintf(ports[n++], 16, "%.15s", data);
    }
    RegCloseKey(key);
    qsort(ports, (size_t)n, 16, by_port_number);
    return n;
}
