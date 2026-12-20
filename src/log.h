#ifndef PRESSLINE_LOG_H
#define PRESSLINE_LOG_H

/* Turn verbose logging on or off. Call once from main before starting threads.
 * Locking: not thread-safe; main thread only, before any other thread exists. */
void log_set_verbose(int on);

/* Print "pressline: <msg>\n" to stderr when verbose is on.
 * Locking: none needed; one fprintf call per message (stdio locks the stream). */
void log_verbose(const char *fmt, ...);

/* Print "pressline: <msg>\n" to stderr always (errors).
 * Locking: none needed; one fprintf call per message (stdio locks the stream). */
void log_error(const char *fmt, ...);

#endif
