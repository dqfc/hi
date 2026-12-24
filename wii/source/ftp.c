// FTP, for putting files on the card from the home network. The name does not
// matter, the password is that of the dashboard. Three people can use it at once.
#include "app.h"
#include "config.h"
#include "fs.h"
#include "host.h"
#include "http.h"
#include "log.h"
#include "plat.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

enum { SESSIONS = 3, IDLE = 5 * 60 * 1000, STALLED = 60 * 1000, BLOCK = 32 << 10, PASV_FIRST = 50000, PASV_COUNT = 200 };

typedef struct {
	int s, listen, data;    // sockets, -1 if none
	uint32_t ip, port_ip; int port; // of the client; port for PORT
	bool in, gone;          // logged in
	char user[32];
	char cwd[1024], from[1024];
	int64_t rest;
	char line[2048]; size_t n; // what the client sent
	bool skipping;          // the rest of a line that was too long
	Pool pool;              // for one command
} Session;

static Mutex mu;
static Cond cond;
static struct { int s; uint32_t ip; } queue[SESSIONS];
static int queued, active;
static bool paused;
void ftp_pause(bool p) { __atomic_store_n(&paused, p, __ATOMIC_RELEASE); }
int ftp_sessions(void) { return __atomic_load_n(&active, __ATOMIC_RELAXED); }
static bool closed(int *port) {
	config_lock();
	bool on = cfg.ftp_on;
	if (port) *port = cfg.ftp_port;
	config_unlock();
	return !on || __atomic_load_n(&paused, __ATOMIC_ACQUIRE) || !*lan_address;
}

// ---- sending and receiving ----

static bool put_all(Session *f, int s, const char *d, size_t n) {
	uint64_t moved = plat_ms();
	while (n && !f->gone) {
		int k = net_put(s, d, (int)MIN(n, 16384));
		if (k > 0) { d += k, n -= (size_t)k, moved = plat_ms(); continue; }
		if (k != NET_AGAIN || since(plat_ms(), moved) > STALLED || closed(NULL)) return false;
		NetPoll p = {.s = s, .out = true};
		net_wait(&p, 1, 500);
	}
	return !n;
}
static void say(Session *f, const char *format, ...) PRINTF(2, 3);
static void say(Session *f, const char *format, ...) {
	va_list a;
	va_start(a, format);
	Buf b = {0};
	buf_vfmt(&b, format, a);
	va_end(a);
	for (size_t i = 0; i < b.n; i++) if (b.p[i] == '\r' || (b.p[i] == '\n' && b.p[i + 1] != ' ' && !isdigit((uint8_t)b.p[i + 1]))) b.p[i] = '?';
	buf_str(&b, "\r\n");
	if (!put_all(f, f->s, b.p, b.n)) f->gone = true;
	buf_free(&b);
}

// more reads from the client without waiting.
static void more(Session *f) {
	if (f->n >= sizeof f->line - 1) { // too long for anything we know
		f->n = 0, f->skipping = true;
	}
	int k = net_get(f->s, f->line + f->n, (int)(sizeof f->line - 1 - f->n));
	if (k == NET_AGAIN) return;
	if (k <= 0) { f->gone = true; return; }
	size_t o = f->n;
	for (size_t i = f->n; i < f->n + (size_t)k; i++) { // without the commands of Telnet
		uint8_t c = (uint8_t)f->line[i];
		if (c == 0xFF || c == 0xF4 || c == 0xF2) continue; // none of them is UTF-8, or only in rare names
		if (!c) c = '?';
		f->line[o++] = (char)c;
	}
	f->n = o, f->line[o] = 0;
}
// next_line waits for a command. It returns NULL if there will be none.
static char *next_line(Session *f) {
	uint64_t start = plat_ms();
	while (!f->gone) {
		char *end = f->n ? memchr(f->line, '\n', f->n) : NULL;
		if (end) {
			size_t n = (size_t)(end - f->line);
			char *l = pool_dupn(&f->pool, f->line, n);
			memmove(f->line, end + 1, f->n -= n + 1);
			f->line[f->n] = 0;
			if (f->skipping) { f->skipping = false; return "?"; }
			if (n && l[n - 1] == '\r') l[n - 1] = 0;
			return l;
		}
		if (closed(NULL)) { say(f, "421 The FTP server was stopped."); return NULL; }
		if (since(plat_ms(), start) > (f->in ? IDLE : 60000)) { say(f, "421 Nothing happened for too long."); return NULL; }
		NetPoll p = {.s = f->s, .in = true};
		net_wait(&p, 1, 500);
		if (p.bad) return NULL;
		if (p.rin) more(f);
	}
	return NULL;
}

