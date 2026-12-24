// Reads .htaccess files as Apache 2.4 does, as hi-host's htaccess.go. A directive
// that only improves something is skipped with a note in the log. One that could be
// there to protect something, or that nobody knows, makes the folder answer 500.
#include "hosting.h"
#include "log.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

void *grow(Pool *p, void **list, int *n, size_t size) {
	// Room doubles whenever the count reaches a power of two.
	if (!(*n & (*n - 1))) {
		void *m = pool_alloc(p, size * (size_t)(*n ? *n * 2 : 1));
		if (*n) memcpy(m, *list, size * (size_t)*n);
		*list = m;
	}
	return (char *)*list + size * (size_t)(*n)++;
}
char *join_words(Pool *p, char **a, int n) {
	Buf b = {0};
	for (int i = 0; i < n; i++) { if (i) buf_ch(&b, ' '); buf_str(&b, a[i]); }
	return buf_pool(&b, p);
}
const char *kv(const KV *l, const char *k) {
	for (; l; l = l->next) if (!strcmp(l->k, k)) return l->v;
	return NULL;
}
static void kv_put(Pool *p, KV **l, char *k, char *v) {
	KV *n = pool_alloc(p, sizeof *n);
	*n = (KV){k, v, *l};
	*l = n;
}
char *file_ext(Pool *p, const char *name) {
	const char *dot = strrchr(name, '.');
	return dot && !strchr(dot, '/') ? lower(p, dot) : pool_dup(p, "");
}

// ---- patterns such as *.txt, as Go's path.Match ----

static const char *class_end(const char *s) { // s is after [
	if (*s == '^') s++;
	for (bool any = false; *s; any = true) {
		if (*s == ']' && any) return s;
		for (int side = 0; side < 2; side++) {
			if (*s == '\\') s++;
			if (!*s || (*s == '-' && s[-1] != '\\') || (*s == ']' && s[-1] != '\\')) return NULL;
			uint32_t r;
			s += utf8_next(s, strlen(s), &r);
			if (*s != '-' || side) break;
			s++;
		}
	}
	return NULL;
}
bool glob_valid(const char *s) {
	for (; *s; s++) {
		if (*s == '\\' && !*++s) return false;
		if (*s == '[' && (s == NULL || !(s = class_end(s + 1)))) return false;
	}
	return true;
}
static uint32_t one(const char **s) { uint32_t r; *s += utf8_next(*s, strlen(*s), &r); return fold_names && r < 128 ? (uint32_t)tolower((int)r) : r; }
bool glob_match(const char *g, const char *s) {
	for (; *g; ) {
		if (*g == '*') {
			while (*g == '*') g++;
			for (;; s++) {
				if (glob_match(g, s)) return true;
				if (!*s || *s == '/') return false;
			}
		}
		if (!*s) return false;
		if (*g == '?') {
			if (*s == '/') return false;
			one(&s), g++;
		} else if (*g == '[') {
			const char *end = class_end(g + 1);
			if (!end) return false;
			bool not = g[1] == '^', hit = false;
			g += 1 + not;
			uint32_t c = one(&s);
			while (g < end) {
				if (*g == '\\') g++;
				uint32_t lo = one(&g), hi = lo;
				if (g < end && *g == '-') { g++; if (*g == '\\') g++; hi = one(&g); }
				if (c >= lo && c <= hi) hit = true;
			}
			if (hit == not) return false;
			g = end + 1;
		} else {
			if (*g == '\\') g++;
			if (one(&g) != one(&s)) return false;
		}
	}
	return !*s;
}

// ---- merging ----

static const Section UNSET = {.indexes = -1, .expires_on = -1, .satisfy_any = -1};

