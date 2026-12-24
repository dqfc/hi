// Passwords and the Require, Order, Allow and Deny of .htaccess files.
#include "hosting.h"
#include "blowfish_pi.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "mbedtls/md5.h"
#include "mbedtls/sha1.h"

#define FAIL(...) do { q->err = pool_fmt(&q->h->pool, __VA_ARGS__); return; } while (0)

static const char *ipv4(const char *s, uint8_t *o, int most, int *count) { // reads up to most numbers
	int n = 0;
	for (;;) {
		if (*s < '0' || *s > '9' || (*s == '0' && s[1] >= '0' && s[1] <= '9')) return NULL;
		int v = 0;
		for (; *s >= '0' && *s <= '9'; s++) if ((v = v * 10 + *s - '0') > 255) return NULL;
		o[n++] = (uint8_t)v;
		if (n == most || *s != '.' || !s[1]) break;
		s++;
	}
	*count = n;
	return s;
}
static bool ipv6(const char *s, uint8_t o[16]) {
	uint16_t head[8], tail[8];
	int h = 0, t = 0;
	bool gap = false;
	if (s[0] == ':' && s[1] == ':') gap = true, s += 2;
	else if (*s == ':') return false;
	while (*s) {
		char *e;
		unsigned long v = strtoul(s, &e, 16);
		if (e == s || e - s > 4 || h + t == 8 || strchr("+- xX", *s)) return false;
		if (gap) tail[t++] = (uint16_t)v; else head[h++] = (uint16_t)v;
		s = e;
		if (!*s) break;
		if (*s++ != ':') return false;
		if (*s == ':') { if (gap) return false; gap = true; s++; }
		else if (!*s) return false;
	}
	if (h + t != 8 && !(gap && h + t < 8)) return false;
	memset(o, 0, 16);
	for (int i = 0; i < h; i++) o[2 * i] = (uint8_t)(head[i] >> 8), o[2 * i + 1] = (uint8_t)head[i];
	for (int i = 0; i < t; i++) o[16 - 2 * (t - i)] = (uint8_t)(tail[i] >> 8), o[17 - 2 * (t - i)] = (uint8_t)tail[i];
	return true;
}
// parse_net reads 10.1.2.3, 10.1.0.0/16, 10.1.0.0/255.255.0.0, 10.1 and IPv6.
static bool parse_net(const char *s, Net *o) {
	memset(o, 0, sizeof *o);
	char a[64];
	size_t n = strcspn(s, "/");
	if (n >= sizeof a) return false;
	memcpy(a, s, n), a[n] = 0;
	const char *m = s[n] ? s + n + 1 : NULL;
	int count = 0;
	const char *rest = ipv4(a, o->a, 4, &count);
	if (rest && (!*rest || !strcmp(rest, ".")) && !(count == 4 && *rest) && !(m && count < 4)) {
		o->v4 = true, o->bits = 8 * count;
		if (!m) return true;
		uint8_t k[4];
		long bits;
		if (parse_int(m, 0, 32, &bits)) return o->bits = (int)bits, true;
		if (!(rest = ipv4(m, k, 4, &count)) || *rest || count != 4) return false;
		uint32_t v = (uint32_t)k[0] << 24 | (uint32_t)k[1] << 16 | (uint32_t)k[2] << 8 | k[3];
		for (o->bits = 0; o->bits < 32 && v & 0x80000000u >> o->bits;) o->bits++;
		return v == (o->bits ? 0xFFFFFFFFu << (32 - o->bits) : 0);
	}
	if (!ipv6(a, o->a)) return false;
	long bits = 128;
	if (m && !parse_int(m, 0, 128, &bits)) return false;
	o->bits = (int)bits;
	return true;
}
// within is false for a visitor whose address is not known. All known ones are IPv4.
static bool within(const Net *l, int n, uint32_t ip) {
	for (int i = 0; ip && i < n; i++) {
		if (!l[i].v4) continue;
		uint32_t v = (uint32_t)l[i].a[0] << 24 | (uint32_t)l[i].a[1] << 16 | (uint32_t)l[i].a[2] << 8 | l[i].a[3];
		uint32_t mask = l[i].bits ? 0xFFFFFFFFu << (32 - l[i].bits) : 0;
		if ((v & mask) == (ip & mask)) return true;
	}
	return false;
}

