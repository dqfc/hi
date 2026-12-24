// mod_rewrite, as it works in .htaccess files.
#include "hosting.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define FAIL(...) do { q->err = pool_fmt(&q->h->pool, __VA_ARGS__); return; } while (0)

// next_flag takes one of [A,B=c] off s. It returns false at the end.
static bool next_flag(Pool *p, char **s, char **k, char **v) {
	while (*s && **s) {
		char *f = *s, *comma = strchr(f, ',');
		*s = comma ? comma + 1 : NULL;
		if (comma) *comma = 0;
		f = trim(f);
		if (!*f) continue;
		char *eq = strchr(f, '=');
		if (eq) *eq++ = 0;
		*v = eq ? eq : "";
		*k = pool_dup(p, f);
		for (char *c = *k; *c; c++) *c = (char)toupper((uint8_t)*c);
		return true;
	}
	return false;
}
static char *flag_list(Parser *q, const char *s) {
	size_t n = strlen(s);
	if (n < 2 || *s != '[' || s[n - 1] != ']') return q->err = "flags are written as [A,B], without spaces", NULL;
	return pool_dupn(&q->h->pool, s + 1, n - 2);
}
static bool any_of(const char *s, const char *list) { // list: "A B C"
	size_t n = strlen(s);
	for (const char *c = list; n && (c = strstr(c, s)); c += n) if ((c == list || c[-1] == ' ') && (!c[n] || c[n] == ' ')) return true;
	return false;
}

static char *value(Ctx *c, const char *name);
static const char VARIABLES[] = "DOCUMENT_ROOT REQUEST_FILENAME REQUEST_URI QUERY_STRING REQUEST_METHOD THE_REQUEST SERVER_PROTOCOL HTTP_HOST "
	"SERVER_NAME SERVER_PORT SERVER_SOFTWARE HTTP_USER_AGENT HTTP_REFERER HTTP_COOKIE HTTP_ACCEPT REMOTE_USER REMOTE_HOST REMOTE_ADDR PATH_INFO "
	"HTTPS REQUEST_SCHEME SCRIPT_FILENAME TIME_YEAR TIME_MON TIME_DAY TIME_HOUR TIME_MIN TIME_SEC TIME_WDAY TIME";

static void rewrite_cond(Parser *q, char **a, int n) {
	Pool *p = &q->h->pool;
	if (n < 2 || ieq(a[0], "expr")) FAIL("RewriteCond needs a text and a pattern");
	Cond_ c = {.test = a[0]};
	bool nocase = false;
	if (n == 3) {
		char *l = flag_list(q, a[2]), *k, *v;
		if (!l) return;
		while (next_flag(p, &l, &k, &v)) {
			if (any_of(k, "NC NOCASE")) nocase = true;
			else if (any_of(k, "OR ORNEXT")) c.or = true;
			else if (!any_of(k, "NV NOVARY")) FAIL("RewriteCond has no flag %s", k);
		}
	}
	for (const char *s = a[0], *e; (s = strstr(s, "%{")) && (e = strchr(s, '}')); s = e) {
		char *name = pool_dupn(p, s + 2, (size_t)(e - s) - 2);
		for (char *x = name; *x; x++) *x = (char)toupper((uint8_t)*x);
		if (!any_of(name, VARIABLES) && !starts(name, "HTTP:") && !starts(name, "ENV:")) FAIL("hi-host does not know %.*s", (int)(e - s) + 1, s);
	}
	char *s = a[1];
	if (*s == '!') c.not = true, s++;
	if (strlen(s) > 3 && *s == '-') {
		char *op = pool_dupn(p, s, 3);
		long v;
		if (any_of(op, "-lt -le -gt -ge -eq -ne") && parse_int(trim(pool_dup(p, s + 3)), -2147483647, 2147483647, &v)) c.op = op, c.operand = pool_fmt(p, "%ld", v);
	}
	if (c.op) {
	} else if (any_of(s, "-f -F -U -d -s -l -L -h -x")) c.op = s, c.operand = "";
	else if (*s && strchr("=<>", *s)) {
		size_t l = *s != '=' && s[1] == '=' ? 2 : 1;
		c.op = pool_dupn(p, s, l), c.operand = s + l;
		if (!strcmp(c.operand, "\"\"")) c.operand = "";
		if (nocase) c.op = pool_fmt(p, "i%s", c.op), c.operand = lower(p, c.operand);
	} else if (!(c.re = re_new(p, s, nocase, &q->err))) return;
	*(Cond_ *)GROW(p, q->conds, q->nconds) = c;
}