static KV *kv_over(Pool *p, KV *base, const KV *over) {
	if (!over) return base;
	KV *first = NULL, **last = &first;
	for (; over; over = over->next) {
		*last = pool_alloc(p, sizeof **last);
		**last = *over;
		last = &(*last)->next;
	}
	*last = base;
	return first;
}
#define CONCAT(p, out, n, a, an, b, bn) do { int an_ = (an), bn_ = (bn); if (bn_ && !an_) out = b, n = bn_; else if (an_ && !bn_) out = a, n = an_; else if (an_) { \
	void *m_ = pool_alloc(p, sizeof *(a) * (size_t)(an_ + bn_)); memcpy(m_, a, sizeof *(a) * (size_t)an_); \
	memcpy((char *)m_ + sizeof *(a) * (size_t)an_, b, sizeof *(b) * (size_t)bn_); out = m_, n = an_ + bn_; } } while (0)

// apply puts o on top of s. Lists are never changed in place.
static void apply(Pool *p, Section *s, const Section *o) {
#define OVER(f) if (o->f) s->f = o->f
#define OVER3(f) if (o->f >= 0) s->f = o->f
	OVER3(indexes); OVER3(expires_on); OVER3(satisfy_any);
	if (o->has_index) s->index = o->index, s->nindex = o->nindex, s->has_index = true;
	CONCAT(p, s->ignore, s->nignore, s->ignore, s->nignore, o->ignore, o->nignore);
	OVER(fallback);
	s->error_docs = kv_over(p, s->error_docs, o->error_docs);
	s->types = kv_over(p, s->types, o->types);
	s->charsets = kv_over(p, s->charsets, o->charsets);
	s->encodings = kv_over(p, s->encodings, o->encodings);
	s->programs = kv_over(p, s->programs, o->programs);
	OVER(default_charset); OVER(force_type);
	CONCAT(p, s->headers, s->nheaders, s->headers, s->nheaders, o->headers, o->nheaders);
	OVER(expires_default);
	if (o->expires_by) {
		ExpiryKV *first = NULL, **last = &first;
		for (const ExpiryKV *e = o->expires_by; e; e = e->next) *last = pool_alloc(p, sizeof **last), **last = *e, last = &(*last)->next;
		*last = s->expires_by, s->expires_by = first;
	}
	CONCAT(p, s->redirects, s->nredirects, o->redirects, o->nredirects, s->redirects, s->nredirects); // the nearest folder comes first
	OVER(auth_type); OVER(auth_name); OVER(auth_file); OVER(require); OVER(hosts);
}

// ---- parsing ----

// words splits a line into arguments, which may be quoted.
static const char *words(Pool *p, const char *s, char ***out, int *n) {
	*n = 0;
	for (;;) {
		s += strspn(s, " \t");
		if (!*s) return NULL;
		Buf b = {0};
		if (*s == '"' || *s == '\'') {
			char q = *s++;
			for (; *s && *s != q; s++) {
				if (*s == '\\' && (s[1] == q || s[1] == '\\')) s++;
				buf_ch(&b, *s);
			}
			if (!*s) return buf_free(&b), "a quotation mark is missing";
			s++;
		} else {
			size_t l = strcspn(s, " \t");
			buf_add(&b, s, l);
			s += l;
		}
		char *w = buf_pool(&b, p);
		*(char **)GROW(p, *out, *n) = w;
	}
}

static bool listed(const char *const *l, const char *s) { for (; *l; l++) if (!strcmp(*l, s)) return true; return false; }

static const char *const MODULES[] = {"alias", "rewrite", "headers", "expires", "mime", "dir", "autoindex", "auth_basic", "authn_core",
	"authn_file", "authz_core", "authz_host", "authz_user", "access_compat", "version", NULL};