static void note_addresses(Parser *q) {
	static char N[] = "rules about addresses cannot recognise visitors from the hi network, whose address is unknown";
	for (int i = 0; i < q->h->nnotes; i++) if (q->h->notes[i] == N) return;
	*(char **)GROW(&q->h->pool, q->h->notes, q->h->nnotes) = N;
}

void access_directive(Parser *q, const char *d, char **a, int n) {
	Pool *p = &q->h->pool;
	Section *s = q->cur;
	if (!n) FAIL("%s needs an argument", d);
	char *low = lower(p, a[0]);
	if (!strcmp(d, "authtype")) {
		if (strcmp(low, "basic") && strcmp(low, "none")) FAIL("hi-host only supports AuthType Basic");
		s->auth_type = low;
	} else if (!strcmp(d, "authname")) s->auth_name = join_words(p, a, n);
	else if (!strcmp(d, "authuserfile")) s->auth_file = a[0];
	else if (!strcmp(d, "satisfy")) {
		if (strcmp(low, "any") && strcmp(low, "all")) FAIL("Satisfy needs Any or All");
		s->satisfy_any = !strcmp(low, "any");
	} else if (!strcmp(d, "require")) {
		Require *r = pool_alloc(p, sizeof *r);
		if (!strcmp(low, "not") && n > 1) r->not = true, a++, n--, low = lower(p, a[0]);
		a++, n--;
		if (!strcmp(low, "valid-user")) r->kind = RQ_VALID_USER;
		else if (!strcmp(low, "all")) {
			if (n != 1 || (!ieq(a[0], "granted") && !ieq(a[0], "denied"))) FAIL("write Require all granted or Require all denied");
			r->kind = ieq(a[0], "granted") ? RQ_GRANTED : RQ_DENIED;
		} else if (!strcmp(low, "user")) {
			if (!n) FAIL("Require user needs a name");
			r->kind = RQ_USER, r->users = a, r->nusers = n;
		} else if (!strcmp(low, "ip") || !strcmp(low, "local")) {
			static char *LOCAL[] = {"127.0.0.0/8", "::1"};
			if (!strcmp(low, "local")) a = LOCAL, n = 2;
			r->kind = RQ_IP;
			for (int i = 0; i < n; i++) {
				Net net;
				if (!parse_net(a[i], &net)) FAIL("not an address: %s", a[i]);
				*(Net *)GROW(p, r->nets, r->nnets) = net;
			}
			note_addresses(q);
		} else FAIL("hi-host does not support Require %s", a[-1]);
		if (!s->require) s->require = pool_alloc(p, sizeof *s->require), s->require->kind = RQ_ANY;
		Require **l = &s->require->parts;
		while (*l) l = &(*l)->next;
		*l = r;
	} else {
		if (!s->hosts) s->hosts = pool_alloc(p, sizeof *s->hosts), s->hosts->allow_last = true;
		if (!strcmp(d, "order")) {
			Buf b = {0};
			for (int i = 0; i < n; i++) buf_str(&b, a[i]);
			char *t = lower(p, buf_pool(&b, p)), *o = t;
			for (char *c = t; *c; c++) if (*c != ' ') *o++ = *c;
			*o = 0;
			if (!strcmp(t, "deny,allow")) s->hosts->allow_last = true;
			else if (!strcmp(t, "allow,deny") || !strcmp(t, "mutual-failure")) s->hosts->allow_last = false;
			else FAIL("write Order deny,allow or Order allow,deny");
			return;
		}
		if (strcmp(low, "from") || n < 2) FAIL("%s needs from and who", d);
		HostList *l = !strcmp(d, "deny") ? &s->hosts->deny : &s->hosts->allow;
		for (int i = 1; i < n; i++) {
			Net net;
			if (ieq(a[i], "all")) l->all = true;
			else if (parse_net(a[i], &net)) *(Net *)GROW(p, l->nets, l->n) = net, note_addresses(q);
			else if (!strcmp(d, "deny")) FAIL("hi-host cannot tell who %s is", a[i]);
			else *(char **)GROW(p, q->h->notes, q->h->nnotes) = pool_fmt(p, "Allow from %s lets nobody in: hi-host does not look up names", a[i]);
		}
	}
}