// ---- the second connection, for files and lists ----

static void data_end(Session *f) {
	net_shut(f->data), net_shut(f->listen);
	f->data = f->listen = -1, f->port = 0;
}
static int passive(Session *f) {
	static unsigned next;
	data_end(f);
	for (int i = 0; i < 12; i++) {
		int port = PASV_FIRST + (int)(__atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % PASV_COUNT);
		if ((f->listen = net_tcp_listen(port, false)) >= 0) return port;
	}
	f->listen = -1;
	return 0;
}
static bool data_open(Session *f) {
	if (f->port) f->data = net_tcp_connect(f->port_ip, f->port, 15000);
	uint64_t start = plat_ms();
	while (f->listen >= 0 && f->data < 0 && !f->gone && !closed(NULL) && since(plat_ms(), start) < 20000) {
		uint32_t ip = 0;
		int s = net_tcp_accept(f->listen, &ip);
		if (s >= 0 && ip == f->ip) { f->data = s; break; }
		if (s >= 0) { net_shut(s); continue; } // somebody else wants the file
		if (s != NET_AGAIN) break;
		NetPoll p[2] = {{.s = f->listen, .in = true}, {.s = f->s}};
		net_wait(p, 1, 500);
	}
	net_shut(f->listen);
	f->listen = -1, f->port = 0;
	if (f->data < 0) f->data = -1;
	return f->data >= 0;
}
// aborted looks whether the client wants to stop a transfer.
static bool aborted(Session *f) {
	NetPoll p = {.s = f->s, .in = true};
	net_wait(&p, 1, 0);
	if (p.rin) more(f);
	return f->gone || (f->n && memmem(f->line, f->n, "ABOR", 4));
}

static void send_file(Session *f, const char *full) {
	FsInfo st;
	File *file = fs_stat(full, &st) && st.regular ? fs_open(full, FS_READ) : NULL;
	if (!file || (f->rest && !fs_seek(file, MIN(f->rest, st.size)))) {
		if (file) fs_close(file);
		say(f, "550 This file cannot be read.");
		return;
	}
	say(f, "150 Here it comes (%lld bytes).", (long long)st.size);
	bool ok = data_open(f);
	char *b = xmalloc(BLOCK);
	int k = 0;
	while (ok && (k = fs_read(file, b, BLOCK)) > 0) ok = put_all(f, f->data, b, (size_t)k) && !aborted(f);
	free(b);
	fs_close(file);
	if (ok && k < 0) say(f, "451 The file cannot be read to its end.");
	else say(f, ok ? "226 Done." : f->data < 0 ? "425 The data connection could not be opened." : "426 The transfer was broken off.");
}

