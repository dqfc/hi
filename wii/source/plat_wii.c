#ifdef GEKKO
// The Wii.
#include "plat_wii.h"
#include "app.h"
#include "config.h"
#include "fs.h"
#include "log.h"
#include "plat.h"

#include <dvm.h>
#include <errno.h>
#include <fat.h>
#include <gccore.h>
#include <malloc.h>
#include <network.h>
#include <ogc/es.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/usbstorage.h>
#include <sdcard/wiisd_io.h>
#include <stdlib.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

#include <ogc/machine/processor.h>

#include "mbedtls/hmac_drbg.h"
#include "mbedtls/sha256.h"

bool fold_names = true;
const char *card_root = "sd:";

// ---- time ----

// The Wii's clock says the time on the wall, and nobody can set it from here. So the
// time is counted from it only until a time server was asked.
static uint64_t t0;
static int64_t rtc, utc; // seconds at plat_ms() == 0; utc is 0 while unknown
static Mutex time_mu;
uint64_t plat_ms(void) { return ticks_to_millisecs(gettime() - t0); }
time_t plat_time(void) {
	mutex_lock(&time_mu);
	int64_t t = utc ? utc : rtc - zone_minutes * 60;
	mutex_unlock(&time_mu);
	t += (int64_t)(plat_ms() / 1000);
	return (time_t)MAX(t, 0);
}
void plat_set_time(time_t t) { mutex_lock(&time_mu); utc = (int64_t)t - (int64_t)(plat_ms() / 1000); mutex_unlock(&time_mu); }
bool plat_time_known(void) { return utc; }
int plat_clock_zone(void) {
	int64_t s = rtc - utc, half = 450;
	return (int)((s >= 0 ? s + half : s - half) / 900 * 15);
}
void plat_sleep(int ms) { usleep((useconds_t)MAX(ms, 1) * 1000); }
// libfat asks for this when it dates files, and wants the time on the wall.
time_t time(time_t *o) { time_t t = plat_time() + zone_minutes * 60; if (o) *o = t; return t; }
int hi_gettimeofday(struct timeval *t, void *z) {
	(void)z;
	t->tv_sec = plat_time(), t->tv_usec = (suseconds_t)(plat_ms() % 1000 * 1000);
	return 0;
}
struct tm *hi_localtime_r(const time_t *t, struct tm *o) { time_t l = *t + zone_minutes * 60; return gmtime_r(&l, o); }

// ---- threads ----

// The processor has no 64-bit loads and stores in one step, so gcc calls these.
uint64_t load_8(const volatile uint64_t *p, int order) __asm__("__atomic_load_8");
void store_8(volatile uint64_t *p, uint64_t v, int order) __asm__("__atomic_store_8");
uint64_t load_8(const volatile uint64_t *p, int order) { u32 l; (void)order; _CPU_ISR_Disable(l); uint64_t v = *p; _CPU_ISR_Restore(l); return v; }
void store_8(volatile uint64_t *p, uint64_t v, int order) { u32 l; (void)order; _CPU_ISR_Disable(l); *p = v; _CPU_ISR_Restore(l); }

void mutex_init(Mutex *m) { if (LWP_MutexInit(m, false) < 0) plat_die("no mutex is left"); }
void mutex_lock(Mutex *m) { LWP_MutexLock(*m); }
void mutex_unlock(Mutex *m) { LWP_MutexUnlock(*m); }
void cond_init(Cond *c) { if (LWP_CondInit(c) < 0) plat_die("no condition is left"); }
void cond_wake(Cond *c) { LWP_CondBroadcast(*c); }
void cond_wait(Cond *c, Mutex *m, int ms) {
	struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
	LWP_CondTimedWait(*c, *m, &t);
}
static struct { uint8_t *stack; size_t n; } stacks[24];
static int nstacks;
void thread_start(void *(*f)(void *), void *arg, size_t stack, int prio) {
	lwp_t t;
	uint8_t *s = memalign(32, stack);
	if (!s) plat_die("no memory for a thread");
	memset(s, 0xA5, stack);
	if (nstacks < (int)COUNT(stacks)) stacks[nstacks].stack = s, stacks[nstacks++].n = stack;
	if (LWP_CreateThread(&t, f, arg, s, stack, (uint8_t)prio) < 0) plat_die("no thread is left");
}
// stack_left is the least that a thread had left so far.
size_t plat_stack_left(void) {
	size_t least = (size_t)-1;
	for (int i = 0; i < nstacks; i++) {
		size_t k = 0;
		while (k < stacks[i].n && stacks[i].stack[k] == 0xA5) k++;
		least = MIN(least, k);
	}
	return least;
}

