// The dashboard: one page and the JSON behind it, for the home network and, under
// its random name, for the hi network. Everything but the page needs the password.
#include "app.h"
#include "config.h"
#include "dash_html.h"
#include "host.h"
#include "log.h"
#include "plat.h"
#include "tunnel.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define COOKIE "hi_wii"
enum { SESSION_DAYS = 30, MAX_EDIT = 256 << 10 };

// ---- who is asking ----

// my_name says whether the address in the browser is really ours. Otherwise a page
// from the internet could point its own name at the Wii and talk to it.
static bool my_name(Request *r) {
	char *h = pool_dup(&r->pool, r->host);
	char *colon = strrchr(h, ':');
	if (colon) *colon = 0;
	if (r->tunnel) return true; // the central server only sends what is for our domains
	if (!*h) return false;
	if (!h[strspn(h, "0123456789.")]) return true;
	return !strchr(h, '.') || iends(h, ".local") || iends(h, ".lan") || iends(h, ".home") || iends(h, ".home.arpa") || iends(h, ".internal") || iends(h, ".box");
}
// my_page says whether a change comes from the dashboard itself.
static bool my_page(Request *r) {
	const char *o = rq_get(r, "Origin");
	if (!*rq_get(r, "X-Hi")) return false; // no other site can send it
	if (!*o || !strcmp(o, "null")) return !*o;
	const char *h = strstr(o, "://");
	return h && ieq(h + 3, r->host);
}

static char *session(Pool *p, long long until) {
	uint8_t h[32];
	char t[65];
	config_lock();
	char *key = pool_fmt(p, "%s %s", cfg.ui_key, cfg.password); // a new password ends all sessions
	config_unlock();
	char *text = pool_fmt(p, "dashboard %lld", until);
	hmac256(key, strlen(key), text, strlen(text), h);
	hex(t, h, 32);
	return pool_fmt(p, "%lld.%s", until, t);
}
static bool logged_in(Request *r) {
	Pool *p = &r->pool;
	for (char *s = pool_dup(p, rq_get(r, "Cookie")), *next; s; s = next) {
		if ((next = strpbrk(s, ";,"))) *next++ = 0;
		s = trim(s);
		if (!starts(s, COOKIE "=")) continue;
		s += sizeof COOKIE;
		long long until = strtoll(s, NULL, 10);
		if (until < (long long)plat_time() || until > (long long)plat_time() + (SESSION_DAYS + 400) * 86400LL) continue;
		char *want = session(p, until);
		if (same_secret(s, strlen(s), want, strlen(want))) return true;
	}
	return false;
}

// Wrong passwords are counted for each address at home, and for all visitors from the
// hi network together, since those have no address. So strangers can only lock the hi
// network out, never the home.
typedef struct { uint32_t ip; bool used; int wrong; uint64_t since; } Tries;
static Tries tries[24];
static Mutex mu, one_login;
enum { TRIES = 10, TRIES_MS = 10 * 60 * 1000 };
static Tries *tries_of(uint32_t ip) { // slot 0 is the hi network
	Tries *oldest = &tries[1];
	if (!ip) return &tries[0];
	for (size_t i = 1; i < COUNT(tries); i++) {
		if (tries[i].used && tries[i].ip == ip) return &tries[i];
		if (!tries[i].used || (oldest->used && tries[i].since < oldest->since)) oldest = &tries[i];
	}
	*oldest = (Tries){.ip = ip, .used = true};
	return oldest;
}
// login_check is also what FTP asks. It returns NULL if the password is right.
const char *login_check(uint32_t ip, const char *password) {
	mutex_lock(&mu);
	Tries *t = tries_of(ip);
	if (t->wrong && plat_ms() > t->since + TRIES_MS) t->wrong = 0;
	bool locked = t->wrong >= TRIES;
	if (!locked && !t->wrong++) t->since = plat_ms(); // counted before the check, so that many at once do not help
	mutex_unlock(&mu);
	if (locked) return "There were too many wrong passwords. Try again in ten minutes.";
	mutex_lock(&one_login);
	bool ok = password_ok(password);
	mutex_unlock(&one_login);
	if (!ok) return "This password is wrong.";
	mutex_lock(&mu);
	tries_of(ip)->wrong = 0;
	mutex_unlock(&mu);
	config_lock();
	bool first = *cfg.first_password;
	*cfg.first_password = 0; // somebody knows it now, so the TV stops showing it
	config_unlock();
	if (first) config_save(SAVE_WII);
	return NULL;
}
void dash_init(void) { mutex_init(&mu), mutex_init(&one_login); }