static void take_file(Session *f, const char *full, const char *shown, bool append) {
	Pool *p = &f->pool;
	FsInfo st;
	bool there = fs_stat(full, &st), direct = append || f->rest;
	if (there && st.dir) { say(f, "553 There is a folder with this name."); return; }
	// The old file stays until all of the new one is there.
	char *dir = pool_dup(p, full), *to = (char *)full;
	*strrchr(dir, '/') = 0;
	if (!direct) to = fs_temp_name(p, dir);
	File *file = fs_open(to, append ? FS_APPEND : direct && there ? FS_UPDATE : FS_WRITE);
	if (!file || (f->rest && !append && !fs_seek(file, f->rest))) {
		bool busy = !file && errno == EBUSY;
		if (file) fs_close(file);
		say(f, busy ? "450 The file is in use at this moment." : "553 The file cannot be written.");
		return;
	}
	say(f, "150 Send it.");
	bool ok = data_open(f), full_card = false;
	int64_t total = 0;
	char *b = xmalloc(BLOCK);
	size_t n = 0;
	uint64_t moved = plat_ms(), looked = moved;
	while (ok) {
		int k = net_get(f->data, b + n, (int)MIN(BLOCK - n, (size_t)16384));
		if (k > 0) n += (size_t)k, total += k, moved = plat_ms();
		if (n == BLOCK || (!k && n)) {
			if (!fs_write(file, b, n)) { full_card = true, ok = false; break; }
			n = 0;
		}
		if (!k) break;
		if (k == NET_ERR || (k == NET_AGAIN && since(plat_ms(), moved) > STALLED) || closed(NULL)) ok = false;
		if (ok && since(plat_ms(), looked) > 500) looked = plat_ms(), ok = !aborted(f);
		if (ok && k == NET_AGAIN) {
			NetPoll w = {.s = f->data, .in = true};
			net_wait(&w, 1, 500);
		}
	}
	free(b);
	if (!fs_close(file)) full_card = true, ok = false;
	if (ok && !direct && !fs_replace(to, full)) {
		fs_remove(to);
		say(f, "450 The old file is in use at this moment.");
		return;
	}
	if (!ok && !direct) fs_remove(to);
	if (ok) log_note("FTP: %s was uploaded (%lld bytes)", shown, (long long)total);
	say(f, ok ? "226 Done." : full_card ? "452 The file cannot be written. Is the card full?" : f->data < 0 ? "425 The data connection could not be opened." : "426 The transfer was broken off.");
}

// ---- lists ----