// ---- network ----

enum { IN = 1, OUT = 8, ERR = 0x20, HUP = 0x40, NVAL = 0x80, SET_FLAGS = 4, NONBLOCK = 4 }; // as IOS counts them

// A socket has the number of the network's start in it, so that numbers from before
// a restart do not hit new sockets.
static uint32_t generation = 1;
static int open_count;
static bool online;
static Mutex io_mu, dns_mu; // one at a time, since libogc has little memory for them
int net_open(void) { return __atomic_load_n(&open_count, __ATOMIC_RELAXED); }
uint32_t net_ip(void) { return online ? net_gethostip() : 0; }
static int raw(int s) { return s >= 0 && (uint32_t)s >> 8 == (__atomic_load_n(&generation, __ATOMIC_ACQUIRE) & 0x7FFFFF) && online ? s & 255 : -1; }
static int wrap(int r) { return (int)((generation & 0x7FFFFF) << 8 | (uint32_t)r); }

bool net_up(char *ip, size_t n) {
	int r = net_init();
	uint32_t a = r >= 0 ? net_gethostip() : 0;
	if (!a) { net_deinit(); return false; }
	snprintf(ip, n, "%u.%u.%u.%u", (unsigned)(a >> 24), (unsigned)(a >> 16 & 255), (unsigned)(a >> 8 & 255), (unsigned)(a & 255));
	static bool cleaned;
	if (!cleaned) for (int i = 0; i < MAX_SOCKETS; i++) net_close(i); // what a run before a crash left open
	cleaned = true;
	uint8_t mac[6];
	if (net_get_mac_address(mac) >= 0) plat_stir(mac, 6);
	online = true;
	return true;
}
void net_down(void) {
	if (!online) return;
	online = false;
	__atomic_add_fetch(&generation, 1, __ATOMIC_ACQ_REL);
	plat_sleep(600); // others may be in the middle of a call
	mutex_lock(&io_mu);
	net_deinit();
	__atomic_store_n(&open_count, 0, __ATOMIC_RELEASE);
	mutex_unlock(&io_mu);
}