// ---- answers ----

static void quoted(Buf *b, const char *key, const char *v) { buf_fmt(b, "\"%s\":", key), json_quote(b, v), buf_ch(b, ','); }
static void number(Buf *b, const char *key, long long v) { buf_fmt(b, "\"%s\":%lld,", key, v); }
static void yes_no(Buf *b, const char *key, bool v) { buf_fmt(b, "\"%s\":%s,", key, v ? "true" : "false"); }
static void end(Buf *b, char c) { // in place of the last comma
	if (b->n && b->p[b->n - 1] == ',') b->p[b->n - 1] = c; else buf_ch(b, c);
}
static const char *shown(const char *dir) { // without sd:
	const char *s = *card_root && starts(dir, card_root) ? dir + strlen(card_root) : dir;
	return *s ? s : "/";
}

static void json_reply(Request *r, Response *s, int status, const char *error) {
	s->status = status;
	rs_set(r, s, "Content-Type", "application/json");
	if (error) buf_free(&s->body), buf_str(&s->body, "{"), quoted(&s->body, "error", error), end(&s->body, '}');
	else if (!s->body.n) buf_str(&s->body, "{\"ok\":true}");
}

static void state(Request *r, Buf *b) {
	Pool *p = &r->pool;
	char *status, *tlds, *code, *url, *problem;
	Json *results;
	proxy_status(p, &status, &results, &tlds);
	proxy_link_state(p, &code, &url, &problem);
	SiteInfo *sites = pool_alloc(p, sizeof *sites * MAX_SITES);
	int n = host_list(sites, MAX_SITES);
	Config *c = pool_alloc(p, sizeof *c);
	config_lock();
	*c = cfg;
	config_unlock();
	buf_ch(b, '{');
	quoted(b, "version", VERSION), quoted(b, "device", c->device), quoted(b, "lan", lan_address);
	number(b, "uptime", (long long)(since(plat_ms(), app_since) / 1000)), number(b, "time", plat_time()), yes_no(b, "time_known", plat_time_known()), number(b, "zone", zone_minutes);
	number(b, "memory", (long long)plat_memory_free()), number(b, "card_free", (long long)card_free), number(b, "card_total", (long long)card_total);
	number(b, "visitors", server_visitors()), number(b, "requests", (long long)server_requests), number(b, "bytes", (long long)server_bytes);
	number(b, "connects", proxy_connects), number(b, "web_port", c->web_port);
	buf_str(b, "\"proxy\":{");
	yes_no(b, "on", c->proxy_on), quoted(b, "status", status), yes_no(b, "connected", proxy_connected());
	quoted(b, "username", *c->token ? c->username : ""), quoted(b, "server", c->server), quoted(b, "tlds", tlds);
	if (code) quoted(b, "code", code), quoted(b, "url", url);
	quoted(b, "problem", problem);
	buf_str(b, "\"forwards\":[");
	for (int i = 0; i < c->nforwards; i++) {
		Forward *f = &c->forwards[i];
		const Json *x = results;
		while (x && strcmp(x->key, f->domain)) x = x->next;
		buf_ch(b, '{');
		number(b, "port", f->port), quoted(b, "domain", f->domain), yes_no(b, "paused", f->paused);
		yes_no(b, "online", x && !*x->str), quoted(b, "reason", x ? x->str : "");
		end(b, '}'), buf_ch(b, ',');
	}
	if (c->nforwards) end(b, ']'); else buf_ch(b, ']');
	buf_str(b, "},\"dash\":{");
	const Json *x = results;
	while (x && strcmp(x->key, c->dash_domain)) x = x->next;
	quoted(b, "domain", c->dash_domain), yes_no(b, "public", c->dash_public), yes_no(b, "online", c->dash_public && x && !*x->str), quoted(b, "reason", x ? x->str : "");
	end(b, '}');
	buf_str(b, ",\"host\":{");
	yes_no(b, "on", c->host_on);
	buf_str(b, "\"sites\":[");
	for (int i = 0; i < n; i++) {
		bool running;
		const char *t = host_state(p, &sites[i], &running);
		buf_ch(b, '{');
		number(b, "port", sites[i].port), quoted(b, "dir", shown(sites[i].dir)), quoted(b, "state", t), yes_no(b, "running", running);
		yes_no(b, "stopped", sites[i].stopped), yes_no(b, "scripts", sites[i].scripts), yes_no(b, "lan", sites[i].lan);
		end(b, '}'), buf_ch(b, ',');
	}
	if (n) end(b, ']'); else buf_ch(b, ']');
	buf_str(b, "},\"ftp\":{");
	yes_no(b, "on", c->ftp_on), number(b, "port", c->ftp_port), number(b, "sessions", ftp_sessions()), yes_no(b, "whole_card", c->whole_card);
	end(b, '}'), buf_ch(b, ',');
	quoted(b, "ntp", c->ntp), number(b, "screen_minutes", c->screen_minutes), yes_no(b, "weekly", c->reboot_weekly);
	end(b, '}');
}