void rewrite_directive(Parser *q, const char *d, char **a, int n) {
	Pool *p = &q->h->pool;
	if (!q->h->rewrite) q->h->rewrite = pool_alloc(p, sizeof *q->h->rewrite);
	Rewrite *w = q->h->rewrite;
	if (!strcmp(d, "rewriteengine")) {
		if (!ieq(a[0], "on") && !ieq(a[0], "off")) FAIL("expected On or Off");
		w->on = ieq(a[0], "on");
		return;
	}
	if (!strcmp(d, "rewritebase")) {
		if (a[0][0] != '/') FAIL("RewriteBase starts with /");
		w->base = pool_fmt(p, "%s%s", a[0], ends(a[0], "/") ? "" : "/");
		return;
	}
	if (!strcmp(d, "rewritecond")) { rewrite_cond(q, a, n); return; }
	if (n < 2) FAIL("RewriteRule needs a pattern and a target");
	Rule r = {.to = a[1], .conds = q->conds, .nconds = q->nconds};
	q->conds = NULL, q->nconds = 0;
	bool nocase = false;
	if (n == 3) {
		char *l = flag_list(q, a[2]), *k, *v;
		long num;
		if (!l) return;
		while (next_flag(p, &l, &k, &v)) {
			if (any_of(k, "L LAST")) r.last = true;
			else if (any_of(k, "END")) r.last = r.end = true;
			else if (any_of(k, "NC NOCASE")) nocase = true;
			else if (any_of(k, "NE NOESCAPE")) r.raw = true;
			else if (any_of(k, "QSA QSAPPEND")) r.add_query = true;
			else if (any_of(k, "QSD QSDISCARD")) r.drop_query = true;
			else if (any_of(k, "C CHAIN")) r.chain = true;
			else if (any_of(k, "N NEXT")) r.again = true;
			else if (any_of(k, "F FORBIDDEN")) r.status = 403;
			else if (any_of(k, "G GONE")) r.status = 410;
			else if (any_of(k, "R REDIRECT")) {
				num = !*v || ieq(v, "temp") ? 302 : ieq(v, "permanent") ? 301 : ieq(v, "seeother") ? 303 : 0;
				if (!num && !parse_int(v, 300, 599, &num)) FAIL("R needs a status from 300 to 599");
				r.status = (int)num;
			} else if (any_of(k, "S SKIP")) {
				if (!parse_int(v, 0, 1000000, &num)) FAIL("S needs a number");
				r.skip = (int)num;
			} else if (any_of(k, "T TYPE")) r.content_type = v;
			else if (any_of(k, "PT PASSTHROUGH DPI DISCARDPATH NS NOSUBREQ")) {
			} else if (any_of(k, "E ENV CO COOKIE B BNP")) {
				*(char **)GROW(p, q->h->notes, q->h->nnotes) = pool_fmt(p, "the flag %s of RewriteRule is not supported and was skipped", k);
			} else FAIL("hi-host does not support the flag %s of RewriteRule", k);
		}
	}
	r.not = a[0][0] == '!';
	if (!(r.re = re_new(p, a[0] + r.not, nocase, &q->err))) return;
	*(Rule *)GROW(p, w->rules, w->n) = r;
}

// ---- running them ----

static char *value(Ctx *c, const char *name) {
	Pool *p = c->p;
	const Request *r = c->rq;
	char *up = pool_dup(p, name);
	for (char *x = up; *x; x++) *x = (char)toupper((uint8_t)*x);
#define V(x) (!strcmp(up, x))
	if (V("DOCUMENT_ROOT")) return c->site->dir;
	if (V("REQUEST_FILENAME") || V("SCRIPT_FILENAME")) return pool_fmt(p, "%s%s", c->site->dir, c->path);
	if (V("REQUEST_URI")) return (char *)c->path;
	if (V("QUERY_STRING")) return (char *)c->query;
	if (V("REQUEST_METHOD")) return (char *)r->method;
	if (V("THE_REQUEST")) return pool_fmt(p, "%s %s %s", r->method, r->target, r->proto);
	if (V("SERVER_PROTOCOL")) return (char *)r->proto;
	if (V("HTTP_HOST")) return (char *)r->host;
	if (V("SERVER_NAME")) return (char *)host_of(r, p);
	if (V("SERVER_PORT")) return pool_fmt(p, "%d", c->site->port);
	if (V("SERVER_SOFTWARE")) return "hi-host";
	if (V("HTTP_USER_AGENT")) return (char *)rq_get(r, "User-Agent");
	if (V("HTTP_REFERER")) return (char *)rq_get(r, "Referer");
	if (V("HTTP_COOKIE")) return (char *)rq_get(r, "Cookie");
	if (V("HTTP_ACCEPT")) return (char *)rq_get(r, "Accept");
	if (V("REMOTE_USER")) {
		const char *a = rq_get(r, "Authorization");
		uint8_t *u;
		size_t n;
		if (!istarts(a, "Basic ") || !unb64(p, a + 6, false, &u, &n) || !strchr((char *)u, ':')) return "";
		*strchr((char *)u, ':') = 0;
		return (char *)u;
	}
	if (V("REMOTE_HOST") || V("REMOTE_ADDR")) return (char *)client_text(r, p);
	if (V("HTTPS")) return from_hi(r, p) ? "on" : "off"; // up to the central server
	if (V("REQUEST_SCHEME")) return from_hi(r, p) ? "https" : "http";
	if (starts(up, "TIME")) {
		struct tm t;
		extern void local_time(time_t, struct tm *);
		local_time(plat_time(), &t);
		const char *f = V("TIME_YEAR") ? "%Y" : V("TIME_MON") ? "%m" : V("TIME_DAY") ? "%d" : V("TIME_HOUR") ? "%H" : V("TIME_MIN") ? "%M" : V("TIME_SEC") ? "%S" : V("TIME_WDAY") ? "%w" : V("TIME") ? "%Y%m%d%H%M%S" : "";
		char *o = pool_alloc(p, 32);
		if (*f) strftime(o, 32, f, &t);
		return o;
	}
	if (starts(up, "HTTP:")) return (char *)rq_get(r, name + 5);
	if (V("ENV:REDIRECT_STATUS") && c->again) return "200";
	return "";
}

