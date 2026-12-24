#include "log.h"
#ifdef GEKKO
#include <gccore.h>
#endif
#include "fs.h"
#include "plat.h"

#include <stdio.h>

int zone_minutes;

static Mutex mu;
static char *ring;            // LOG_BYTES
static size_t head;           // where the next line goes
static struct { uint32_t at, len; } line[LOG_LINES];
static uint64_t next;         // number of the next line
static uint64_t first;        // number of the oldest that is kept
static char brief[32][96];
static uint64_t briefs;
static char *pending;         // events that are not on the card yet
static size_t pending_n;
enum { PENDING = 8192, EVENTS_MAX = 128 << 10 };

void log_init(void) {
	mutex_init(&mu);
	ring = xmalloc(LOG_BYTES);
	pending = xmalloc(PENDING);
}

void local_time(time_t t, struct tm *out) { t += zone_minutes * 60; gmtime_r(&t, out); }

static void put(const char *s, const char *b) {
	size_t n = MIN(strlen(s), 6000);
	if (head + n > LOG_BYTES) head = 0;
	// Drop the lines that this one overwrites.
	while (first < next) {
		size_t i = first % LOG_LINES;
		if (next - first < LOG_LINES && (line[i].at >= head + n || line[i].at + line[i].len <= head)) break;
		first++;
	}
	memcpy(ring + head, s, n);
	line[next % LOG_LINES].at = (uint32_t)head, line[next % LOG_LINES].len = (uint32_t)n;
	head += n, next++;
	snprintf(brief[briefs++ % COUNT(brief)], sizeof brief[0], "%s", b);
}

void log_access(const char *s, const char *b) {
#if defined(GEKKO) && defined(HI_TEST)
	SYS_Report("LOG %s\n", s);
#endif
	mutex_lock(&mu);
	put(s, b);
	mutex_unlock(&mu);
}

static void event(bool keep, const char *f, va_list a) {
	char text[1200], s[1300], b[96];
	vsnprintf(text, sizeof text, f, a);
	for (char *c = text; *c; c++) if ((uint8_t)*c < 32) *c = ' ';
	struct tm t;
	local_time(plat_time(), &t);
	char when[32];
	strftime(when, sizeof when, "%d/%b/%Y:%H:%M:%S", &t);
	int z = zone_minutes < 0 ? -zone_minutes : zone_minutes;
	snprintf(s, sizeof s, "* [%s %c%02d%02d] %s", when, zone_minutes < 0 ? '-' : '+', z / 60 % 100, z % 60, text);
	snprintf(b, sizeof b, "%02d:%02d:%02d * %.80s", t.tm_hour % 100, t.tm_min % 100, t.tm_sec % 100, text);
	mutex_lock(&mu);
	put(s, b);
	if (keep && pending_n + strlen(s) + 2 < PENDING) pending_n += (size_t)sprintf(pending + pending_n, "%s\n", s);
	mutex_unlock(&mu);
}
void log_event(const char *f, ...) { va_list a; va_start(a, f); event(true, f, a); va_end(a); }
void log_note(const char *f, ...) { va_list a; va_start(a, f); event(false, f, a); va_end(a); }

uint64_t log_since(Buf *out, uint64_t from, const char *filter, int max) {
	Pool p = {0};
	char *l = trim(lower(&p, filter));
	mutex_lock(&mu);
	if (from < first || from > next) from = first;
	static char copy[6001];
	uint64_t start = next;
	// Walk backwards to find where the newest max matches begin.
	for (int n = 0; start > from && n < max; start--) {
		uint32_t at = line[(start - 1) % LOG_LINES].at, len = line[(start - 1) % LOG_LINES].len;
		if (*l) memcpy(copy, ring + at, len), copy[len] = 0;
		if (!*l || icontains(copy, l)) n++;
	}
	for (uint64_t i = start; i < next; i++) {
		uint32_t at = line[i % LOG_LINES].at, len = line[i % LOG_LINES].len;
		if (*l) {
			memcpy(copy, ring + at, len), copy[len] = 0;
			if (!icontains(copy, l)) continue;
		}
		buf_add(out, ring + at, len);
		buf_ch(out, '\n');
	}
	uint64_t r = next;
	mutex_unlock(&mu);
	pool_free(&p);
	return r;
}
uint64_t log_count(void) { mutex_lock(&mu); uint64_t n = briefs; mutex_unlock(&mu); return n; }
int log_briefs(char (*out)[96], int max) {
	mutex_lock(&mu);
	int n = (int)MIN(MIN(briefs, COUNT(brief)), (uint64_t)max);
	for (int i = 0; i < n; i++) memcpy(out[i], brief[(briefs - (uint64_t)n + (uint64_t)i) % COUNT(brief)], 96);
	mutex_unlock(&mu);
	return n;
}
void log_clear(void) { mutex_lock(&mu); first = next; briefs = 0; mutex_unlock(&mu); }

void log_flush(void) {
	static char copy[PENDING];
	mutex_lock(&mu);
	size_t n = pending_n;
	memcpy(copy, pending, n);
	mutex_unlock(&mu);
	if (!n) return;
	Pool p = {0};
	char *path = pool_fmt(&p, "%s/events.log", private_dir());
	FsInfo st;
	if (fs_stat(path, &st) && st.size > EVENTS_MAX) fs_replace(path, pool_fmt(&p, "%s.old", path));
	File *f = fs_open(path, FS_APPEND);
	bool ok = f && fs_write(f, copy, n);
	if (f && !fs_close(f)) ok = false;
	pool_free(&p);
	if (!ok) return; // tried again later
	mutex_lock(&mu);
	memmove(pending, pending + n, pending_n -= n);
	mutex_unlock(&mu);
}
