// Starts everything and keeps it healthy for months: the clock, the network, the
// card and the log.
#include "app.h"
#include "config.h"
#include "host.h"
#include "log.h"
#include "plat.h"
#include "tunnel.h"
#ifdef GEKKO
#include "plat_wii.h"
#endif

#include <stdlib.h>

uint64_t card_free, card_total, app_since;
static uint64_t restart_at;
static bool restart_all;

void app_init(void) {
	if (!app_since) app_since = plat_ms();
	log_init(), fs_init();
	Pool p = {0};
	fs_mkdirs(&p, private_dir());
	pool_free(&p);
#ifdef GEKKO
	plat_start_random();
#endif
	proxy_init(), dash_init(), host_init(), config_load();
	log_event("hi-wii " VERSION " started");
}
void app_restart_soon(bool reboot) { restart_all = reboot; __atomic_store_n(&restart_at, plat_ms() + 1000, __ATOMIC_RELEASE); }

// A restart must not come in the middle of writing a file.
void app_stop(const char *why) {
	log_event("%s", why);
	log_flush();
	for (int i = 0; i < 50 && fs_writing(); i++) plat_sleep(100);
}

// ask_time asks a time server, as SNTP. It also shows whether the network works.
static bool ask_time(void) {
	char host[80];
	config_lock();
	memcpy(host, cfg.ntp, sizeof host);
	config_unlock();
	if (!*host) return false;
	uint32_t ip = net_lookup(host);
	int s = ip ? net_udp() : -1;
	if (s < 0) return false;
	uint8_t q[48] = {0x23}, a[48];
	plat_random(q + 40, 8); // comes back, so that nobody else can answer
	bool ok = false;
	if (net_udp_send(s, ip, 123, q, 48) == 48) {
		NetPoll p = {.s = s, .in = true};
		net_wait(&p, 1, 4000);
		if (p.rin && net_get(s, a, 48) == 48 && (a[0] & 7) == 4 && a[0] >> 6 != 3 && a[1] && a[1] < 16 && !memcmp(a + 24, q + 40, 8)) {
			uint32_t t = (uint32_t)a[40] << 24 | (uint32_t)a[41] << 16 | (uint32_t)a[42] << 8 | a[43];
			int64_t utc = (int64_t)t - 2208988800LL + (t < 0x80000000u ? 0x100000000LL : 0);
			if (utc > 1700000000 && utc < 0x7FFFFFFF) plat_set_time((time_t)utc), ok = true;
		}
	}
	net_shut(s);
	// The clock of the Wii tells the time zone, until somebody chooses one.
	config_lock();
	bool guess = ok && !cfg.zone_set;
	int zone = guess ? plat_clock_zone() : 0;
	if (guess && zone >= -14 * 60 && zone <= 14 * 60) zone_minutes = zone, cfg.zone_set = true; else guess = false;
	config_unlock();
	if (guess) config_save(SAVE_WII);
	return ok;
}

enum { MINUTE = 60 * 1000 };
static void *maintain(void *arg) {
	(void)arg;
	uint64_t clock_at = 0, flush_at = 0, space_at = 0, seen_at = plat_ms();
	int failed = 0;
	bool card = true, internet = false;
	for (;; plat_sleep(500)) {
		uint64_t now = plat_ms(), at = __atomic_load_n(&restart_at, __ATOMIC_ACQUIRE);
		if (at && now >= at) {
			app_stop(restart_all ? "the Wii restarts" : "the program restarts");
			if (restart_all) plat_reboot(); else plat_restart("as asked");
		}
		if (now >= flush_at) {
			flush_at = now + 30 * 1000;
			bool there = plat_card();
			if (there != card) log_event(there ? "the card is back" : "the card is gone");
			if ((card = there)) log_flush();
		}
		if (card && now >= space_at) space_at = now + 10 * MINUTE, plat_space(&card_free, &card_total);

		// Weekly, at four in the night, if asked to: some people like it better.
		config_lock();
		bool weekly = cfg.reboot_weekly, linked = *cfg.token && cfg.proxy_on;
		config_unlock();
		struct tm t;
		local_time(plat_time(), &t);
		if (weekly && plat_time_known() && now > 7ull * 24 * 3600 * 1000 - 12 * 3600 * 1000 && t.tm_hour == 4) app_restart_soon(false);

		if (!*lan_address) { seen_at = now, clock_at = MIN(clock_at, now + 2000); continue; }
		if (now >= clock_at) {
			bool ok = ask_time();
			now = plat_ms();
			if (ok) seen_at = now, internet = true;
			clock_at = now + (ok ? 6 * 60 * MINUTE : plat_time_known() ? 15 * MINUTE : 20 * 1000);
		}
		// Is the network still there? The Wii's own system sometimes loses it without
		// saying so. The first cure is to start it again, the second to start everything.
		// A home without internet looks the same, so there it happens rarely.
		if (proxy_connected()) seen_at = now, failed = 0, internet = true;
		if (server_heard > seen_at) seen_at = server_heard, failed = 0;
		if (since(now, seen_at) <= (internet ? linked ? 4 : 20 : 360) * MINUTE) continue;
		bool ok = ask_time(); // or is only the central server away?
		seen_at = plat_ms();
		if (ok) { failed = 0, internet = true; continue; }
		if (++failed == 12 && internet) app_stop("the network does not come back, so everything restarts"), plat_restart("no network");
		server_restart_network("nothing was heard for a long time");
	}
	return NULL;
}

// The watchdog looks whether the network thread still goes round.
static void *watch(void *arg) {
	(void)arg;
	for (;;) {
		plat_sleep(5000);
		if (since(plat_ms(), server_beat()) > 90 * 1000) plat_die("the network thread hangs");
		if (work_stuck()) plat_die("an answer takes forever");
	}
	return NULL;
}

void app_start(void) {
	work_init(), server_init(), ftp_start(), proxy_start();
	thread_start(maintain, NULL, 48 << 10, PRIO_WORK);
	thread_start(watch, NULL, 16 << 10, PRIO_WATCH);
}