static bool hosts_allow(const HostRules *h, uint32_t ip) {
	if (!h) return true;
	bool deny = h->deny.all || within(h->deny.nets, h->deny.n, ip), allow = h->allow.all || within(h->allow.nets, h->allow.n, ip);
	return h->allow_last ? !deny || allow : allow && !deny;
}
// allows says whether a visitor passes. With anyone set, every rule about users
// passes: it tells whether a password would help.
static bool allows(const Require *r, uint32_t ip, const char *user, bool anyone) {
	bool ok = false;
	switch (r->kind) {
	case RQ_ANY: // lines with "not" can only take away, never let in
		for (const Require *q = r->parts; q; q = q->next) {
			bool yes = allows(q, ip, user, anyone);
			if (q->not || q->kind == RQ_NONE) { if (!yes) return false; }
			else ok |= yes;
		}
		return ok;
	case RQ_ALL: for (const Require *q = r->parts; q; q = q->next) if (!allows(q, ip, user, anyone)) return false; return true;
	case RQ_NONE: for (const Require *q = r->parts; q; q = q->next) if (allows(q, ip, user, anyone)) return false; return true;
	case RQ_GRANTED: ok = true; break;
	case RQ_DENIED: break;
	case RQ_IP: ok = within(r->nets, r->nnets, ip); break;
	case RQ_VALID_USER: ok = *user || anyone; break;
	case RQ_USER:
		if (anyone) return true;
		for (int i = 0; *user && i < r->nusers; i++) ok |= !strcmp(r->users[i], user);
	}
	return ok != r->not;
}

// ---- password files ----