char *expand_groups(Pool *p, const char *s, char sign, char **g, int n) {
	Buf b = {0};
	for (; *s; s++) {
		if (*s == '\\' && s[1]) buf_ch(&b, *++s);
		else if (*s == sign && isdigit((uint8_t)s[1])) {
			int i = *++s - '0';
			if (i < n) buf_str(&b, g[i]);
		} else buf_ch(&b, *s);
	}
	return buf_pool(&b, p);
}
// expand fills in $1, %1 and %{NAME} in one pass, so that nothing a visitor sends
// is expanded again.
typedef struct { char **g; int n; } Groups;
static char *expand(Ctx *c, const char *s, Groups rule, Groups cond) {
	Buf b = {0};
	for (; *s; s++) {
		if (*s == '\\' && s[1]) buf_ch(&b, *++s);
		else if ((*s == '$' || *s == '%') && isdigit((uint8_t)s[1])) {
			Groups g = *s == '%' ? cond : rule;
			int i = *++s - '0';
			if (i < g.n) buf_str(&b, g.g[i]);
		} else if (*s == '%' && s[1] == '{' && strchr(s, '}')) {
			const char *e = strchr(s, '}');
			buf_str(&b, value(c, pool_dupn(c->p, s + 2, (size_t)(e - s) - 2)));
			s = e;
		} else buf_ch(&b, *s);
	}
	return buf_pool(&b, c->p);
}

// test answers -f, -d and their like, for names inside the site only.
static bool test(Ctx *c, const char *op, const char *name) {
	if (strcmp(op, "-F") && strcmp(op, "-U")) {
		size_t n = strlen(c->site->dir);
		if (strncmp(name, c->site->dir, n)) return false;
		name += n;
	}
	char *path = path_clean(c->p, name);
	for (char *s = pool_dup(c->p, path + 1), *e; s && *s; s = e) {
		if ((e = strchr(s, '/'))) *e++ = 0;
		if (bad_name(s)) return false;
	}
	if (!strcmp(path, "/")) path = "";
	FsInfo st;
	if (!fs_stat(pool_fmt(c->p, "%s%s", c->site->dir, path), &st)) return false;
	if (!strcmp(op, "-d")) return st.dir;
	if (!strcmp(op, "-s")) return st.regular && st.size > 0;
	if (any_of(op, "-l -L -h -x")) return false; // the card has neither links nor programs
	return st.regular || !strcmp(op, "-U");
}

static int holds(Ctx *c, Cond_ *k, Groups rule, Groups last, Groups *found) { // -1 on errors
	char *text = expand(c, k->test, rule, last);
	if (k->re) {
		char **g = NULL;
		int n = 0, hit = re_match(c->p, k->re, text, &g, &n);
		if (hit < 0) return -1;
		if (hit) *found = (Groups){g, n};
		return hit != k->not;
	}
	const char *op = k->op;
	if (*op == 'i') op++, text = lower(c->p, text);
	bool ok;
	int cmp = strcmp(text, k->operand);
	if (!strcmp(op, "=")) ok = !cmp;
	else if (!strcmp(op, "<")) ok = cmp < 0;
	else if (!strcmp(op, ">")) ok = cmp > 0;
	else if (!strcmp(op, "<=")) ok = cmp <= 0;
	else if (!strcmp(op, ">=")) ok = cmp >= 0;
	else if (any_of(op, "-lt -le -gt -ge -eq -ne")) {
		long x = 0, y = 0;
		parse_int(trim(pool_dup(c->p, text)), -2147483647, 2147483647, &x);
		parse_int(k->operand, -2147483647, 2147483647, &y);
		ok = !strcmp(op, "-lt") ? x < y : !strcmp(op, "-le") ? x <= y : !strcmp(op, "-gt") ? x > y : !strcmp(op, "-ge") ? x >= y : !strcmp(op, "-eq") ? x == y : x != y;
	} else ok = test(c, op, text);
	return ok != k->not;
}