static void row(Buf *b, const char *kind, const FsEntry *e) {
	struct tm t;
	static const char *const MONTH[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	if (*kind == 'N') buf_str(b, e->name);
	else if (*kind == 'M') {
		gmtime_r(&e->info.mtime, &t);
		buf_fmt(b, "type=%s;", e->info.dir ? "dir" : "file");
		if (!e->info.dir) buf_fmt(b, "size=%lld;", (long long)e->info.size);
		buf_fmt(b, "modify=%04d%02d%02d%02d%02d%02d;perm=%s; %s", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, e->info.dir ? "cdeflmp" : "adfrw", e->name);
	} else {
		char when[12];
		local_time(e->info.mtime, &t);
		if (llabs((long long)plat_time() - (long long)e->info.mtime) > 180 * 86400LL) snprintf(when, sizeof when, " %d", (t.tm_year + 1900) % 100000);
		else snprintf(when, sizeof when, "%02d:%02d", t.tm_hour % 100, t.tm_min % 100);
		buf_fmt(b, "%s 1 hi hi %lld %s %2d %s %s", e->info.dir ? "drwxr-xr-x" : "-rw-r--r--", (long long)e->info.size, MONTH[t.tm_mon % 12], t.tm_mday, when, e->name);
	}
	buf_str(b, "\r\n");
}
static void send_list(Session *f, const char *kind, const char *full) {
	Pool *p = &f->pool;
	FsInfo st;
	FsEntry *e, one;
	int n = 1;
	if (!fs_stat(full, &st)) { say(f, "550 There is no such folder."); return; }
	if (st.dir) n = fs_list(p, full, &e);
	else one = (FsEntry){strrchr(full, '/') + 1, st}, e = &one;
	if (n < 0) { say(f, "550 This folder cannot be read."); return; }
	Buf b = {0};
	for (int i = 0; i < n; i++) if (!st.dir || !fs_private(pool_fmt(p, "%s/%s", full, e[i].name))) row(&b, kind, &e[i]);
	say(f, "150 Here is the list.");
	bool ok = data_open(f) && (!b.n || put_all(f, f->data, b.p, b.n));
	buf_free(&b);
	say(f, ok ? "226 Done." : f->data < 0 ? "425 The data connection could not be opened." : "426 The transfer was broken off.");
}

// ---- commands ----

static bool need_data(Session *f) {
	if (f->listen >= 0 || f->port) return true;
	say(f, "425 Send PASV or PORT first.");
	return false;
}

static bool command(Session *f, char *line) {
	Pool *p = &f->pool;
	char *arg = strchr(line, ' ');
	if (arg) *arg++ = 0; else arg = "";
	for (char *c = line; *c; c++) *c = (char)toupper((uint8_t)*c);
#define IS(x) (!strcmp(line, x))
	if (IS("USER")) {
		f->in = false;
		snprintf(f->user, sizeof f->user, "%s", arg);
		say(f, "331 Now the password of the dashboard.");
		return true;
	}
	if (IS("PASS")) {
		const char *bad = login_check(f->ip, arg);
		if (bad) {
			log_event("a wrong password for FTP, from the home network");
			plat_sleep(1000);
			say(f, "530 %s", bad);
			return true;
		}
		f->in = true;
		FsInfo st;
		const char *why;
		config_lock();
		bool whole = cfg.whole_card;
		config_unlock();
		char *home = fs_user_path(p, base_path + strlen(card_root), false, &why);
		snprintf(f->cwd, sizeof f->cwd, "%s", whole && home && fs_stat(home, &st) && st.dir ? base_path + strlen(card_root) : "/");
		log_event("FTP: somebody logged in");
		say(f, "230 Welcome.");
		return true;
	}
	if (IS("QUIT")) { say(f, "221 Goodbye."); return false; }
	if (IS("NOOP")) { say(f, "200 Yes?"); return true; }
	if (IS("SYST")) { say(f, "215 UNIX Type: L8"); return true; }
	if (IS("FEAT")) { say(f, "211-These:\n UTF8\n SIZE\n MDTM\n MFMT\n REST STREAM\n EPSV\n EPRT\n MLST type*;size*;modify*;perm*;\n211 End"); return true; }
	if (IS("OPTS")) { say(f, istarts(arg, "UTF8") || istarts(arg, "MLST") ? "200 Yes." : "501 No."); return true; }
	if (IS("AUTH") || IS("PROT") || IS("PBSZ")) { say(f, "502 There is no encryption. Use this only at home."); return true; }
	if (!f->in) { say(f, "530 Log in first."); return true; }

	if (IS("TYPE") || IS("STRU") || IS("MODE")) { say(f, "200 Yes."); return true; }
	if (IS("ALLO")) { say(f, "202 There is no need."); return true; }
	if (IS("SITE")) { say(f, istarts(arg, "CHMOD") ? "200 The card has no permissions." : "502 There is nothing of that kind."); return true; }
	if (IS("STAT") && !*arg) { say(f, "211 All is well."); return true; }
	if (IS("ABOR")) { data_end(f); say(f, "226 Nothing is running."); return true; }
	if (IS("REST")) {
		char *e;
		long long at = strtoll(arg, &e, 10);
		if (!isdigit((uint8_t)*arg) || *e || at < 0 || at > 0xFFFFFFFFLL) say(f, "501 This is not a place in a file.");
		else f->rest = at, say(f, "350 From %lld on.", at);
		return true;
	}
	if (IS("PASV") || IS("EPSV")) {
		int port = passive(f);
		uint32_t ip = net_ip();
		if (!port) say(f, "425 No connection is free at this moment.");
		else if (IS("EPSV")) say(f, "229 Connect to (|||%d|)", port);
		else say(f, "227 Connect to (%u,%u,%u,%u,%d,%d)", (unsigned)(ip >> 24), (unsigned)(ip >> 16 & 255), (unsigned)(ip >> 8 & 255), (unsigned)(ip & 255), port >> 8, port & 255);
		return true;
	}
	if (IS("PORT") || IS("EPRT")) {
		unsigned a[6], port = 0, ip = 0;
		if (IS("PORT") && sscanf(arg, "%u,%u,%u,%u,%u,%u", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) == 6 && a[0] < 256 && a[1] < 256 && a[2] < 256 && a[3] < 256 && a[4] < 256 && a[5] < 256)
			ip = a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3], port = a[4] << 8 | a[5];
		else if (IS("EPRT") && sscanf(arg, "|1|%u.%u.%u.%u|%u|", &a[0], &a[1], &a[2], &a[3], &a[4]) == 5 && a[0] < 256 && a[1] < 256 && a[2] < 256 && a[3] < 256 && a[4] < 65536)
			ip = a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3], port = a[4];
		data_end(f);
		if (ip != f->ip || port < 1024) say(f, // the Wii must not talk to others
			"501 Only to your own address, from port 1024 on.");
		else f->port_ip = ip, f->port = (int)port, say(f, "200 Yes.");
		return true;
	}
	if (IS("PWD") || IS("XPWD")) {
		Buf b = {0};
		for (const char *c = f->cwd; *c; c++) { if (*c == '"') buf_ch(&b, '"'); buf_ch(&b, *c); }
		say(f, "257 \"%s\" is where you are.", buf_c(&b));
		buf_free(&b);
		return true;
	}

	static const char *const PATHS[] = {"CWD", "XCWD", "CDUP", "XCUP", "LIST", "NLST", "MLSD", "MLST", "STAT", "RETR", "STOR", "APPE", "DELE", "MKD", "XMKD", "RMD", "XRMD", "RNFR", "RNTO", "SIZE", "MDTM", "MFMT"};
	bool known = false;
	for (size_t i = 0; i < COUNT(PATHS); i++) known |= IS(PATHS[i]);
	if (!known) { say(f, "502 This command is not known here."); return true; }

	bool lists = IS("LIST") || IS("NLST") || IS("MLSD") || IS("STAT");
	bool changes = IS("STOR") || IS("APPE") || IS("DELE") || IS("MKD") || IS("XMKD") || IS("RMD") || IS("XRMD") || IS("RNFR") || IS("RNTO") || IS("MFMT");
	if (IS("CDUP") || IS("XCUP")) arg = "..";
	while (lists && *arg == '-') arg += strcspn(arg, " "), arg += strspn(arg, " ");
	long when = 0;
	if (IS("MFMT")) {
		int y, m, d, h, i, s;
		char *name = strchr(arg, ' ');
		char date[60];
		if (!name || sscanf(arg, "%4d%2d%2d%2d%2d%2d", &y, &m, &d, &h, &i, &s) != 6 || y < 1980 || m < 1 || m > 12) { say(f, "501 Write the time as YYYYMMDDhhmmss."); return true; }
		static const char *const M[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
		snprintf(date, sizeof date, "Mon, %02d %s %04d %02d:%02d:%02d GMT", d, M[m - 1], y, h, i, s);
		when = (long)http_parse_date(date);
		arg = name + 1;
	}
	if (!*arg && !lists && !IS("MLST")) { say(f, "501 A name is missing."); return true; }
	const char *why = "";
	char *path = path_clean(p, *arg == '/' ? arg : pool_fmt(p, "%s/%s", f->cwd, arg));
	char *full = strlen(path) < sizeof f->cwd ? fs_user_path(p, path, changes, &why) : NULL;
	FsInfo st = {0};
	if (!full) { say(f, "550 %s", *why ? why : "This path is too long."); return true; }
	bool there = fs_stat(full, &st);

	if (IS("CWD") || IS("XCWD") || IS("CDUP") || IS("XCUP")) {
		if (!there || !st.dir) say(f, "550 There is no such folder.");
		else snprintf(f->cwd, sizeof f->cwd, "%s", path), say(f, "250 Yes.");
	} else if (IS("STAT")) say(f, "502 Use LIST.");
	else if (IS("MLST")) {
		if (!there) { say(f, "550 There is no such file."); return true; }
		Buf b = {0};
		FsEntry e = {path, st};
		row(&b, "M", &e);
		b.p[b.n - 2] = 0;
		say(f, "250-This is it:\n %s\n250 End", b.p);
		buf_free(&b);
	} else if (lists || IS("RETR") || IS("STOR") || IS("APPE")) {
		if (need_data(f)) {
			if (lists) send_list(f, IS("NLST") ? "N" : IS("MLSD") ? "M" : "L", full);
			else if (IS("RETR")) send_file(f, full);
			else take_file(f, full, path, IS("APPE"));
		}
		f->rest = 0;
		data_end(f);
	} else if (IS("SIZE")) {
		if (there && st.regular) say(f, "213 %lld", (long long)st.size); else say(f, "550 There is no such file.");
	} else if (IS("MDTM")) {
		struct tm t;
		gmtime_r(&st.mtime, &t);
		if (there) say(f, "213 %04d%02d%02d%02d%02d%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec); else say(f, "550 There is no such file.");
	} else if (IS("MFMT")) {
		if (there && when > 0 && fs_set_mtime(full, when)) say(f, "213 Done."); else say(f, "550 The time cannot be set.");
	} else if (IS("DELE")) {
		if (there && !st.dir && fs_remove(full)) log_note("FTP: %s was deleted", path), say(f, "250 Done.");
		else say(f, there && errno == EBUSY ? "450 The file is in use at this moment." : "550 The file cannot be deleted.");
	} else if (IS("RMD") || IS("XRMD")) {
		if (there && st.dir && fs_remove(full)) say(f, "250 Done."); else say(f, "550 The folder cannot be deleted. It has to be empty.");
	} else if (IS("MKD") || IS("XMKD")) {
		if (!there && fs_mkdir(full)) say(f, "257 \"%s\" was made.", path); else say(f, "550 The folder cannot be made.");
	} else if (IS("RNFR")) {
		if (there) snprintf(f->from, sizeof f->from, "%s", full), say(f, "350 And the new name?"); else say(f, "550 There is no such file.");
		return true;
	} else if (IS("RNTO")) {
		FsInfo old;
		bool ok = *f->from && fs_stat(f->from, &old) && (there && !st.dir && !old.dir && !same_name(f->from, full) ? fs_replace(f->from, full) : fs_rename(f->from, full));
		if (ok) say(f, "250 Done."); else say(f, "550 It cannot be renamed.");
	}
	if (!IS("RNFR")) *f->from = 0;
	return true;
}

// ---- threads ----

static void *serve(void *arg) {
	(void)arg;
	Session *f = xmalloc(sizeof *f);
	for (;;) {
		mutex_lock(&mu);
		while (!queued) cond_wait(&cond, &mu, 1000);
		int s = queue[0].s;
		uint32_t ip = queue[0].ip;
		memmove(queue, queue + 1, sizeof *queue * (size_t)--queued);
		mutex_unlock(&mu);
		memset(f, 0, sizeof *f);
		f->s = s, f->ip = ip, f->listen = f->data = -1;
		strcpy(f->cwd, "/");
		say(f, "220 FTP of the Wii. The password is that of the dashboard.");
		for (char *l; !f->gone && (l = next_line(f)) && command(f, l);) pool_free(&f->pool);
		pool_free(&f->pool);
		data_end(f);
		net_end(f->s);
		net_shut(f->s);
		__atomic_sub_fetch(&active, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}
static void *listener(void *arg) {
	(void)arg;
	int s = -1, port = 0;
	bool told = false;
	for (;;) {
		int want;
		if (closed(&want) || want != port) {
			if (s >= 0) net_shut(s);
			s = -1, port = want, told = false;
			if (closed(NULL)) { plat_sleep(500); continue; }
		}
		if (s < 0 && (s = net_tcp_listen(port, false)) < 0) {
			if (!told) log_event("FTP: port %d cannot be opened", port);
			s = -1, told = true;
			plat_sleep(5000);
			continue;
		}
		NetPoll p = {.s = s, .in = true};
		net_wait(&p, 1, 500);
		uint32_t ip = 0;
		int c = p.rin ? net_tcp_accept(s, &ip) : NET_AGAIN;
		if (p.bad || c == NET_ERR) { net_shut(s), s = -1, plat_sleep(1000); continue; }
		if (c < 0) continue;
		if (__atomic_load_n(&active, __ATOMIC_RELAXED) >= SESSIONS || net_open() > MAX_SOCKETS - 4) {
			net_put(c, "421 Too many people are here. Try again later.\r\n", 48);
			net_end(c), net_shut(c);
			continue;
		}
		__atomic_add_fetch(&active, 1, __ATOMIC_RELAXED);
		mutex_lock(&mu);
		queue[queued].s = c, queue[queued++].ip = ip;
		cond_wake(&cond);
		mutex_unlock(&mu);
	}
	return NULL;
}
void ftp_start(void) {
	mutex_init(&mu), cond_init(&cond);
	for (int i = 0; i < SESSIONS; i++) thread_start(serve, NULL, 48 << 10, PRIO_WORK);
	thread_start(listener, NULL, 16 << 10, PRIO_WORK);
}