// Directives without a use here. Leaving them out protects nobody less.
static const char *const HARMLESS[] = {"addalt", "addaltbyencoding", "addaltbytype", "adddescription", "addicon",
	"addiconbyencoding", "addiconbytype", "addlanguage", "addoutputfilter", "addoutputfilterbytype", "allowoverride",
	"authbasicprovider", "authbasicauthoritative", "browsermatch", "browsermatchnocase", "checkspelling", "contentdigest",
	"defaulticon", "defaultlanguage", "defaulttype", "deflatecompressionlevel", "directoryslash", "enablemmap",
	"enablesendfile", "fileetag", "filterchain", "filterdeclare", "filterprovider", "forcelanguagepriority", "headername",
	"indexoptions", "indexorderdefault", "indexstylesheet", "languagepriority", "limitrequestbody", "multiviewsmatch",
	"passenv", "php_flag", "php_value", "readmename", "removeencoding", "removehandler", "removelanguage", "removetype",
	"removecharset", "requestheader", "rewriteoptions", "serversignature", "setenv", "setenvif", "setenvifnocase",
	"setoutputfilter", "unsetenv", "addinputfilter", "setinputfilter", "removeoutputfilter", "removeinputfilter",
	"serveradmin", "brotlicompressionquality", "suphp_configpath", "modpagespeed", "cookietracking", NULL};

#define FAIL(...) do { q->err = pool_fmt(&q->h->pool, __VA_ARGS__); return; } while (0)
static void note(Parser *q, const char *f, ...) {
	va_list a;
	va_start(a, f);
	Buf b = {0};
	buf_vfmt(&b, f, a);
	va_end(a);
	char *s = buf_pool(&b, &q->h->pool);
	*(char **)GROW(&q->h->pool, q->h->notes, q->h->nnotes) = s;
}

static bool if_version(Parser *q, char **a, int n) {
	const char *op = "=";
	if (n == 2) op = a[0], a++, n--;
	if (n != 1) { q->err = "<IfVersion> needs a version"; return false; }
	bool not = *op == '!';
	op += not;
	static const int V[] = {2, 4, 62};
	int cmp = 0, i = 0;
	Pool *p = &q->h->pool;
	char *s = pool_dup(p, a[0]);
	for (char *part = s; part; i++) {
		char *dot = strchr(part, '.');
		if (dot) *dot++ = 0;
		long v;
		if (i > 2 || !parse_int(part, -99999, 99999, &v)) { q->err = "<IfVersion> needs a version such as 2.4"; return false; }
		if (!cmp) cmp = V[i] - (int)v;
		part = dot;
	}
	bool yes;
	if (!strcmp(op, "=") || !strcmp(op, "==") || !*op) yes = !cmp;
	else if (!strcmp(op, ">")) yes = cmp > 0;
	else if (!strcmp(op, ">=")) yes = cmp >= 0;
	else if (!strcmp(op, "<")) yes = cmp < 0;
	else if (!strcmp(op, "<=")) yes = cmp <= 0;
	else { q->err = pool_fmt(p, "<IfVersion> cannot compare with %s", op); return false; }
	return yes != not;
}

typedef struct { char *tag; bool skip; Require *outer, *group; Section *cur; FileSection *file; } Open;