// ---- files ----

static void list(Request *r, Response *s) {
	Pool *p = &r->pool;
	const char *why, *path = form_get(p, r->query, "path");
	char *dir = fs_user_path(p, path ? path : "/", false, &why);
	if (!dir) { json_reply(r, s, 400, why); return; }
	FsEntry *e;
	int n = fs_list(p, dir, &e);
	if (n < 0) { json_reply(r, s, 404, errno == ENOENT ? "This folder is gone." : "This folder cannot be read."); return; }
	Buf *b = &s->body;
	buf_str(b, "{\"files\":[");
	for (int i = 0; i < n; i++) {
		if (fs_private(pool_fmt(p, "%s/%s", dir, e[i].name))) continue;
		buf_ch(b, '{');
		quoted(b, "name", e[i].name), yes_no(b, "dir", e[i].info.dir), number(b, "size", e[i].info.size), number(b, "time", e[i].info.mtime);
		end(b, '}'), buf_ch(b, ',');
	}
	if (b->p[b->n - 1] == '[') buf_ch(b, ']'); else end(b, ']');
	buf_fmt(b, ",\"more\":%s}", n >= FS_LIST ? "true" : "false");
	json_reply(r, s, 200, NULL);
}

static void download(Request *r, Response *s) {
	Pool *p = &r->pool;
	const char *why, *path = form_get(p, r->query, "path");
	bool edit = form_get(p, r->query, "edit");
	char *full = path ? fs_user_path(p, path, false, &why) : NULL;
	FsInfo st;
	if (!full || !fs_stat(full, &st) || !st.regular) { json_reply(r, s, 404, "There is no such file."); return; }
	if (edit && st.size > MAX_EDIT) { json_reply(r, s, 400, "This file is too large to edit here. Download it instead."); return; }
	if (!(s->file = fs_open(full, FS_READ))) { json_reply(r, s, 409, errno == EBUSY ? "This file is being written at this moment." : "This file cannot be read."); return; }
	s->status = 200, s->len = st.size;
	// Nothing on the card may run as a part of the dashboard, so it is only offered for saving.
	rs_set(r, s, "Content-Type", edit ? "text/plain; charset=utf-8" : "application/octet-stream");
	char *name = strrchr(path, '/');
	rs_set(r, s, "Content-Disposition", pool_fmt(p, "attachment; filename*=UTF-8''%s", query_escape(p, name ? name + 1 : path)));
}

// begin_upload runs on the network thread, before the body comes.
static bool begin_upload(Request *r) {
	Pool *p = &r->pool;
	const char *why = NULL, *path = form_get(p, r->query, "path");
	char *full = path ? fs_user_path(p, path, true, &why) : NULL, *dir = full ? pool_dup(p, full) : NULL;
	FsInfo st;
	r->upload_failed = true; // until it is open
	r->upload_to = full;
	if (!full || (fs_stat(full, &st) && st.dir)) return false;
	*strrchr(dir, '/') = 0;
	// The file only replaces the old one once all of it is there.
	r->upload_tmp = fs_temp_name(p, dir);
	r->upload = fs_open(r->upload_tmp, FS_WRITE);
	r->upload_failed = !r->upload;
	return r->upload;
}
static void end_upload(Request *r, Response *s) {
	Pool *p = &r->pool;
	FsInfo st;
	const char *err = NULL;
	if (!r->upload_to) err = "This name cannot be used on the card.";
	else if (r->upload_failed || r->body_error) err = r->upload_tmp ? "The file could not be written. Is the card full or write-protected?" : "There is a folder with this name.";
	else if (!form_get(p, r->query, "replace") && fs_stat(r->upload_to, &st)) err = "exists";
	else if (!fs_replace(r->upload_tmp, r->upload_to)) err = errno == EBUSY ? "The old file is in use at this moment. Try again." : "The file could not be renamed.";
	else {
		const char *t = form_get(p, r->query, "time");
		long when;
		if (t && parse_int(t, 315532800, 2147483647, &when)) fs_set_mtime(r->upload_to, when);
	}
	if (err && r->upload_tmp) fs_remove(r->upload_tmp);
	json_reply(r, s, !err ? 200 : !strcmp(err, "exists") ? 409 : 400, err);
}

