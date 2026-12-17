/* SDR_scan - console logging and small helpers (implemented in main.c).
 * log_msg is safe to call from any thread. */
#ifndef SDR_LOG_H
#define SDR_LOG_H

#include <stddef.h>

/* Prints a time-stamped line to the console window. */
void log_msg(const char *fmt, ...);

/* Copies src into out as JSON string content (escapes quotes, backslashes
 * and control characters). */
void json_escape(const char *src, char *out, size_t outsz);

#endif