static void open_part(Parser *q, Open *o, char **a, int n) {
	Pool *p = &q->h->pool;
	const char *t = o->tag;
	bool module = !strcmp(t, "ifmodule");
	if (module || !strcmp(t, "ifdefine")) {
		if (n != 1) FAIL("<%s> needs one argument", t);
		bool not = a[0][0] == '!';
		char *name = lower(p, a[0] + not);
		if (module) {
			if (starts(name, "mod_")) name += 4;
			if (ends(name, ".c")) name[strlen(name) - 2] = 0;
			if (ends(name, "_module")) name[strlen(name) - 7] = 0;
			o->skip = listed(MODULES, name) == not;
		} else o->skip = !not;
	} else if (!strcmp(t, "ifversion")) {
		o->skip = !if_version(q, a, n);
	} else if (!strcmp(t, "limit") || !strcmp(t, "limitexcept")) {
		// Apache treats GET and HEAD as one. Other methods than POST are never answered.
		bool in = false;
		for (int i = 0; i < n; i++) in |= ieq(a[i], "POST") == q->post && (q->post || ieq(a[i], "GET") || ieq(a[i], "HEAD"));
		o->skip = in != !strcmp(t, "limit");
	} else if (!strcmp(t, "files") || !strcmp(t, "filesmatch")) {
		if (q->cur != &q->h->s) FAIL("<Files> cannot be inside another <Files>");
		bool regex = !strcmp(t, "filesmatch");
		if (!regex && n == 2 && !strcmp(a[0], "~")) regex = true, a++, n--;
		if (n != 1) FAIL("<%s> needs one argument", t);
		o->file = pool_alloc(p, sizeof *o->file);
		o->file->s = UNSET;
		if (regex) {
			if (!(o->file->re = re_new(p, a[0], fold_names, &q->err))) return;
		} else if (o->file->glob = a[0], !glob_valid(a[0])) FAIL("syntax error in pattern");
		q->cur = &o->file->s;
	} else if (!strcmp(t, "requireall") || !strcmp(t, "requireany") || !strcmp(t, "requirenone")) {
		o->outer = q->cur->require, o->cur = q->cur;
		o->group = pool_alloc(p, sizeof *o->group);
		o->group->kind = !strcmp(t, "requireall") ? RQ_ALL : !strcmp(t, "requireany") ? RQ_ANY : RQ_NONE;
		q->cur->require = o->group;
	} else FAIL("hi-host does not support <%s>", t);
}
static void close_part(Parser *q, Open *o) {
	Pool *p = &q->h->pool;
	if (o->file) {
		*(FileSection *)GROW(p, q->h->files, q->h->nfiles) = *o->file;
		q->cur = &q->h->s;
	} else if (o->group) {
		if (!o->outer) o->outer = pool_alloc(p, sizeof *o->outer), o->outer->kind = RQ_ANY;
		Require **l = &o->outer->parts;
		while (*l) l = &(*l)->next;
		*l = o->group;
		o->cur->require = o->outer;
	}
}

static int on_off(Parser *q, const char *s) {
	if (ieq(s, "on")) return 1;
	if (!ieq(s, "off")) q->err = "expected On or Off";
	return 0;
}
// ext is how extensions are kept: lower case, with a dot.
static char *ext(Pool *p, const char *s) { return lower(p, pool_fmt(p, ".%s", s + (*s == '.'))); }

// expiry reads "access plus 1 month 2 days", A3600 and M3600.
static Expiry *expiry(Parser *q, const char *s) {
	Pool *p = &q->h->pool;
	Expiry *e = pool_alloc(p, sizeof *e);
	const char *bad = pool_fmt(p, "the time \"%s\" is not understood", s);
	long v;
	if ((*s == 'A' || *s == 'M') && s[1] && parse_int(s + 1, -2147483647, 2147483647, &v)) return *e = (Expiry){*s == 'M', v}, e;
	char **f = NULL;
	int n, i = 1;
	words(p, lower(p, s), &f, &n);
	if (!n) return q->err = bad, NULL;
	if (!strcmp(f[0], "modification")) e->modified = true;
	else if (strcmp(f[0], "access") && strcmp(f[0], "now")) return q->err = bad, NULL;
	if (i < n && !strcmp(f[i], "plus")) i++;
	if ((n - i) % 2) return q->err = bad, NULL;
	static const struct { const char *name; int s; } U[] = {{"second", 1}, {"sec", 1}, {"minute", 60}, {"min", 60}, {"hour", 3600},
		{"day", 86400}, {"week", 604800}, {"month", 2592000}, {"year", 31536000}};
	for (; i < n; i += 2) {
		size_t k = 0;
		if (ends(f[i + 1], "s")) f[i + 1][strlen(f[i + 1]) - 1] = 0;
		while (k < COUNT(U) && strcmp(U[k].name, f[i + 1])) k++;
		if (k == COUNT(U) || !parse_int(f[i], -2147483647, 100000, &v)) return q->err = bad, NULL;
		e->after += (int64_t)v * U[k].s;
	}
	return e;
}