// ---- changes ----

static const char *save(int what) { return config_save(what) ? NULL : "This works now, but it cannot be written to the card."; }
static const char *set_flag(bool *flag, const Json *j, int what) {
	config_lock();
	*flag = json_bool(j, "on", false);
	config_unlock();
	server_changed();
	return save(what);
}

static const char *settings(Pool *p, const Json *j) {
	long zone = (long)json_num(j, "zone", 0), web = (long)json_num(j, "web_port", 80), ftp = (long)json_num(j, "ftp_port", 21), screen = (long)json_num(j, "screen_minutes", 10);
	const char *device = json_str(j, "device"), *ntp = json_str(j, "ntp");
	if (!*device || utf8_len(device) > 30 || strlen(device) >= sizeof cfg.device) return "The name of the Wii needs 1 to 30 letters.";
	if (strlen(ntp) >= sizeof cfg.ntp || ntp[strspn(ntp, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-")]) return "Write the time server as a name such as pool.ntp.org.";
	if (zone < -14 * 60 || zone > 14 * 60) return "The time zone is from -14:00 to +14:00.";
	if (web < 1 || web > 65535 || ftp < 1 || ftp > 65535 || web == ftp) return "The ports must be two different numbers from 1 to 65535.";
	if (screen < 0 || screen > 1440) return "The screen can stay on for up to 1440 minutes, or always with 0.";
	SiteInfo *s = pool_alloc(p, sizeof *s * MAX_SITES);
	for (int i = 0, n = host_list(s, MAX_SITES); i < n; i++) if (s[i].port == web || s[i].port == ftp) return pool_fmt(p, "Port %d already belongs to a site.", s[i].port);
	config_lock();
	snprintf(cfg.device, sizeof cfg.device, "%s", device), snprintf(cfg.ntp, sizeof cfg.ntp, "%s", ntp);
	cfg.web_port = (int)web, cfg.ftp_port = (int)ftp, cfg.screen_minutes = (int)screen, cfg.reboot_weekly = json_bool(j, "weekly", false);
	zone_minutes = (int)zone, cfg.zone_set = true;
	config_unlock();
	server_changed();
	return save(SAVE_WII);
}

static const char *change(Request *r, Response *s, const Json *j) {
	Pool *p = &r->pool;
	const char *cmd = json_str(j, "cmd"), *domain = json_str(j, "domain"), *why = NULL, *err;
	int port = (int)json_num(j, "port", 0);
	bool on = json_bool(j, "on", false);
#define IS(x) (!strcmp(cmd, x))
	if (IS("proxy")) return set_flag(&cfg.proxy_on, j, SAVE_WII);
	if (IS("host")) return set_flag(&cfg.host_on, j, SAVE_WII);
	if (IS("ftp")) return set_flag(&cfg.ftp_on, j, SAVE_WII);
	if (IS("whole_card")) return set_flag(&cfg.whole_card, j, SAVE_WII);
	if (IS("public")) return set_flag(&cfg.dash_public, j, SAVE_WII);
	if (IS("rename_dash")) return proxy_new_dash_name(p);
	if (IS("link")) return proxy_link_start(p);
	if (IS("link_cancel")) return proxy_link_cancel(), NULL;
	if (IS("unlink")) return proxy_unlink(p);
	if (IS("server")) return proxy_server(p, json_str(j, "server"));
	if (IS("check")) {
		char *answer = "";
		if (!(err = proxy_check(p, domain, &answer))) buf_str(&s->body, "{"), quoted(&s->body, "answer", answer), end(&s->body, '}');
		return err;
	}
	if (IS("forward")) return proxy_add(p, port, domain);
	if (IS("forward_remove")) return proxy_remove(p, domain, json_bool(j, "release", false));
	if (IS("forward_pause")) return proxy_pause(p, domain, !on);
	if (IS("site")) {
		char *dir = fs_user_path(p, json_str(j, "dir"), false, &why);
		FsInfo st;
		if (!dir) return why;
		if (json_bool(j, "make", false) && !fs_stat(dir, &st) && !fs_mkdirs(p, dir)) return "The folder cannot be made.";
		return host_add(p, dir, port);
	}
	if (IS("site_remove")) return host_remove(p, port);
	if (IS("site_run")) return host_running(p, port, on);
	if (IS("site_scripts")) return host_scripts(p, port, on);
	if (IS("site_lan")) return host_lan(p, port, on);
	if (IS("settings")) return settings(p, j);
	if (IS("password")) {
		const char *fresh = json_str(j, "new");
		if ((err = login_check(r->tunnel ? 0 : r->ip, json_str(j, "old")))) return err;
		if (strlen(fresh) < 8 || strlen(fresh) > 200) return "The new password needs at least 8 characters.";
		password_set(fresh);
		log_event("the password was changed");
		long long until = (long long)plat_time() + SESSION_DAYS * 86400LL;
		rs_add(r, s, "Set-Cookie", pool_fmt(p, COOKIE "=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict", session(p, until), SESSION_DAYS * 86400));
		return save(SAVE_WII);
	}
	if (IS("log_clear")) return log_clear(), NULL;
	if (IS("restart") || IS("reboot")) return app_restart_soon(IS("reboot")), NULL;
	if (IS("mkdir")) {
		char *dir = fs_user_path(p, json_str(j, "path"), true, &why);
		FsInfo st;
		if (!dir) return why;
		if (fs_stat(dir, &st)) return "There is something with this name already.";
		return fs_mkdir(dir) ? NULL : "The folder cannot be made.";
	}
	if (IS("delete")) {
		char *path = fs_user_path(p, json_str(j, "path"), true, &why);
		if (!path) return why;
		if (fs_remove_all(path, 0)) return NULL;
		return errno == EBUSY ? "It is in use at this moment. Try again." : "Not everything could be deleted.";
	}
	if (IS("rename")) {
		char *from = fs_user_path(p, json_str(j, "path"), true, &why), *to = from ? fs_user_path(p, json_str(j, "to"), true, &why) : NULL;
		if (!to) return why;
		if (fs_rename(from, to)) return NULL;
		return errno == EEXIST ? "There is something with this name already." : errno == EBUSY ? "It is in use at this moment. Try again." : "It cannot be renamed.";
	}
#ifdef HI_TEST
	if (IS("test")) {
		const char *how = json_str(j, "how");
		log_event("TEST %s", how);
		if (!strcmp(how, "die")) plat_die("a test");
#ifdef GEKKO
		if (!strcmp(how, "crash")) __asm__ volatile("trap");
#endif
#ifdef GEKKO
		if (!strcmp(how, "screen")) {
			extern void *test_fb; extern size_t test_fb_size;
			File *f = fs_open("sd:/hi/screen.yuv", FS_WRITE);
			if (f) fs_write(f, test_fb, test_fb_size), fs_close(f);
		}
#endif
		if (!strcmp(how, "memory")) for (;;) memset(xmalloc(1 << 20), 1, 1 << 20);
		if (!strcmp(how, "hang")) for (;;) plat_sleep(1000);
		if (!strcmp(how, "spin")) for (;;) __asm__ volatile("");
		if (!strcmp(how, "net")) server_restart_network("a test");
		return NULL;
	}
#endif
	return "This version does not know this command.";
}

// ---- requests ----

static bool may_change(Request *r) { return my_name(r) && my_page(r) && logged_in(r); }

Plan plan_for(Request *r, size_t *max) {
	if (r->site) return site_plan(r, max);
	*max = 64 << 10;
	if (!strcmp(r->method, "POST")) return PLAN_READ;
	if (strcmp(r->method, "PUT") || strcmp(r->path, "/api/file") || !may_change(r)) return PLAN_IGNORE;
	begin_upload(r);
	return PLAN_UPLOAD;
}

static void dash_answer(Request *r, Response *s) {
	Pool *p = &r->pool;
	bool get = !strcmp(r->method, "GET") || !strcmp(r->method, "HEAD"), post = !strcmp(r->method, "POST");
	s->head = !strcmp(r->method, "HEAD");
	rs_set(r, s, "Cache-Control", "no-store");
	rs_set(r, s, "X-Content-Type-Options", "nosniff");
	rs_set(r, s, "X-Frame-Options", "DENY");
	rs_set(r, s, "Referrer-Policy", "no-referrer");
	rs_set(r, s, "Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; img-src data:; form-action 'none'; frame-ancestors 'none'; base-uri 'none'");
	if (!my_name(r)) {
		s->status = 403, s->reason = "the address is not one of the Wii";
		buf_fmt(&s->body, "Open the dashboard as http://%s/ instead.\n", lan_address);
		rs_set(r, s, "Content-Type", "text/plain; charset=utf-8");
		return;
	}
	if (get && !strcmp(r->path, "/")) {
		s->status = 200;
		rs_set(r, s, "Content-Type", "text/html; charset=utf-8");
		buf_add(&s->body, DASH_HTML, sizeof DASH_HTML - 1);
		return;
	}
#if defined(HI_TEST) && !defined(GEKKO)
	if (!strcmp(r->path, "/log")) { // for the comparison with the original
		log_since(&s->body, 0, "", 2000), log_clear();
		s->status = 200, s->quiet = true;
		return;
	}
#endif
	if (!starts(r->path, "/api/")) {
		s->status = 404, s->quiet = !strcmp(r->path, "/favicon.ico");
		buf_str(&s->body, "There is no such page.\n");
		rs_set(r, s, "Content-Type", "text/plain; charset=utf-8");
		return;
	}
	const char *what = r->path + 5;
	Json *j = post && r->body && !r->body_error ? json_parse(p, r->body, r->body_len) : NULL;
	if (!get && !my_page(r)) { json_reply(r, s, 403, "This request does not come from the dashboard."); return; }
	if (post && !strcmp(what, "login")) {
		const char *err = login_check(r->tunnel ? 0 : r->ip, json_str(j, "password"));
		if (err) {
			log_event("a wrong password for the dashboard, from %s", r->tunnel ? "the hi network" : "the home network");
			json_reply(r, s, 403, err);
			return;
		}
		long long until = (long long)plat_time() + SESSION_DAYS * 86400LL;
		rs_add(r, s, "Set-Cookie", pool_fmt(p, COOKIE "=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict", session(p, until), SESSION_DAYS * 86400));
		json_reply(r, s, 200, NULL);
		return;
	}
	if (!logged_in(r)) {
		s->quiet = get;
		config_lock();
		buf_str(&s->body, "{"), quoted(&s->body, "error", "Log in first."), quoted(&s->body, "device", cfg.device);
		config_unlock();
		end(&s->body, '}');
		s->status = 401;
		rs_set(r, s, "Content-Type", "application/json");
		return;
	}
	s->user = "owner";
	if (post && !strcmp(what, "logout")) {
		rs_add(r, s, "Set-Cookie", COOKIE "=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
		json_reply(r, s, 200, NULL);
	} else if (get && !strcmp(what, "state")) {
		s->quiet = true;
		state(r, &s->body);
		json_reply(r, s, 200, NULL);
	} else if (get && !strcmp(what, "log")) {
		s->quiet = true;
		const char *from = form_get(p, r->query, "from"), *filter = form_get(p, r->query, "filter");
		Buf t = {0};
		uint64_t next = log_since(&t, from ? strtoull(from, NULL, 10) : 0, filter ? filter : "", 500);
		buf_str(&s->body, "{\"text\":");
		json_quoten(&s->body, buf_c(&t), t.n);
		buf_fmt(&s->body, ",\"next\":%llu}", (unsigned long long)next);
		buf_free(&t);
		json_reply(r, s, 200, NULL);
	} else if (get && !strcmp(what, "files")) s->quiet = true, list(r, s);
	else if (get && !strcmp(what, "file")) download(r, s);
	else if (!strcmp(r->method, "PUT") && !strcmp(what, "file")) end_upload(r, s);
	else if (post && !strcmp(what, "do")) {
		if (!j) { json_reply(r, s, 400, "This request is broken."); return; }
		const char *err = change(r, s, j);
		if (err) s->reason = pool_fmt(p, "%s: %s", json_str(j, "cmd"), err);
		json_reply(r, s, err ? 400 : 200, err);
	} else json_reply(r, s, 404, "There is no such page.");
}

void answer(Request *r, Response *s) { if (r->site) site_answer(r, s); else dash_answer(r, s); }
void answered(Request *r, Response *s) {
	if (s->quiet) return;
	int port = r->site ? site_port(r->site) : cfg.web_port;
	log_request(r, s, port);
}
