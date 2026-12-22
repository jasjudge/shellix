#ifndef KERNEL_FLIGHTLOG_H
#define KERNEL_FLIGHTLOG_H
#include <stdbool.h>
#include <stdint.h>

// A log that's still there after Shellix crashes or iOS ends it: every line
// is written to the file at once (iOS keeps what was written when it kills
// an app), with the time. It has memory use every few seconds, kernel
// messages, programs that crashed, and what the app was doing. Read it as
// /proc/shellix/log (and /proc/shellix/log.old, the one before).

// Opens shellix.log in `dir`, and notes whether the run before ended without
// a "stop" line, that is, with a crash or killed by iOS.
void flightlog_open(const char *dir, const char *version);
void flightlog(const char *format, ...) __attribute__((format(printf, 1, 2)));
// Logs memory use now. `footprint` and `available` are the app's bytes, as
// iOS counts them for its limit; `why` says why now, `state` adds what the
// app is doing (can be NULL).
void flightlog_sample(uint64_t footprint, uint64_t available, const char *why, const char *state);
// Called 4 times a second with the same numbers: logs every 5 seconds, every
// second when less than a quarter of the limit is left, and right away when
// memory use jumps.
void flightlog_tick(uint64_t footprint, uint64_t available, const char *state);
// A kernel message (printk), rate limited
void flightlog_kernel_message(const char *line);

struct proc_data;
int flightlog_show(struct proc_data *buf, bool old);

#endif