static void redirect_directive(Parser *q, const char *d, char **a, int n) {
	Pool *p = &q->h->pool;
	Redirect r = {.status = !strcmp(d, "redirectpermanent") ? 301 : 302};
	if ((!strcmp(d, "redirect") || !strcmp(d, "redirectmatch")) && n > 1) {
		long v = ieq(a[0], "permanent") ? 301 : ieq(a[0], "temp") ? 302 : ieq(a[0], "seeother") ? 303 : ieq(a[0], "gone") ? 410 : 0;
		if (!v && parse_int(a[0], -99999, 99999, &v) && (v < 300 || v > 599)) FAIL("a redirect needs a status from 300 to 599");
		if (v) r.status = (int)v, a++, n--;
	}
	int want = r.status >= 400 ? 1 : 2;
	if (n != want) FAIL("a redirect needs a path and a new address");
	r.to = want == 2 ? a[1] : "";
	if (!strcmp(d, "redirectmatch")) {
		if (!(r.re = re_new(p, a[0], false, &q->err))) return;
	} else if (r.prefix = a[0], *r.prefix != '/') FAIL("the path of a redirect starts with /");
	*(Redirect *)GROW(p, q->cur->redirects, q->cur->nredirects) = r;
}

static void directive(Parser *q, const char *name, char **a, int n) {
	Pool *p = &q->h->pool;
	Section *s = q->cur;
	const char *d = lower(p, name);
#define IS(x) (!strcmp(d, x))
#define NEED(least, most) if (n < (least) || ((most) >= 0 && n > (most))) FAIL("%s has the wrong number of arguments", name)
	if (IS("rewriteengine") || IS("rewritebase") || IS("rewritecond") || IS("rewriterule")) {
		if (s != &q->h->s) FAIL("%s inside <Files> is not supported", name);
		NEED(1, 3);
		rewrite_directive(q, d, a, n);
	} else if (IS("redirect") || IS("redirectpermanent") || IS("redirecttemp") || IS("redirectmatch")) {
		redirect_directive(q, d, a, n);
	} else if (IS("options")) {
		for (int i = 0; i < n; i++) {
			const char *w = lower(p, a[i] + strspn(a[i], "+-"));
			bool off = a[i][0] == '-' || !strcmp(w, "none");
			if (!i && strlen(w) == strlen(a[i])) s->indexes = 0; // without + or -, the list is complete
			if (!strcmp(w, "indexes") || !strcmp(w, "all") || !strcmp(w, "none")) s->indexes = !off;
			else if (!strcmp(w, "multiviews") || !strcmp(w, "execcgi") || !strcmp(w, "includes") || !strcmp(w, "includesnoexec")) {
				if (!off) note(q, "Options %s is not supported", w);
			} else if (strcmp(w, "followsymlinks") && strcmp(w, "symlinksifownermatch")) FAIL("unknown option %s", a[i]);
		}
		NEED(1, -1);
	} else if (IS("directoryindex")) {
		if (n == 1 && ieq(a[0], "disabled")) n = 0;
		s->index = a, s->nindex = n, s->has_index = true;
	} else if (IS("indexignore")) {
		for (int i = 0; i < n; i++) if (!glob_valid(a[i])) FAIL("syntax error in pattern");
		CONCAT(p, s->ignore, s->nignore, s->ignore, s->nignore, a, n);
	} else if (IS("fallbackresource")) {
		NEED(1, 1);
		if (ieq(a[0], "disabled")) s->fallback = "";
		else if (a[0][0] != '/') FAIL("the address of FallbackResource starts with /");
		else s->fallback = a[0];
	} else if (IS("errordocument")) {
		NEED(2, -1);
		long code;
		if (!parse_int(a[0], 400, 599, &code)) FAIL("ErrorDocument needs an error number such as 404");
		kv_put(p, &s->error_docs, pool_fmt(p, "%ld", code), join_words(p, a + 1, n - 1));
	} else if (IS("addtype") || IS("addcharset") || IS("addencoding") || IS("addhandler")) {
		KV **m = IS("addtype") ? &s->types : IS("addcharset") ? &s->charsets : &s->encodings;
		if (IS("addhandler")) {
			NEED(2, -1);
			if (ieq(a[0], "default-handler") || ieq(a[0], "type-map")) return;
			m = &s->programs;
		} else if (IS("addtype") && n > 1 && strstr(lower(p, a[0]), "x-httpd-")) m = &s->programs;
		NEED(2, -1);
		for (int i = 1; i < n; i++) kv_put(p, m, ext(p, a[i]), a[0]);
	} else if (IS("sethandler") || IS("action")) {
		if (n && (ieq(a[0], "none") || ieq(a[0], "default-handler"))) return;
		FAIL("%s runs programs, which hi-host does not do", name);
	} else if (IS("adddefaultcharset")) {
		NEED(1, 1);
		s->default_charset = ieq(a[0], "on") ? "iso-8859-1" : ieq(a[0], "off") ? "" : a[0];
	} else if (IS("forcetype")) {
		NEED(1, 1);
		s->force_type = ieq(a[0], "none") ? "" : a[0];
	} else if (IS("header")) {
		HeaderOp o = {0};
		if (n && (ieq(a[0], "always") || ieq(a[0], "onsuccess"))) o.always = ieq(a[0], "always"), a++, n--;
		NEED(2, 4);
		o.op = lower(p, a[0]), o.name = pool_dup(p, a[1]);
		if (ends(o.name, ":")) o.name[strlen(o.name) - 1] = 0;
		if (!strcmp(o.op, "unset")) {
			*(HeaderOp *)GROW(p, s->headers, s->nheaders) = o;
			NEED(2, 2);
		} else if (!strcmp(o.op, "set") || !strcmp(o.op, "append") || !strcmp(o.op, "merge") || !strcmp(o.op, "add") || !strcmp(o.op, "setifempty")) {
			NEED(3, 4);
			char *v = o.value = pool_dup(p, a[2]);
			bool variable = false;
			for (const char *c = a[2]; *c; c++) {
				if (*c == '%' && c[1] == '%') c++;
				else if (*c == '%') variable = true;
				*v++ = *c;
			}
			*v = 0;
			if (n == 4 || variable) { note(q, "Header %s with a condition or a %%variable is not supported", o.name); return; }
			*(HeaderOp *)GROW(p, s->headers, s->nheaders) = o;
		} else note(q, "Header %s is not supported", a[0]);
	} else if (IS("expiresactive")) {
		NEED(1, 1);
		s->expires_on = on_off(q, a[0]);
	} else if (IS("expiresdefault")) {
		s->expires_default = expiry(q, join_words(p, a, n));
	} else if (IS("expiresbytype")) {
		NEED(2, -1);
		Expiry *e = expiry(q, join_words(p, a + 1, n - 1));
		if (!e) return;
		ExpiryKV *k = pool_alloc(p, sizeof *k);
		*k = (ExpiryKV){lower(p, a[0]), *e, s->expires_by};
		s->expires_by = k;
	} else if (IS("authtype") || IS("authname") || IS("authuserfile") || IS("require") || IS("order") || IS("allow") || IS("deny") || IS("satisfy")) {
		access_directive(q, d, a, n);
	} else if (listed(HARMLESS, d)) note(q, "%s is not supported and was skipped", name);
	else FAIL("hi-host does not know %s", name);
}