static int take(int r) {
	if (r < 0) return NET_ERR;
	if (net_open() >= MAX_SOCKETS || r > 255 || net_fcntl(r, SET_FLAGS, NONBLOCK) < 0) return net_close(r), NET_ERR;
	__atomic_add_fetch(&open_count, 1, __ATOMIC_RELAXED);
	uint32_t one = 1;
	net_setsockopt(r, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	return wrap(r);
}
static struct sockaddr_in at(uint32_t ip, int port) {
	return (struct sockaddr_in){.sin_len = 8, .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(ip)};
}
int net_tcp_listen(int port, bool loopback) {
	if (!online) return NET_ERR;
	int s = take(net_socket(AF_INET, SOCK_STREAM, 0)), r = raw(s);
	if (s < 0) return s;
	uint32_t one = 1;
	net_setsockopt(r, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = at(loopback ? 0x7F000001 : 0, port);
	if (net_bind(r, (void *)&a, 8) < 0 || net_listen(r, 8) < 0) return net_shut(s), NET_ERR;
	return s;
}
int net_tcp_accept(int l, uint32_t *ip) {
	int r = raw(l);
	if (r < 0) return NET_ERR;
	struct sockaddr_in a = {.sin_len = 8, .sin_family = AF_INET};
	socklen_t n = 8;
	int s = net_accept(r, (void *)&a, &n);
	if (s < 0) return s == -EAGAIN ? NET_AGAIN : NET_ERR;
	*ip = ntohl(a.sin_addr.s_addr);
	return take(s);
}
int net_tcp_connect(uint32_t ip, int port, int ms) {
	if (!online) return NET_ERR;
	int s = take(net_socket(AF_INET, SOCK_STREAM, 0));
	if (s < 0) return s;
	struct sockaddr_in a = at(ip, port);
	uint64_t start = plat_ms();
	while (raw(s) >= 0) { // calling it again tells how it went
		int e = net_connect(raw(s), (void *)&a, 8);
		if (e >= 0 || e == -EISCONN) return s;
		if ((e != -EINPROGRESS && e != -EALREADY && e != -EAGAIN) || since(plat_ms(), start) > (uint64_t)ms) break;
		plat_sleep(20);
	}
	net_shut(s);
	return NET_ERR;
}
int net_udp(void) { return online ? take(net_socket(AF_INET, SOCK_DGRAM, 0)) : NET_ERR; }
int net_udp_send(int s, uint32_t ip, int port, const void *d, int n) {
	struct sockaddr_in a = at(ip, port);
	mutex_lock(&io_mu);
	int r = raw(s) < 0 ? NET_ERR : net_sendto(raw(s), d, n, 0, (void *)&a, 8);
	mutex_unlock(&io_mu);
	return r;
}
static int result(int r) { return r >= 0 ? r : r == -EAGAIN ? NET_AGAIN : NET_ERR; }
int net_get(int s, void *p, int n) {
	mutex_lock(&io_mu);
	int r = raw(s) < 0 ? NET_ERR : result(net_recv(raw(s), p, MIN(n, 16384), 0));
	mutex_unlock(&io_mu);
	return r;
}
int net_put(int s, const void *p, int n) {
	mutex_lock(&io_mu);
	int r = raw(s) < 0 ? NET_ERR : result(net_send(raw(s), p, MIN(n, 16384), 0));
	mutex_unlock(&io_mu);
	return r;
}
void net_end(int s) { if (raw(s) >= 0) net_shutdown(raw(s), 1); }
void net_shut(int s) {
	if (raw(s) < 0) return;
	net_close(raw(s));
	__atomic_sub_fetch(&open_count, 1, __ATOMIC_RELAXED);
}
// IOS is only asked how things are and never told to wait: a waiting question would
// keep others from being answered.
int net_wait(NetPoll *p, int n, int ms) {
	struct pollsd f[40];
	uint8_t of[40];
	int k = 0, pause = 1;
	uint64_t start = plat_ms();
	bool stale = false;
	for (int i = 0; i < n; i++) {
		p[i].rin = p[i].rout = p[i].bad = false;
		if (p[i].s < 0 || !(p[i].in || p[i].out)) continue;
		if (raw(p[i].s) < 0) { p[i].bad = p[i].rin = stale = true; continue; }
		if (k == 40) continue;
		f[k].socket = raw(p[i].s), f[k].events = (uint32_t)((p[i].in ? IN : 0) | (p[i].out ? OUT : 0)), f[k].revents = 0;
		of[k++] = (uint8_t)i;
	}
	if (stale) { plat_sleep(5); return 1; }
	for (;;) {
		int r = k && online ? net_poll(f, k, 0) : 0;
		if (r > 0) {
			for (int j = 0; j < k; j++) {
				uint32_t e = f[j].revents;
				NetPoll *q = &p[of[j]];
				q->rin = e & (IN | HUP | ERR), q->rout = e & (OUT | ERR), q->bad = e & NVAL;
			}
			return r;
		}
		int gone = (int)since(plat_ms(), start);
		if (gone >= ms) return r < 0 ? 0 : r;
		plat_sleep(MIN(pause, ms - gone));
		pause = MIN(pause + 1, 10);
	}
}
uint32_t net_lookup(const char *host) {
	unsigned a, b, c, d;
	char end;
	if (sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &end) == 4 && a < 256 && b < 256 && c < 256 && d < 256) return a << 24 | b << 16 | c << 8 | d;
	if (!online) return 0;
	mutex_lock(&dns_mu);
	struct hostent *h = net_gethostbyname(host);
	uint32_t ip = 0;
	if (h && h->h_addrtype == AF_INET && h->h_length == 4 && h->h_addr_list[0]) memcpy(&ip, h->h_addr_list[0], 4);
	mutex_unlock(&dns_mu);
	return ntohl(ip);
}

// ---- random numbers ----

// From what the Wii has: signatures by its secret key, which its system makes with
// random numbers of its own, the times that the card and other things take to the
// 16 millionth of a second, and a file from the last time.
static mbedtls_hmac_drbg_context drbg;
static Mutex drbg_mu;
static uint8_t seed[32];
static void mix(const void *d, size_t n) {
	mbedtls_sha256_context h;
	mbedtls_sha256_init(&h);
	mbedtls_sha256_starts(&h, 0);
	mbedtls_sha256_update(&h, seed, 32);
	mbedtls_sha256_update(&h, d, n);
	uint64_t t = gettime();
	mbedtls_sha256_update(&h, (void *)&t, 8);
	mbedtls_sha256_finish(&h, seed);
	mbedtls_sha256_free(&h);
}
void plat_stir(const void *d, size_t n) {
	mutex_lock(&drbg_mu);
	mix(d, n);
	mbedtls_hmac_drbg_update(&drbg, seed, 32);
	mutex_unlock(&drbg_mu);
}
void plat_random(void *p, size_t n) {
	mutex_lock(&drbg_mu);
	uint64_t t = gettime();
	mbedtls_hmac_drbg_update(&drbg, (void *)&t, 8);
	for (uint8_t *o = p; n;) {
		size_t k = MIN(n, (size_t)1024);
		if (mbedtls_hmac_drbg_random(&drbg, o, k)) mutex_unlock(&drbg_mu), plat_die("no random numbers");
		o += k, n -= k;
	}
	mutex_unlock(&drbg_mu);
}
static void random_init(void) {
	static uint8_t sig[64] ATTRIBUTE_ALIGN(32), cert[1024] ATTRIBUTE_ALIGN(32), msg[64] ATTRIBUTE_ALIGN(32);
	for (int i = 0; i < 4; i++) {
		mix(sig, 64), memcpy(msg, seed, 32);
		ES_Sign(msg, 32, sig, (void *)cert);
	}
	mix(sig, 64), mix(cert, sizeof cert);
	u32 id = 0;
	ES_GetDeviceID(&id);
	mix(&id, 4), mix(&rtc, sizeof rtc);
	// Timers of the machine against each other.
	for (int i = 0; i < 200; i++) {
		uint32_t line = VIDEO_GetCurrentLine(), n = 0;
		while (VIDEO_GetCurrentLine() == line && n < 100000) n++;
		mix(&n, 4);
	}
	char path[300];
	uint8_t old[32] = {0};
	snprintf(path, sizeof path, "%s/seed.bin", private_dir());
	FILE *f = fopen(path, "rb");
	if (f) { if (fread(old, 1, 32, f) != 32) mix("x", 1); fclose(f); }
	mix(old, 32);
	mbedtls_hmac_drbg_init(&drbg);
	if (mbedtls_hmac_drbg_seed_buf(&drbg, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), seed, 32)) plat_die("no random numbers");
	mbedtls_hmac_drbg_set_reseed_interval(&drbg, 0x7FFFFFFF);
	plat_random(old, 32); // for the next time
	if ((f = fopen(path, "wb"))) fwrite(old, 1, 32, f), fclose(f);
	mix("done", 4);
}

