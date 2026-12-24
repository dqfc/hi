// Logging in to JavaScript pages with a hi account, and what such pages save:
// signin.go and data.go of hi-host.
#include "hosting.h"
#include "log.h"
#include "tunnel.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

enum { USER_LIFE = 7 * 24 * 3600, SIGN_IN_LIFE = 15 * 60 };

// ---- cookies ----

char *cookie_get(Pool *p, const Request *r, const char *name) {
	for (const Header *h = r->headers; h; h = h->next) {
		if (!ieq(h->name, "Cookie")) continue;
		for (char *s = pool_dup(p, h->value), *next; s; s = next) {
			if ((next = strchr(s, ';'))) *next++ = 0;
			s = trim(s);
			char *v = strchr(s, '=');
			if (!v) continue;
			*v++ = 0;
			if (strcmp(s, name)) continue;
			size_t n = strlen(v);
			if (n > 1 && *v == '"' && v[n - 1] == '"') v[n - 1] = 0, v++;
			return v;
		}
	}
	return NULL;
}
char *set_cookie(Pool *p, const char *name, const char *value, long age) {
	return pool_fmt(p, "%s=%s; Path=/; Max-Age=%ld; HttpOnly; SameSite=Lax", name, value, age < 0 ? 0 : age);
}

static char *mac(Pool *p, const char *key, const char *text) {
	uint8_t h[32];
	hmac256(key, strlen(key), text, strlen(text), h);
	return b64(p, h, 32, true);
}
static char *my_host(Pool *p, const Request *r) { return lower(p, host_of(r, p)); }

// A signed cookie holds the kind, the domain and the end of its time. Only this
// site can make one.
static char *signed_cookie(Pool *p, const char *key, const Request *r, const char *kind, const Signed *v, int life) {
	Buf b = {0};
	buf_str(&b, "{\"k\":"), json_quote(&b, kind);
	buf_str(&b, ",\"h\":"), json_quote(&b, my_host(p, r));
	buf_fmt(&b, ",\"e\":%lld", (long long)plat_time() + life);
	const char *const f[][2] = {{"i", v->id}, {"n", v->name}, {"s", v->state}, {"v", v->verifier}, {"t", v->to}};
	for (size_t i = 0; i < COUNT(f); i++) if (f[i][1]) buf_fmt(&b, ",\"%s\":", f[i][0]), json_quote(&b, f[i][1]);
	buf_ch(&b, '}');
	char *text = b64(p, b.p, b.n, true);
	buf_free(&b);
	return set_cookie(p, kind, pool_fmt(p, "%s.%s", text, mac(p, key, text)), life);
}
bool get_signed(Pool *p, const char *key, const Request *r, const char *kind, Signed *o) {
	char *c = cookie_get(p, r, kind), *sum = c ? strchr(c, '.') : NULL;
	if (!sum) return false;
	*sum++ = 0;
	char *want = mac(p, key, c);
	uint8_t *d;
	size_t n;
	if (!same_secret(sum, strlen(sum), want, strlen(want)) || !unb64(p, c, true, &d, &n)) return false;
	Json *j = json_parse(p, (char *)d, n);
	if (!j || strcmp(json_str(j, "k"), kind) || strcmp(json_str(j, "h"), my_host(p, r)) || (double)plat_time() >= json_num(j, "e", 0)) return false;
	*o = (Signed){(char *)json_str(j, "i"), (char *)json_str(j, "n"), (char *)json_str(j, "s"), (char *)json_str(j, "v"), (char *)json_str(j, "t")};
	return true;
}
char *site_token(Pool *p, const char *key, const Request *r, const char *visitor) {
	return mac(p, key, pool_fmt(p, "token %s %s", my_host(p, r), visitor));
}

// ---- the steps of a login, described in hi/internal/server/signin.go ----

bool local_path(const char *to) { return *to == '/' && to[1] != '/' && !strpbrk(to, "\\\r\n\t"); }