static int applies(Ctx *c, Rule *r, const char *cur, Groups *g, Groups *last) { // -1 on errors
	int hit = re_match(c->p, r->re, cur, &g->g, &g->n);
	if (hit < 0) return -1;
	if ((hit == 1) == r->not) return 0;
	for (int i = 0; i < r->nconds; i++) {
		Groups found = {0};
		int ok = holds(c, &r->conds[i], *g, *last, &found);
		if (ok < 0) return -1;
		if (ok) {
			if (found.g) *last = found;
			while (i < r->nconds && r->conds[i].or) i++; // one of them is enough
		} else if (!r->conds[i].or) return 0;
	}
	return 1;
}

bool absolute(const char *s, size_t *scheme) {
	if (!isalpha((uint8_t)*s)) return false;
	size_t n = 1;
	while (isalnum((uint8_t)s[n]) || (s[n] && strchr("+.-", s[n]))) n++;
	if (strncmp(s + n, "://", 3)) return false;
	if (scheme) *scheme = n + 3;
	return true;
}
char *clean_path(Pool *p, const char *s) {
	char *c = path_clean(p, s);
	return strcmp(c, "/") && (ends(s, "/") || ends(s, "/.") || ends(s, "/..")) ? pool_fmt(p, "%s/", c) : c;
}

// rewrite_run applies the rules of the .htaccess in the folder with address dir.
bool rewrite_run(Ctx *c, Rewrite *w, const char *dir, Outcome *out, const char **err) {
	Pool *p = c->p;
	const char *base = w->base ? w->base : dir, *before = c->path, *before_query = c->query;
	const char *whole = c->path, *cur = starts(whole, dir) ? whole + strlen(dir) : whole;
	int rounds = 0;
	for (int i = 0; i < w->n; i++) {
		Rule *r = &w->rules[i];
		Groups g = {0}, last = {0};
		int ok = applies(c, r, cur, &g, &last);
		if (ok < 0) return *err = "RewriteRule: a pattern takes too long", false;
		if (!ok) {
			while (r->chain && i + 1 < w->n) r = &w->rules[++i]; // the rest of the chain too
			continue;
		}
		if (r->content_type) out->content_type = r->content_type;
		if (r->status >= 400) return out->status = r->status, true;
		if (strcmp(r->to, "-")) {
			char *to = pool_dup(p, r->to), *query = strchr(to, '?');
			bool has = query;
			if (query) *query++ = 0; else query = "";
			to = expand(c, to, g, last), query = expand(c, query, g, last);
			if (has && r->add_query && *c->query && *query) query = pool_fmt(p, "%s&%s", query, c->query);
			else if ((has && r->add_query && !*query) || (!has && !r->drop_query)) query = (char *)c->query;
			size_t n;
			if (absolute(to, &n)) {
				out->status = r->status ? r->status : 302;
				out->location = r->raw ? to : pool_fmt(p, "%.*s%s", (int)n, to, path_escape(p, to + n));
				if (*query) out->location = pool_fmt(p, "%s?%s", out->location, query);
				return true;
			}
			if (*to != '/') {
				// DOCUMENT_ROOT in front is the same as nothing. It starts with sd: here.
				char *root = pool_fmt(p, "%s/", c->site->dir);
				to = starts(to, root) ? to + strlen(root) - 1 : pool_fmt(p, "%s%s", base, to);
			} else if (starts(to, pool_fmt(p, "%s/", c->site->dir))) to += strlen(c->site->dir);
			c->query = query;
			whole = clean_path(p, to);
			if (r->status) {
				// Escaped or not, it stays an address of this site.
				char *l = r->raw ? to : path_escape(p, to);
				l += strspn(l, "/\\");
				out->status = r->status;
				out->location = pool_fmt(p, *query ? "/%s?%s" : "/%s", l, query);
				return true;
			}
			cur = starts(whole, dir) ? whole + strlen(dir) : whole;
		} else if (r->status) {
			out->status = r->status;
			out->location = pool_fmt(p, *c->query ? "%s?%s" : "%s", path_escape(p, whole), c->query);
			return true;
		}
		if (r->end) out->end = true;
		if (r->last) break;
		if (r->again) {
			if (++rounds > 100) return *err = "the flag N repeats the rules without end", false;
			i = -1;
			continue;
		}
		i += r->skip;
	}
	c->path = whole;
	out->changed = strcmp(c->path, before) || strcmp(c->query, before_query);
	return true;
}