static void parse_line(Parser *q, char *line, Open **stack, int *depth) {
	Pool *p = &q->h->pool;
	bool skipping = false;
	for (int i = 0; i < *depth; i++) skipping |= (*stack)[i].skip;
	char **a = NULL;
	int n = 0;
	if (starts(line, "</")) {
		char *t = line + strspn(line, "</>");
		size_t l = strlen(t);
		while (l && strchr("</>", t[l - 1])) l--;
		t = trim(lower(p, pool_dupn(p, t, l)));
		if (!*depth || strcmp((*stack)[*depth - 1].tag, t)) FAIL("%s closes nothing", line);
		Open o = (*stack)[--*depth];
		skipping = false;
		for (int i = 0; i < *depth; i++) skipping |= (*stack)[i].skip;
		if (!o.skip && !skipping) close_part(q, &o);
		return;
	}
	if (*line == '<') {
		size_t l = strlen(line);
		if (line[l - 1] != '>') FAIL("a > is missing");
		char *in = trim(pool_dupn(p, line + 1, l - 2));
		for (char *c = in; *c; c++) if (*c == '\t') *c = ' ';
		char *rest = strchr(in, ' ');
		if (rest) *rest++ = 0;
		Open o = {.tag = lower(p, in)};
		if (skipping) o.skip = true;
		else {
			if ((q->err = words(p, rest ? rest : "", &a, &n))) return;
			open_part(q, &o, a, n);
			if (q->err) return;
		}
		if (*depth >= 32) FAIL("too many parts inside each other");
		(*stack)[(*depth)++] = o;
		return;
	}
	if (skipping) return;
	if ((q->err = words(p, line, &a, &n))) return;
	directive(q, a[0], a + 1, n - 1);
}