const char *start_sign_in(Ctx *c, const char *key, const char *to, char **cookie, char **location) {
	Pool *p = c->p;
	if (!from_hi(c->rq, p)) return "logging in with a hi account needs the hi domain of this site. Open it as hi://... in the hi browser, not by its port";
	Signed v = {.state = random_hex(p, 32), .verifier = random_hex(p, 32), .to = (char *)to};
	*cookie = signed_cookie(p, key, c->rq, SIGN_IN_COOKIE, &v, SIGN_IN_LIFE);
	uint8_t sum[32];
	sha256(v.verifier, strlen(v.verifier), sum);
	char *host = my_host(p, c->rq);
	*location = pool_fmt(p, "hi://accounts.hi/signin?client_id=%s&code_challenge=%s&code_challenge_method=S256&redirect_uri=%s&state=%s", query_escape(p, host),
		b64(p, sum, 32, true), query_escape(p, pool_fmt(p, "hi://%s" SIGN_IN_PATH, host)), v.state);
	return NULL;
}

static void sign_in_failed(Ctx *c, int status, const char *why) {
	c->rs->reason = why;
	c->page = "<html>\r\n<head><title>Log in</title></head>\r\n<body>\r\n<center><h1>You are not logged in</h1>"
		"<p>The login was cancelled or took too long.</p><p><a href=\"/\">Back to the site</a></p></center>\r\n<hr><center>hi-host</center>\r\n</body>\r\n</html>\r\n";
	c->page_type = "text/html; charset=utf-8";
	reply(c, status);
}
// finish_sign_in answers SIGN_IN_PATH, where accounts.hi sends the visitor back to.
void finish_sign_in(Ctx *c) {
	Pool *p = c->p;
	Request *r = c->rq;
	Response *s = c->rs;
	rs_set(r, s, "Cache-Control", "no-store");
	rs_set(r, s, "Referrer-Policy", "no-referrer");
	char *key;
	const char *err = data_key(c->site->data, p, &key);
	if (err) { sign_in_failed(c, 500, err); return; }
	const char *state = form_get(p, r->query, "state"), *code = form_get(p, r->query, "code");
	Signed v;
	if (!state || !get_signed(p, key, r, SIGN_IN_COOKIE, &v) || !same_secret(v.state, strlen(v.state), state, strlen(state)) || !*state) {
		sign_in_failed(c, 400, "this login was not started here, or too long ago");
		return;
	}
	rs_add(r, s, "Set-Cookie", set_cookie(p, SIGN_IN_COOKIE, "", -1));
	if (!code || !*code) { sign_in_failed(c, 403, "the visitor did not agree to log in"); return; }
	Json *who = NULL;
	err = proxy_sign_in(p, pool_fmt(p, "client_id=%s&code=%s&code_verifier=%s", query_escape(p, my_host(p, r)), query_escape(p, code), query_escape(p, v.verifier)), &who);
	if (!err && (!*json_str(who, "id") || !*json_str(who, "username"))) err = "the central server did not name an account";
	if (err) { sign_in_failed(c, 502, err); return; }
	Signed u = {.id = (char *)json_str(who, "id"), .name = (char *)json_str(who, "username")};
	s->user = u.name;
	rs_add(r, s, "Set-Cookie", signed_cookie(p, key, r, USER_COOKIE, &u, USER_LIFE));
	rs_set(r, s, "Location", v.to);
	reply(c, 303);
}

// ---- the saved data of a folder ----
//
// One JSON file in the private folder. It is read when a page uses it and not kept
// in memory, so that many sites need no more memory than one.

struct SiteData { SiteData *next; char *dir, *path; char key[80]; Mutex mu; };
static SiteData *all;

