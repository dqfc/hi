#include "config.h"
#include "fs.h"
#include "log.h"
#include "plat.h"
#include "tunnel.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "mbedtls/pkcs5.h"

Config cfg;
static Mutex mu, save_mu;
static uint32_t gen;
void config_lock(void) { mutex_lock(&mu); }
void config_unlock(void) { mutex_unlock(&mu); }
uint32_t config_gen(void) { return __atomic_load_n(&gen, __ATOMIC_ACQUIRE); }

#define COPY(field, value) snprintf(field, sizeof field, "%s", value)

void random_name(char *out, size_t n) {
	static const char C[] = "abcdefghijklmnopqrstuvwxyz0123456789";
	for (size_t i = 0; i < n;) {
		uint8_t b;
		plat_random(&b, 1);
		int most = i ? 36 : 26;
		if (b < 256 / most * most) out[i++] = C[b % most];
	}
	out[n] = 0;
}

static Json *load(Pool *p, const char *name) {
	size_t n;
	char *path = pool_fmt(p, "%s/%s", private_dir(), name), *s = fs_load(p, path, 1 << 20, &n);
	if (!s) return NULL;
	Json *j = json_parse(p, s, n);
	if (!j) {
		// Never write over a file that may only need repair.
		log_event("%s cannot be understood; it was renamed to %s.bad", name, name);
		fs_replace(path, pool_fmt(p, "%s.bad", path));
	}
	return j;
}

void config_load(void) {
	mutex_init(&mu), mutex_init(&save_mu);
	Pool p = {0};
	Json *j = load(&p, "hi-proxy.json");
	COPY(cfg.server, *json_str(j, "server") ? json_str(j, "server") : DEFAULT_SERVER);
	COPY(cfg.username, json_str(j, "username"));
	COPY(cfg.token, json_str(j, "token"));
	COPY(cfg.ui_key, json_str(j, "ui_key"));
	Json *f = json_get(j, "forwards");
	for (f = f ? f->child : NULL; f && cfg.nforwards < MAX_FORWARDS; f = f->next) {
		Forward *w = &cfg.forwards[cfg.nforwards++];
		w->port = (int)json_num(f, "port", 0), w->paused = json_bool(f, "paused", false);
		COPY(w->domain, json_str(f, "domain"));
	}
	j = load(&p, "wii.json");
	cfg.proxy_on = json_bool(j, "proxy", true), cfg.host_on = json_bool(j, "host", true), cfg.ftp_on = json_bool(j, "ftp", true);
	cfg.whole_card = json_bool(j, "whole_card", true), cfg.reboot_weekly = json_bool(j, "restart_weekly", false);
	cfg.web_port = (int)json_num(j, "web_port", 80), cfg.ftp_port = (int)json_num(j, "ftp_port", 21);
	cfg.screen_minutes = (int)json_num(j, "screen_minutes", 10);
	zone_minutes = (int)json_num(j, "zone", 0);
	cfg.zone_set = json_get(j, "zone");
	COPY(cfg.device, *json_str(j, "device") ? json_str(j, "device") : "Wii");
	COPY(cfg.ntp, json_get(j, "ntp") ? json_str(j, "ntp") : "pool.ntp.org");
	COPY(cfg.password, json_str(j, "password"));
	COPY(cfg.first_password, json_str(j, "first_password"));
	COPY(cfg.dash_domain, json_str(j, "dash_domain"));
	COPY(cfg.dash_owner, json_str(j, "dash_owner"));
	cfg.dash_public = json_bool(j, "dash_public", true);
	int save = 0;
	if (!*cfg.password) { // also how to reset a forgotten one: delete it from the file
		random_name(cfg.first_password, 12);
		char first[24];
		COPY(first, cfg.first_password);
		password_set(first);
		COPY(cfg.first_password, first);
		save |= SAVE_WII;
	}
	if (!*cfg.dash_domain) {
		random_name(cfg.dash_domain, 8);
		strcat(cfg.dash_domain, ".hi");
		save |= SAVE_WII;
	}
	if (!*cfg.ui_key) {
		COPY(cfg.ui_key, random_hex(&p, 16));
		save |= SAVE_PROXY;
	}
	host_load(load(&p, "hi-host.json"));
	pool_free(&p);
	if (save && !config_save(save)) log_event("the settings cannot be written to the card: %s", strerror(errno));
}

static void field(Buf *b, const char *key, const char *v) {
	buf_fmt(b, "  \"%s\": ", key);
	json_quote(b, v);
	buf_str(b, ",\n");
}
static const char *yes(bool b) { return b ? "true" : "false"; }