// ---- starting again ----

// Kept is what a crash does not take away. It is at the end of the second memory,
// which the program is told not to use.
enum { KEPT_MAGIC = 0x4869576B, RESERVE = 6 << 20, IMAGE_MAX = RESERVE - 4096, PAGES = 16 << 20 };
typedef struct {
	uint32_t magic;
	uint8_t *image;  // read by reload_code
	size_t size;
	uint32_t check;  // of the image
	int crashes;     // one after the other, each soon after the start
	bool clean;      // it was no crash
	char why[200], path[256], *arg;
	uint8_t stub[64], code[256];
} Kept;
static Kept *kept;
static uint8_t *pages;
extern const uint8_t reload_stub[], reload_stub_end[], reload_code[], reload_code_end[];
extern u32 __exception_setreload(int seconds) __attribute__((weak));
#define STUB ((uint8_t *)0x80001800)

void *plat_arena(size_t *n) { *n = PAGES; return pages; }
size_t plat_memory_free(void) {
	struct mallinfo m = mallinfo();
	return (size_t)m.fordblks + SYS_GetArena1Size() + SYS_GetArena2Size();
}

static uint32_t checksum(const uint8_t *d, size_t n) {
	uint32_t c = 0x811C9DC5;
	for (size_t i = 0; i + 4 <= n; i += 4) { uint32_t w; memcpy(&w, d + i, 4); c = (c ^ w) * 16777619; }
	return c;
}
// good_program says whether d is a whole program that reload_code can start.
static bool good_program(const uint8_t *d, size_t n) {
	const uint32_t *h = (const void *)d;
	bool entry = false;
	if (n < 256) return false;
	for (int i = 0; i < 18; i++) {
		uint32_t from = h[i], to = h[18 + i], len = h[36 + i];
		if (!len) continue;
		if ((from | to) & 3 || from > n || len > n - from || to < 0x80003400 || to > 0x81700000 || len > 0x81700000 - to) return false;
		if (i < 7 && h[56] >= to && h[56] < to + len) entry = true;
	}
	return entry;
}
static bool read_program(void) {
	FILE *f = fopen(kept->path, "rb");
	if (!f) return false;
	setvbuf(f, NULL, _IONBF, 0);
	uint8_t *d = xmalloc(IMAGE_MAX);
	size_t n = 0, k;
	while (n < IMAGE_MAX && (k = fread(d + n, 1, MIN((size_t)IMAGE_MAX - n, (size_t)65536), f)) > 0) n += k;
	bool ok = !ferror(f) && n < IMAGE_MAX && good_program(d, n);
	fclose(f);
	if (ok) memcpy(kept->image, d, n), kept->size = n, kept->check = checksum(d, n), DCFlushRange(kept->image, IMAGE_MAX);
	free(d);
	return ok;
}
static volatile enum { STAY, RESTART, TO_MENU, TO_LOADER, OFF } leaving;
static void put_stub(const uint8_t *s) {
	memcpy(STUB, s, 64);
	DCFlushRange(STUB, 64), ICInvalidateRange(STUB, 64);
}