// data_for returns the same one for the same folder, even on two ports. host.c
// calls it with its lock held.
SiteData *data_for(const char *dir) {
	for (SiteData *d = all; d; d = d->next) if (same_name(d->dir, dir)) return d;
	Pool p = {0};
	char *id = fold_names ? lower(&p, dir) : pool_dup(&p, dir), *base = pool_dup(&p, strrchr(dir, '/') ? strrchr(dir, '/') + 1 : dir), *o = base;
	for (char *c = base; *c; c++) {
		if (isalnum((uint8_t)*c) || *c == '_' || *c == '-') *o++ = *c;
		else if (o == base || o[-1] != '_') *o++ = '_';
	}
	*o = 0;
	uint8_t sum[32];
	char h[13] = "";
	sha256(id, strlen(id), sum);
	hex(h, sum, 6);
	SiteData *d = xcalloc(sizeof *d);
	d->dir = xstrdup(dir);
	d->path = xstrdup(pool_fmt(&p, "%s/data/%.60s-%s.json", private_dir(), base, h));
	mutex_init(&d->mu);
	d->next = all, all = d;
	pool_free(&p);
	return d;
}

// skip finds the end of a JSON value without keeping anything of it.
static const char *skip(const char *s) {
	int depth = 0;
	s += strspn(s, " \t\r\n");
	do {
		s += strspn(s, " \t\r\n,:");
		if (*s == '"') {
			for (s++; *s && *s != '"'; s++) if (*s == '\\' && !*++s) return NULL;
			if (!*s++) return NULL;
		} else if (*s == '{' || *s == '[') depth++, s++;
		else if (*s == '}' || *s == ']') {
			if (!depth--) return NULL;
			s++;
		} else {
			size_t n = strcspn(s, " \t\r\n,:{}[]\"");
			if (!n) return NULL;
			s += n;
		}
		if (depth) s += strspn(s, " \t\r\n,:");
	} while (depth);
	return s;
}
typedef struct { char *key; const char *json; size_t n; } Item;
struct Change { SiteData *d; Pool *p; Item *items; int n; bool changed; };

// members lists the members of an object. text must stay.
static bool members(Pool *p, const char *s, Item **out, int *n) {
	s += strspn(s, " \t\r\n");
	if (*s++ != '{') return false;
	for (;;) {
		s += strspn(s, " \t\r\n");
		if (*s == '}') return true;
		const char *k = s, *e = *s == '"' ? skip(s) : NULL;
		if (!e) return false;
		Json *key = json_parse(p, k, (size_t)(e - k));
		s = e + strspn(e, " \t\r\n");
		if (!key || key->type != J_STR || *s++ != ':') return false;
		s += strspn(s, " \t\r\n");
		if (!(e = skip(s))) return false;
		*(Item *)GROW(p, *out, *n) = (Item){(char *)key->str, s, (size_t)(e - s)};
		s = e + strspn(e, " \t\r\n");
		if (*s == ',') s++;
		else if (*s != '}') return false;
	}
}
static Item *item(Item *l, int n, const char *key) {
	for (int i = 0; i < n; i++) if (!strcmp(l[i].key, key)) return &l[i];
	return NULL;
}

