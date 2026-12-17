/*
 * SDR_scan - CAT link to HDSDR over a (virtual) serial port
 *
 * HDSDR ("Options > CAT to HDSDR") behaves like a Kenwood radio: short text
 * commands that end with ';'. Not thread-safe: radio.c serializes all calls.
 */
#ifndef SDR_CAT_H
#define SDR_CAT_H

#include <stddef.h>

#define CAT_MAX_PORTS 64

/* Opens e.g. "COM17" at 8N1. Returns 0, or -1 with err set. */
int  cat_open(const char *port, int baud, char *err, size_t errsz);
void cat_close(void);
int  cat_is_open(void);

/* Sends one command (including its ';'). Returns 0, or -1 with err set. */
int  cat_send(const char *cmd, char *err, size_t errsz);

/* Sends a command and waits for its answer. Returns the answer's length,
 * 0 if nothing came back in time, or -1 (port problem) with err set. */
int  cat_ask(const char *cmd, char *reply, size_t replysz, int timeout_ms,
             char *err, size_t errsz);

/* Lists the COM ports that exist on this PC, lowest number first. */
int  cat_list_ports(char ports[][16], int max);

#endif