static volatile uint64_t leaving_since;
bool plat_leaving(void) { return leaving != STAY; }
// start_again never returns: it goes to the part of reload_stub after the mark.
static void start_again(void) {
	u32 level;
	DCFlushRange(kept, sizeof *kept);
	_CPU_ISR_Disable(level);
	(void)level;
	((void (*)(void))(STUB + 0x18))();
}
// libogc calls __reload after it has shown a crash on the screen for some seconds.
extern void __real___reload(void);
void __wrap___reload(void);
void __wrap___reload(void) {
	if (kept && kept->size && leaving != TO_LOADER) start_again();
	__real___reload();
}
static void leave_now(void) { // on the main thread, or on any if that hangs
	if (leaving == TO_MENU) SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
	if (leaving == OFF) SYS_ResetSystem(SYS_POWEROFF, 0, 0);
	if (leaving == TO_LOADER) put_stub(kept->stub);
	else if (!kept->size) SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0); // there is nothing to start again
	else SYS_ResetSystem(SYS_SHUTDOWN, 0, 0), start_again(); // that ends what libogc started, and comes back
}
void plat_leave(void) {
	if (leaving == RESTART && kept->clean) read_program(); // perhaps there is a new one
	leave_now();
	exit(0);
}
static void leave(int how, const char *why, bool clean) {
	if (leaving == STAY) {
		snprintf(kept->why, sizeof kept->why, "%s", why);
		kept->clean = clean;
		leaving_since = plat_ms(), leaving = how;
	}
}
static void wait_for_end(void) { for (;;) plat_sleep(1000); }
void plat_restart(const char *why) { leave(RESTART, why, true); wait_for_end(); __builtin_unreachable(); }
void plat_reboot(void) { leave(TO_MENU, "", true); wait_for_end(); __builtin_unreachable(); }
void plat_exit(void) { leave(TO_LOADER, "", true); }
void plat_off(void) { leave(OFF, "", true); }
void plat_die(const char *f, ...) {
	char t[200];
	va_list a;
	va_start(a, f);
	vsnprintf(t, sizeof t, f, a);
	va_end(a);
	SYS_Report("hi-wii: %s\n", t);
	if (!kept) exit(1);
	leave(RESTART, t, false);
	wait_for_end();
	__builtin_unreachable();
}
// The last resort: the main thread should have ended the program, but hangs, too.
static void *reaper(void *arg) {
	(void)arg;
	for (;;) {
		plat_sleep(250);
		if (leaving != STAY && since(plat_ms(), leaving_since) > 8000) {
			if (leaving == RESTART && kept->size) start_again();
			leave_now();
			__real___reload();
		}
		if (kept->crashes && plat_ms() > 10 * 60 * 1000) kept->crashes = 0; // it is well
	}
	return NULL;
}