Htaccess *htaccess_parse(const char *text, bool post) {
	Htaccess *h = xcalloc(sizeof *h);
	h->refs = 1, h->s = UNSET;
	Pool *p = &h->pool;
	Parser q = {.h = h, .cur = &h->s, .post = post};
	Open *stack = pool_alloc(p, sizeof *stack * 33);
	int depth = 0;
	if (starts(text, "\xEF\xBB\xBF")) text += 3;
	for (int at = 1; *text;) {
		Buf b = {0};
		int first = at;
		for (;;) {
			size_t l = strcspn(text, "\n");
			buf_add(&b, text, l);
			text += l;
			if (*text) text++, at++;
			if (b.n && b.p[b.n - 1] == '\r') b.p[--b.n] = 0;
			if (!b.n || b.p[b.n - 1] != '\\' || !*text) break;
			b.p[--b.n] = 0;
		}
		char *line = trim(buf_pool(&b, p));
		if (!*line || *line == '#') continue;
		parse_line(&q, line, &stack, &depth);
		if (q.err) { h->err = pool_fmt(p, "line %d: %s", first, q.err); return h; }
	}
	if (depth) h->err = pool_fmt(p, "<%s> is not closed", stack[depth - 1].tag);
	else if (q.nconds) h->err = "the last RewriteCond has no RewriteRule";
	return h;
}
void htaccess_free(Htaccess *h) {
	if (__atomic_sub_fetch(&h->refs, 1, __ATOMIC_ACQ_REL)) return;
	pool_free(&h->pool);
	free(h);
}

// target returns where a redirect sends the path, if it applies.
bool redirect_target(Ctx *c, const Redirect *r, char **to, const char **err) {
	if (r->re) {
		char **g;
		int n, hit = re_match(c->p, r->re, c->path, &g, &n);
		if (hit < 0) *err = "a pattern takes too long";
		if (hit != 1) return false;
		for (int i = 0; i < n; i++) g[i] = path_escape(c->p, g[i]);
		*to = expand_groups(c->p, r->to, '$', g, n);
	} else {
		size_t n = strlen(r->prefix);
		if (!starts(c->path, r->prefix)) return false;
		const char *rest = c->path + n;
		if (*rest && *rest != '/' && r->prefix[n - 1] != '/') return false;
		*to = pool_fmt(c->p, "%s%s", r->to, path_escape(c->p, rest));
	}
	if (*c->query && !strchr(*to, '?')) *to = pool_fmt(c->p, "%s?%s", *to, c->query);
	return true;
}

// ---- reading them, with a cache ----

enum { MAX_CACHED = 48, MAX_HTACCESS = 128 << 10 };