static void apr1(const char *pw, const char *salt, size_t sn, char *out) {
	size_t pn = strlen(pw);
	uint8_t alt[16], sum[16];
	mbedtls_md5_context m;
	mbedtls_md5_init(&m);
#define ADD(d, n) mbedtls_md5_update(&m, (const uint8_t *)(d), n)
	mbedtls_md5_starts(&m); ADD(pw, pn); ADD(salt, sn); ADD(pw, pn); mbedtls_md5_finish(&m, alt);
	mbedtls_md5_starts(&m); ADD(pw, pn); ADD("$apr1$", 6); ADD(salt, sn);
	for (size_t n = pn; n; n -= MIN(n, 16)) ADD(alt, MIN(n, 16));
	for (size_t n = pn; n; n >>= 1) ADD(n & 1 ? "" : pw, 1);
	mbedtls_md5_finish(&m, sum);
	for (int i = 0; i < 1000; i++) {
		mbedtls_md5_starts(&m);
		if (i & 1) ADD(pw, pn); else ADD(sum, 16);
		if (i % 3) ADD(salt, sn);
		if (i % 7) ADD(pw, pn);
		if (i & 1) ADD(sum, 16); else ADD(pw, pn);
		mbedtls_md5_finish(&m, sum);
	}
	mbedtls_md5_free(&m);
	static const char D[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	out += sprintf(out, "$apr1$%.*s$", (int)sn, salt);
	for (int i = 0; i < 6; i++) {
		uint32_t v = i == 5 ? sum[11] : (uint32_t)sum[i] << 16 | (uint32_t)sum[i + 6] << 8 | sum[i == 4 ? 5 : i + 12];
		for (int k = i == 5 ? 2 : 4; k--; v >>= 6) *out++ = D[v & 63];
	}
	*out = 0;
}

static const char BC[] = "./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
typedef struct { uint32_t p[18], s[1024]; } Fish;
static void fish(const Fish *f, uint32_t *l, uint32_t *r) {
	uint32_t a = *l, b = *r;
	for (int i = 0; i < 16; i += 2) {
		a ^= f->p[i];
		b ^= ((f->s[a >> 24] + f->s[256 + (a >> 16 & 255)]) ^ f->s[512 + (a >> 8 & 255)]) + f->s[768 + (a & 255)];
		b ^= f->p[i + 1];
		a ^= ((f->s[b >> 24] + f->s[256 + (b >> 16 & 255)]) ^ f->s[512 + (b >> 8 & 255)]) + f->s[768 + (b & 255)];
	}
	*l = b ^ f->p[17], *r = a ^ f->p[16];
}
static uint32_t cyclic(const uint8_t *d, size_t n, size_t *at) { uint32_t v = 0; for (int i = 0; i < 4; i++) v = v << 8 | d[*at], *at = (*at + 1) % n; return v; }
static void expand_key(Fish *f, const uint8_t *key, size_t kn, const uint8_t *salt) {
	size_t at = 0, sat = 0;
	for (int i = 0; i < 18; i++) f->p[i] ^= cyclic(key, kn, &at);
	uint32_t l = 0, r = 0, *t = f->p;
	for (int i = 0; i < 18 + 1024; i += 2, t += 2) {
		if (i == 18) t = f->s;
		if (salt) l ^= cyclic(salt, 16, &sat), r ^= cyclic(salt, 16, &sat);
		fish(f, &l, &r);
		t[0] = l, t[1] = r;
	}
}
static void bcrypt(const char *pw, const uint8_t salt[16], int cost, uint8_t out[24]) {
	uint8_t key[73] = {0};
	size_t n = MIN(strlen(pw), 72);
	memcpy(key, pw, n);
	n = MIN(n + 1, 72); // with the zero at the end
	Fish *f = xmalloc(sizeof *f);
	memcpy(f->p, PI, sizeof f->p), memcpy(f->s, PI + 18, sizeof f->s);
	expand_key(f, key, n, salt);
	for (uint32_t i = 0; i < 1u << cost; i++) expand_key(f, key, n, NULL), expand_key(f, salt, 16, NULL);
	uint32_t w[6];
	size_t at = 0;
	for (int i = 0; i < 6; i++) w[i] = cyclic((const uint8_t *)"OrpheanBeholderScryDoubt", 24, &at);
	for (int i = 0; i < 6; i += 2) for (int k = 0; k < 64; k++) fish(f, &w[i], &w[i + 1]);
	for (int i = 0; i < 24; i++) out[i] = (uint8_t)(w[i / 4] >> (24 - 8 * (i % 4)));
	memset(f, 0, sizeof *f);
	free(f);
}
static void bc64(char *o, const uint8_t *d, size_t n) {
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
		*o++ = BC[v >> 18], *o++ = BC[v >> 12 & 63];
		if (i + 1 < n) *o++ = BC[v >> 6 & 63];
		if (i + 2 < n) *o++ = BC[v & 63];
	}
	*o = 0;
}
char *bcrypt_make(Pool *p, const char *pw, int cost) {
	uint8_t salt[16], h[24];
	char a[23], b[33];
	plat_random(salt, 16);
	bcrypt(pw, salt, cost, h);
	bc64(a, salt, 16), bc64(b, h, 23);
	return pool_fmt(p, "$2a$%02d$%s%s", cost, a, b);
}
bool bcrypt_ok(const char *pw, const char *hash) {
	int cost;
	char kind;
	if (strlen(hash) != 60 || sscanf(hash, "$2%c$%2d$", &kind, &cost) != 2 || !strchr("abxy", kind) || hash[6] != '$' || cost < 4 || cost > 13) return false;
	uint8_t salt[18] = {0}, h[24];
	for (int i = 0; i < 22; i++) {
		const char *c = strchr(BC, hash[7 + i]);
		if (!c || !*c) return false;
		uint32_t v = (uint32_t)(c - BC);
		int bit = i * 6;
		if (bit / 8 < 16) salt[bit / 8] |= (uint8_t)(v << 2 >> bit % 8);
		if (bit / 8 + 1 < 17) salt[bit / 8 + 1] |= (uint8_t)(v << (10 - bit % 8));
	}
	bcrypt(pw, salt, cost, h);
	char b[33];
	bc64(b, h, 23);
	return same_secret(b, 31, hash + 29, 31);
}

