// The latest requests and events, kept in memory of a fixed size.
#pragma once
#include "util.h"

enum { LOG_LINES = 2000, LOG_BYTES = 512 << 10 };

void log_init(void);
void log_access(const char *line, const char *brief); // brief is what the TV shows
void log_event(const char *f, ...) PRINTF(1, 2);      // also goes to the events file on the card
void log_note(const char *f, ...) PRINTF(1, 2);       // only memory
// Appends lines from number `from` on that contain filter, at most max of the
// newest, each ending in \n. Returns the number to ask for next time.
uint64_t log_since(Buf *out, uint64_t from, const char *filter, int max);
uint64_t log_count(void);
int log_briefs(char (*out)[96], int max); // the newest, oldest first
void log_clear(void);
void log_flush(void); // writes new events to the card

// time as logs show it, in the time zone of the settings (minutes east of UTC)
extern int zone_minutes;
void local_time(time_t t, struct tm *out);