static bool save_one(const char *name, void (*render)(Buf *)) {
	Buf b = {0};
	config_lock();
	render(&b);
	config_unlock();
	Pool p = {0};
	bool ok = fs_save(pool_fmt(&p, "%s/%s", private_dir(), name), b.p, b.n);
	pool_free(&p);
	buf_free(&b);
	return ok;
}
static void render_proxy(Buf *b) {
	buf_str(b, "{\n");
	field(b, "server", cfg.server);
	if (*cfg.username) field(b, "username", cfg.username);
	if (*cfg.token) field(b, "token", cfg.token);
	field(b, "ui_key", cfg.ui_key);
	buf_str(b, "  \"forwards\": [");
	for (int i = 0; i < cfg.nforwards; i++) {
		Forward *f = &cfg.forwards[i];
		buf_fmt(b, "%s\n    {\"port\": %d, \"domain\": ", i ? "," : "", f->port);
		json_quote(b, f->domain);
		buf_str(b, f->paused ? ", \"paused\": true}" : "}");
	}
	buf_str(b, cfg.nforwards ? "\n  ]\n}\n" : "]\n}\n");
}
static void render_wii(Buf *b) {
	buf_str(b, "{\n");
	field(b, "device", cfg.device);
	field(b, "password", cfg.password);
	if (*cfg.first_password) field(b, "first_password", cfg.first_password);
	field(b, "dash_domain", cfg.dash_domain);
	field(b, "dash_owner", cfg.dash_owner);
	field(b, "ntp", cfg.ntp);
	buf_fmt(b, "  \"dash_public\": %s,\n  \"proxy\": %s,\n  \"host\": %s,\n  \"ftp\": %s,\n  \"whole_card\": %s,\n  \"restart_weekly\": %s,\n",
		yes(cfg.dash_public), yes(cfg.proxy_on), yes(cfg.host_on), yes(cfg.ftp_on), yes(cfg.whole_card), yes(cfg.reboot_weekly));
	if (cfg.zone_set) buf_fmt(b, "  \"zone\": %d,\n", zone_minutes);
	buf_fmt(b, "  \"web_port\": %d,\n  \"ftp_port\": %d,\n  \"screen_minutes\": %d\n}\n", cfg.web_port, cfg.ftp_port, cfg.screen_minutes);
}
bool config_save(int what) {
	mutex_lock(&save_mu);
	bool ok = true;
	if (what & SAVE_PROXY) ok = save_one("hi-proxy.json", render_proxy) && ok;
	if (what & SAVE_WII) ok = save_one("wii.json", render_wii) && ok;
	if (what & SAVE_HOST) ok = save_one("hi-host.json", host_render) && ok;
	mutex_unlock(&save_mu);
	if (what & (SAVE_PROXY | SAVE_WII)) {
		__atomic_add_fetch(&gen, 1, __ATOMIC_ACQ_REL);
		proxy_wake();
	}
	return ok;
}

// ---- password ----

enum { ROUNDS = 3000 }; // about a tenth of a second on the Wii
static void stretch(const char *pw, const uint8_t *salt, int rounds, uint8_t out[32]) {
	mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const uint8_t *)pw, strlen(pw), salt, 16, (unsigned)rounds, 32, out);
}
void password_set(const char *pw) {
	uint8_t salt[16], h[32];
	char a[33], b[65];
	plat_random(salt, sizeof salt);
	stretch(pw, salt, ROUNDS, h);
	hex(a, salt, 16), hex(b, h, 32);
	config_lock();
	snprintf(cfg.password, sizeof cfg.password, "%d$%s$%s", ROUNDS, a, b);
	*cfg.first_password = 0;
	config_unlock();
}
bool password_ok(const char *pw) {
	int rounds;
	char a[33], b[65], c[65];
	uint8_t salt[16], h[32];
	config_lock();
	bool ok = sscanf(cfg.password, "%d$%32[0-9a-f]$%64[0-9a-f]", &rounds, a, b) == 3 && strlen(a) == 32 && strlen(b) == 64 && rounds > 0 && rounds < 1000000;
	config_unlock();
	if (!ok || strlen(pw) > 200) return false;
	for (int i = 0; i < 16; i++) { unsigned v; sscanf(a + 2 * i, "%2x", &v); salt[i] = (uint8_t)v; }
	stretch(pw, salt, rounds, h);
	hex(c, h, 32);
	return same_secret(b, 64, c, 64);
}