static int right_password(const char *hash, const char *pw) { // -1: unknown kind
	char t[80];
	if (starts(hash, "$2")) return bcrypt_ok(pw, hash);
	if (starts(hash, "$apr1$")) apr1(pw, hash + 6, MIN(strcspn(hash + 6, "$"), 8), t);
	else if (starts(hash, "{SHA}")) {
		uint8_t h[20];
		Pool p = {0};
		mbedtls_sha1((const uint8_t *)pw, strlen(pw), h);
		snprintf(t, sizeof t, "{SHA}%s", b64(&p, h, 20, false));
		pool_free(&p);
	} else return -1;
	return same_secret(t, strlen(t), hash, strlen(hash));
}

// Passwords that were right are remembered, since checking them is slow on purpose
// and browsers send them with every picture.
static uint8_t known[64][32];
static unsigned known_at;

static int login(Ctx *c, const char *file, const char *user, const char *pw, const char **err) { // -1 on errors
	Pool *p = c->p;
	if (!strchr(file, ':') && *file != '/') file = pool_fmt(p, "%s/%s", c->site->dir, file);
	else if (*file == '/' && *card_root) file = pool_fmt(p, "%s%s", card_root, file);
	char *text = fs_read_all(p, file, 256 << 10, NULL);
	if (!text) return *err = pool_fmt(p, "AuthUserFile cannot be read: %s", strerror(errno)), -1;
	if (starts(text, "\xEF\xBB\xBF")) text += 3;
	for (char *line = text, *next; line; line = next) {
		if ((next = strchr(line, '\n'))) *next++ = 0;
		line = trim(line);
		char *hash = strchr(line, ':');
		if (!hash || !*user || *user == '#') continue;
		*hash++ = 0;
		if (strcmp(line, user)) continue;
		hash[strcspn(hash, ":")] = 0;
		uint8_t key[32];
		size_t n = strlen(hash) + 1;
		char *both = pool_fmt(p, "%s %s", hash, pw);
		both[n - 1] = 0;
		sha256(both, n + strlen(pw), key);
		for (size_t i = 0; i < COUNT(known); i++) if (same_secret(known[i], 32, key, 32)) return 1;
		int ok = right_password(hash, pw);
		if (ok < 0) *err = "a password in AuthUserFile is of a kind hi-host does not know; make it with htpasswd -B";
		if (ok == 1) memcpy(known[__atomic_fetch_add(&known_at, 1, __ATOMIC_RELAXED) % COUNT(known)], key, 32);
		return ok;
	}
	return 0;
}

// access_check returns status 0 if the visitor may open the file, or else the error,
// with the user who logged in, if any.
Access access_check(Ctx *c, const Section *s) {
	Pool *p = c->p;
	uint32_t ip = client_ip(c->rq, p);
	bool host_ok = hosts_allow(s->hosts, ip), any = s->satisfy_any == 1 && s->require;
	if (!host_ok && !any) return (Access){403, NULL, "Deny or Order in .htaccess forbids this"};
	if (!s->require || (any && host_ok) || allows(s->require, ip, "", false)) return (Access){0};
	if (!allows(s->require, ip, "", true)) return (Access){403, NULL, "Require in .htaccess forbids this"};
	if (!s->auth_type || strcmp(s->auth_type, "basic") || !s->auth_file) return (Access){500, NULL, ".htaccess asks for a user, but lacks AuthType Basic or AuthUserFile"};
	const char *sent = rq_get(c->rq, "Authorization");
	uint8_t *u;
	size_t n;
	char *pw;
	if (!istarts(sent, "Basic ") || !unb64(p, sent + 6, false, &u, &n) || !(pw = strchr((char *)u, ':'))) return (Access){401, NULL, "a password is needed"};
	*pw++ = 0;
	char *user = (char *)u;
	const char *err = NULL;
	int ok = login(c, s->auth_file, user, pw, &err);
	if (ok < 0) return (Access){500, NULL, err};
	if (!ok) return (Access){401, NULL, pool_fmt(p, "wrong user or password: %s", quote(p, user))};
	if (!allows(s->require, ip, user, false)) return (Access){401, user, pool_fmt(p, "this user may not open it: %s", quote(p, user))};
	return (Access){0, user, NULL};
}