// read_data reads the file. The caller holds mu.
static const char *read_data(SiteData *d, Pool *p, Item **items, int *n) {
	*items = NULL, *n = 0;
	size_t size;
	errno = 0;
	char *text = fs_load(p, d->path, MAX_DATA + 4096, &size);
	if (!text && errno == ENOENT) return NULL;
	Item *top = NULL, *i;
	int ntop = 0;
	if (!text) return pool_fmt(p, "the saved data cannot be read: %s: %s", d->path, strerror(errno));
	if (strlen(text) != size || !members(p, text, &top, &ntop) || ((i = item(top, ntop, "data")) && *i->json == '{' && !members(p, i->json, items, n)))
		return pool_fmt(p, "the saved data cannot be read: %s", d->path); // never replaced, since it may only need repair
	if ((i = item(top, ntop, "key"))) {
		Json *k = json_parse(p, i->json, i->n);
		if (k && k->type == J_STR) snprintf(d->key, sizeof d->key, "%s", k->str);
	}
	return NULL;
}
static int by_key(const void *a, const void *b) { return strcmp(((const Item *)a)->key, ((const Item *)b)->key); }
static const char *write_data(SiteData *d, Pool *p, Item *l, int n) {
	Buf b = {0};
	buf_str(&b, "{\n \"folder\": "), json_quote(&b, d->dir);
	buf_str(&b, ",\n \"key\": "), json_quote(&b, d->key);
	buf_str(&b, ",\n \"data\": {");
	if (n) qsort(l, (size_t)n, sizeof *l, by_key);
	bool first = true;
	for (int i = 0; i < n; i++) {
		if (!l[i].json) continue;
		buf_str(&b, first ? "\n  " : ",\n  ");
		first = false;
		json_quote(&b, l[i].key);
		buf_str(&b, ": ");
		buf_add(&b, l[i].json, l[i].n);
	}
	buf_str(&b, first ? "}\n}" : "\n }\n}");
	const char *err = NULL;
	if (b.n > MAX_DATA) err = pool_fmt(p, "the saved data would be larger than %d MB", MAX_DATA >> 20);
	else if (!fs_mkdirs(p, pool_fmt(p, "%s/data", private_dir())) || !fs_save(d->path, b.p, b.n)) err = pool_fmt(p, "the data cannot be saved: %s", strerror(errno));
	buf_free(&b);
	return err;
}

// data_key returns the secret of the site and makes it the first time.
const char *data_key(SiteData *d, Pool *p, char **key) {
	const char *err = NULL;
	mutex_lock(&d->mu);
	if (!*d->key) {
		Pool own = {0};
		Item *l;
		int n;
		err = read_data(d, &own, &l, &n);
		if (!err && !*d->key) {
			snprintf(d->key, sizeof d->key, "%s", random_hex(&own, 32));
			if ((err = write_data(d, &own, l, n))) *d->key = 0;
		}
		if (err) err = pool_dup(p, err);
		pool_free(&own);
	}
	*key = pool_dup(p, d->key);
	mutex_unlock(&d->mu);
	return err;
}

// Only one JavaScript page runs at a time, so nobody else changes the data between
// change_begin and change_end.
const char *change_begin(SiteData *d, Pool *p, Change **out) {
	char *key;
	const char *err = data_key(d, p, &key);
	if (err) return err;
	Change *c = pool_alloc(p, sizeof *c);
	c->d = d, c->p = p;
	mutex_lock(&d->mu);
	err = read_data(d, p, &c->items, &c->n);
	mutex_unlock(&d->mu);
	*out = c;
	return err;
}
const char *change_get(Change *c, const char *key) {
	Item *i = item(c->items, c->n, key);
	return i && i->json ? pool_dupn(c->p, i->json, i->n) : NULL;
}
void change_set(Change *c, const char *key, const char *json) {
	Item *i = item(c->items, c->n, key);
	c->changed = true;
	if (!i) *(Item *)(i = GROW(c->p, c->items, c->n)) = (Item){pool_dup(c->p, key), NULL, 0};
	i->json = json ? pool_dup(c->p, json) : NULL;
	i->n = json ? strlen(json) : 0;
}
int change_keys(Change *c, char ***out) {
	int n = 0;
	if (c->n) qsort(c->items, (size_t)c->n, sizeof *c->items, by_key);
	*out = pool_alloc(c->p, sizeof **out * (size_t)(c->n + 1));
	for (int i = 0; i < c->n; i++) if (c->items[i].json) (*out)[n++] = c->items[i].key;
	return n;
}
const char *change_end(Change *c, bool keep) {
	if (!keep || !c->changed) return NULL;
	mutex_lock(&c->d->mu);
	const char *err = write_data(c->d, c->p, c->items, c->n);
	mutex_unlock(&c->d->mu);
	return err;
}