static Htaccess *htaccess_in(Ctx *c, const char *dir, bool post, const char **err) { // dir ends with a slash, inside of the site
	Site *s = c->site;
	char *name = pool_fmt(c->p, "%s%s.htaccess", s->dir, dir);
	FsInfo st;
	if (!fs_stat(name, &st)) {
		if (errno == ENOENT || errno == ENOTDIR) return NULL;
		*err = pool_fmt(c->p, "%s: %s", quote(c->p, name), strerror(errno));
		return NULL;
	}
	if (!st.regular || st.size > MAX_HTACCESS) {
		*err = pool_fmt(c->p, "%s: this is not an ordinary small file", quote(c->p, name));
		return NULL;
	}
	char *key = pool_fmt(c->p, "%c%s", post ? 'P' : 'G', dir);
	Htaccess *h = NULL;
	mutex_lock(&s->mu);
	for (Cached *k = s->cache; k; k = k->next) if (!strcmp(k->key, key) && k->h->changed == st.mtime && k->h->size == st.size) {
		h = k->h, k->used = plat_ms();
		__atomic_add_fetch(&h->refs, 1, __ATOMIC_ACQ_REL);
		break;
	}
	mutex_unlock(&s->mu);
	if (!h) {
		char *text = fs_read_all(c->p, name, MAX_HTACCESS, NULL);
		if (!text) { *err = pool_fmt(c->p, "%s: %s", quote(c->p, name), strerror(errno)); return NULL; }
		h = htaccess_parse(text, post);
		h->changed = st.mtime, h->size = st.size;
		h->refs++;
		if (!h->err && !post) for (int i = 0; i < h->nnotes; i++) log_note(":%d note: %s: %s", s->port, quote(c->p, name), h->notes[i]);
		mutex_lock(&s->mu);
		Cached *slot = NULL, *oldest = s->cache;
		for (Cached *k = s->cache; k; k = k->next) {
			if (!strcmp(k->key, key)) slot = k;
			if (k->used < oldest->used) oldest = k;
		}
		if (!slot && s->ncached >= MAX_CACHED) slot = oldest;
		if (slot) htaccess_free(slot->h), free(slot->key);
		else slot = xcalloc(sizeof *slot), slot->next = s->cache, s->cache = slot, s->ncached++;
		slot->key = xstrdup(key), slot->h = h, slot->used = plat_ms();
		mutex_unlock(&s->mu);
	}
	if (h->err) {
		*err = pool_fmt(c->p, "%s: %s", quote(c->p, name), h->err);
		htaccess_free(h);
		return NULL;
	}
	return h;
}

// settings_for reads the .htaccess files from the top folder down to the one of path.
const char *settings_for(Ctx *c, const char *path, bool post, Settings **out) {
	if (c->nall == (int)COUNT(c->all)) return "too many rules";
	Settings *r = *out = &c->all[c->nall++];
	memset(r, 0, sizeof *r);
	r->s = UNSET;
	char *dir = pool_dup(c->p, path);
	strrchr(dir, '/')[1] = 0;
	for (char *end = dir + 1;;) { // dir up to end is the folder to look at
		char kept = *end;
		*end = 0;
		if (end != dir + 1) {
			char *name = pool_dupn(c->p, dir, strlen(dir) - 1);
			FsInfo st;
			if (bad_name(strrchr(name, '/') + 1) || !fs_stat(pool_fmt(c->p, "%s%s", c->site->dir, name), &st) || !st.dir) return NULL; // nothing below can be served either
		}
		const char *err = NULL;
		Htaccess *h = r->nheld < (int)COUNT(r->held) ? htaccess_in(c, dir, post, &err) : NULL;
		if (r->nheld == (int)COUNT(r->held)) err = "too many folders inside each other";
		if (err) return err;
		if (h) {
			r->held[r->nheld++] = h;
			apply(c->p, &r->s, &h->s);
			CONCAT(c->p, r->files, r->nfiles, r->files, r->nfiles, h->files, h->nfiles);
			if (h->rewrite) r->rewrite = h->rewrite, r->rewrite_dir = pool_dup(c->p, dir); // as in Apache, the nearest one alone counts
		}
		*end = kept;
		if (!*end) return NULL;
		end = strchr(end, '/') + 1;
	}
}

// settings_file adds what the <Files> parts say about a name.
Section *settings_file(Ctx *c, Settings *r, const char *name) {
	Section *s = pool_alloc(c->p, sizeof *s);
	*s = r->s;
	for (int i = 0; *name && i < r->nfiles; i++) {
		FileSection *f = &r->files[i];
		if (f->re ? re_match(c->p, f->re, name, NULL, NULL) != 0 : glob_match(f->glob, name)) apply(c->p, s, &f->s);
	}
	return s;
}