// ---- the card ----

// The cache of libfat 2 loses writes: when a request goes over the end of one of its
// pages, it does not notice that it has the next one already and loads an old copy
// from the card. So it is left out, and this is used in its place. It only keeps what
// is read in small pieces, and everything is written to the card at once.
enum { PAGE = 8, CACHED = 64, SECTOR = 512 };
static const DISC_INTERFACE *disc;
static struct { sec_t at; uint32_t used; } page[CACHED];
static uint8_t (*page_data)[PAGE * SECTOR];
static uint32_t page_time;
static Mutex disc_mu;
static void forget_pages(void) { for (int i = 0; i < CACHED; i++) page[i].at = (sec_t)-1, page[i].used = 0; }
static bool from_disc(sec_t at, sec_t n, void *d) {
	for (int i = 0; i < 3; i++) if (disc->readSectors(at, n, d)) return true;
	return false;
}
static bool disc_read(sec_t at, sec_t n, void *buffer) {
	uint8_t *d = buffer;
	bool ok = true;
	mutex_lock(&disc_mu);
	if (n > PAGE) ok = from_disc(at, n, d);
	else while (n && ok) {
		sec_t base = at & ~(sec_t)(PAGE - 1), skip = at - base, k = MIN(n, PAGE - skip);
		int oldest = 0, hit = -1;
		for (int i = 0; i < CACHED && hit < 0; i++) {
			if (page[i].at == base) hit = i;
			else if (page[i].used < page[oldest].used) oldest = i;
		}
		if (hit < 0) {
			page[oldest].at = (sec_t)-1, page[oldest].used = 0;
			if (from_disc(base, PAGE, page_data[oldest])) page[hit = oldest].at = base;
		}
		if (hit >= 0) page[hit].used = ++page_time, memcpy(d, page_data[hit] + skip * SECTOR, k * SECTOR);
		else ok = from_disc(at, k, d); // the page may go over the end of the card
		at += k, n -= k, d += k * SECTOR;
	}
	mutex_unlock(&disc_mu);
	return ok;
}
static bool disc_write(sec_t at, sec_t n, const void *d) {
	bool ok = false;
	mutex_lock(&disc_mu);
	for (int i = 0; i < 3 && !ok; i++) ok = disc->writeSectors(at, n, d);
	for (int i = 0; i < CACHED; i++) {
		if (page[i].at == (sec_t)-1 || page[i].at >= at + n || page[i].at + PAGE <= at) continue;
		if (!ok) { page[i].at = (sec_t)-1, page[i].used = 0; continue; }
		sec_t from = MAX(page[i].at, at), to = MIN(page[i].at + PAGE, at + n);
		memcpy(page_data[i] + (from - page[i].at) * SECTOR, (const uint8_t *)d + (from - at) * SECTOR, (to - from) * SECTOR);
	}
	mutex_unlock(&disc_mu);
	return ok;
}
static bool disc_start(void) { return disc->startup(); }
static bool disc_there(void) { return disc->isInserted(); }
static bool disc_clear(void) { return disc->clearStatus(); }
static bool disc_stop(void) { return disc->shutdown(); }
static bool mount(void) {
	static DISC_INTERFACE own;
	if (!page_data) mutex_init(&disc_mu), page_data = memalign(32, CACHED * sizeof *page_data);
	if (!page_data || !disc->startup() || !disc->isInserted()) return false;
	forget_pages();
	own = (DISC_INTERFACE){disc->ioType, disc->features, disc_start, disc_there, disc_read, disc_write, disc_clear, disc_stop};
	return dvmProbeMountDiscIface(card_root[0] == 's' ? "sd" : "usb", &own, 0, 0);
}
bool plat_card(void) {
	static bool there = true;
	if (there && disc->isInserted()) return true;
	if (there) there = false;
	if (fs_open_count()) return false; // these fail by and by
	fatUnmount(card_root);
	return there = mount();
}
bool plat_space(uint64_t *f, uint64_t *t) {
	char root[8];
	struct statvfs v;
	snprintf(root, sizeof root, "%s/", card_root);
	if (statvfs(root, &v)) return false;
	*f = (uint64_t)v.f_bfree * v.f_frsize, *t = (uint64_t)v.f_blocks * v.f_frsize;
	return true;
}

// ---- start ----

char plat_before[260]; // how the last run ended, "" if it did not end by itself
// plat_first has to run before anything of the Wii is used.
static int wait_first;
void plat_first(int argc, char **argv) {
	const uint8_t *s = STUB;
	Kept *old;
	memcpy(&old, s + 16, sizeof old);
	bool again = !memcmp(s + 4, "STUBHAXXHIWI", 12) && (uint32_t)old >= 0x90000000 && (uint32_t)old < 0x94000000 && !((uint32_t)old & 31) && old->magic == KEPT_MAGIC;
	uint8_t *end = again ? (uint8_t *)old : (uint8_t *)(((uint32_t)SYS_GetArena2Hi() - RESERVE - 64) & ~31u);
	pages = end - PAGES;
	SYS_SetArena2Hi(pages);
	kept = (Kept *)end;
	if (again) {
		int e = IOS_ReloadIOS(IOS_GetVersion()); // forgets everything that the last run left open
		SYS_Report("hi-wii: again, IOS %d: %d\n", IOS_GetVersion(), e);
		int n = kept->clean ? 0 : ++kept->crashes;
		snprintf(plat_before, sizeof plat_before, "%s%s", kept->clean ? "started again: " : "started again after a crash: ", *kept->why ? kept->why : "the processor stopped");
		wait_first = n > 1 ? MIN(n * 10, 300) : 0;
	} else {
		memset(kept, 0, sizeof *kept);
		kept->magic = KEPT_MAGIC;
		memcpy(kept->stub, s, 64);
		snprintf(kept->path, sizeof kept->path, "%s", argc > 0 && argv && argv[0] && strchr(argv[0], ':') ? argv[0] : "sd:/apps/hi-wii/boot.dol");
	}
	kept->image = (uint8_t *)kept + 4096;
	*kept->why = 0, kept->clean = false;
}
bool plat_start(void) {
	sleep((unsigned)wait_first); // if it crashes again and again, others should not suffer from that
	t0 = gettime();
	struct timeval tv;
	gettimeofday(&tv, NULL);
	rtc = tv.tv_sec;
	mutex_init(&time_mu), mutex_init(&io_mu), mutex_init(&dns_mu), mutex_init(&drbg_mu);

	bool ok = false;
	for (int i = 0; i < 20 && !ok; i++) { // a USB drive needs some time to wake up
		disc = &__io_wiisd, card_root = "sd:";
		if (!(ok = mount()) && i) disc = &__io_usbstorage, card_root = "usb:", ok = mount();
		if (!ok) sleep(1);
	}
	if (!ok) return false;
	snprintf(base_path, sizeof base_path, "%s/hi", card_root);

	bool fresh = read_program();
	if (!fresh && kept->size && checksum(kept->image, kept->size) != kept->check) kept->size = 0;
	if (kept->size) {
		memcpy(kept->code, reload_code, (size_t)(reload_code_end - reload_code));
		uint8_t stub[64] = {0};
		memcpy(stub, reload_stub, (size_t)(reload_stub_end - reload_stub));
		uint32_t where[2] = {(uint32_t)kept, (uint32_t)kept->code};
		memcpy(stub + 16, where, 8);
		DCFlushRange(kept, 4096), ICInvalidateRange(kept, 4096);
		put_stub(stub);
	}
	if (__exception_setreload) __exception_setreload(8);
	thread_start(reaper, NULL, 16 << 10, 100);
	return true;
}
bool plat_can_restart(void) { return kept->size; }
void plat_start_random(void) { random_init(); }
#endif
