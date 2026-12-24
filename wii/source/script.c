// JavaScript pages: script.go and template.go of hi-host, on QuickJS.
//
// One page runs at a time, on all sites together, and all its memory comes from one
// block that is simply emptied for the next page. So nothing a page does can leak
// or leave the memory of the program in pieces, however long it runs.
#include "hosting.h"
#include "log.h"
#include "prelude_js.h"
#include "quickjs.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

enum { SCRIPT_MS = 5000, MAX_PAGE = 2 << 20, MAX_SOURCE = 256 << 10, MAX_LOG = 100, MAX_WAITING = 3, MAX_FILES = 64, JS_STACK = 200 << 10 };

// ---- memory of the page ----
//
// Every block has a head of 16 bytes with its size. Freed blocks wait in a list for
// their size: steps of 16 bytes for small ones, eighths of a power of two above.

typedef struct Free { struct Free *next; } Free;
enum { SMALL = 1024, CLASSES = SMALL / 16 + 1 + 8 * 16 };
static struct { uint8_t *p; size_t n, at; Free *bin[CLASSES]; } heap;

static size_t class_of(size_t *n) { // rounds n up to the size of the class
	if (*n <= SMALL) {
		size_t c = (*n + 15) / 16;
		*n = c * 16;
		return c;
	}
	int top = 31 - __builtin_clz((uint32_t)*n - 1); // 2^top <= n-1
	size_t step = (size_t)1 << (top - 3), k = (*n - 1 - ((size_t)1 << top)) / step;
	*n = ((size_t)1 << top) + (k + 1) * step;
	return SMALL / 16 + 1 + (size_t)(top - 10) * 8 + k;
}
#define SIZE(p) (((size_t *)(p))[-2])
static void *js_get(void *o, size_t n) {
	(void)o;
	if (!n) n = 1;
	if (n > heap.n) return NULL;
	size_t c = class_of(&n);
	Free *f = heap.bin[c];
	if (f) { heap.bin[c] = f->next; return f; }
	if (heap.at + 16 + n > heap.n) return NULL;
	uint8_t *p = heap.p + heap.at + 16;
	heap.at += 16 + n;
	SIZE(p) = n;
	return p;
}
static void js_put(void *o, void *p) {
	(void)o;
	if (!p) return;
	size_t n = SIZE(p);
	if ((uint8_t *)p + n == heap.p + heap.at) { heap.at -= n + 16; return; } // the last one
	size_t c = class_of(&n);
	((Free *)p)->next = heap.bin[c];
	heap.bin[c] = p;
}
static void *js_zero(void *o, size_t k, size_t n) {
	if (k && n > heap.n / k) return NULL;
	void *p = js_get(o, k * n);
	return p ? memset(p, 0, k * n) : NULL;
}
static size_t js_size(const void *p) { return p ? SIZE(p) : 0; }
static void *js_more(void *o, void *p, size_t n) {
	if (!p) return js_get(o, n);
	if (!n) return js_put(o, p), NULL;
	size_t old = SIZE(p), want = n;
	if (n <= old && n > old / 2) return p;
	if (n > heap.n) return NULL;
	class_of(&want);
	if ((uint8_t *)p + old == heap.p + heap.at && heap.at - old + want <= heap.n) {
		heap.at = heap.at - old + want;
		SIZE(p) = want;
		return p;
	}
	void *q = js_get(o, n);
	if (!q) return NULL;
	memcpy(q, p, MIN(old, n));
	js_put(o, p);
	return q;
}

// ---- one page at a time ----

static Mutex mu;
static Cond ready;
static bool running;
static int waiting;
void script_init(void) {
	mutex_init(&mu), cond_init(&ready);
	heap.p = plat_arena(&heap.n);
}
static bool take_turn(void) {
	mutex_lock(&mu);
	uint64_t until = plat_ms() + 2 * SCRIPT_MS;
	if (running && waiting < MAX_WAITING) {
		waiting++;
		while (running && plat_ms() < until) cond_wait(&ready, &mu, 200);
		waiting--;
	}
	bool ok = !running;
	if (ok) running = true;
	mutex_unlock(&mu);
	return ok;
}
static void end_turn(void) {
	mutex_lock(&mu);
	running = false;
	cond_wake(&ready);
	mutex_unlock(&mu);
}

// ---- pages become programs ----

typedef struct { char *name, *code; int *lines, nlines; } Script;
typedef struct Field { char *k, *v; struct Field *next; } Field;
typedef struct {
	Ctx *c;
	Pool *p;
	JSContext *js;
	Script scripts[MAX_FILES]; int nscripts;
	Buf out;
	Response head; // of the answer; it only counts if the page works
	int status, logged;
	Change *change;
	char *key;
	Field *form, *query;
	uint64_t until;
	bool ended;
	const char *why; // it was stopped
} Run;

typedef struct { Pool *p; Buf out; int *lines, n, cap; } Out;
static void add_line(Out *o, int line) {
	if (o->n == o->cap) {
		int *m = pool_alloc(o->p, sizeof *m * (size_t)(o->cap = o->cap ? 2 * o->cap : 64));
		if (o->n) memcpy(m, o->lines, sizeof *m * (size_t)o->n);
		o->lines = m;
	}
	o->lines[o->n++] = line;
}
static int count_lines(const char *s, size_t n) { int k = 0; for (size_t i = 0; i < n; i++) k += s[i] == '\n'; return k; }
static void add(Out *o, const char *code, size_t n, int line, bool text) {
	buf_add(&o->out, code, n);
	buf_ch(&o->out, '\n');
	for (int i = 0, k = count_lines(code, n); i <= k; i++) add_line(o, text ? line : line + i);
}
static bool blank(const char *s, size_t n) { while (n && isspace((uint8_t)*s)) s++, n--; return !n; }
static bool continues(const char *s) { // as in <% } %> <% else { %>
	static const char *const W[] = {"else", "catch", "finally", "case", "default"};
	while (isspace((uint8_t)*s)) s++;
	for (size_t i = 0; i < COUNT(W); i++) {
		size_t n = strlen(W[i]);
		if (!strncmp(s, W[i], n) && !isalnum((uint8_t)s[n]) && s[n] != '_') return true;
	}
	return false;
}

// translate turns a page into a function that writes it. <% %> holds code, <%= %>
// writes a value made safe for HTML, <%- %> writes it as it is, <%-- --%> is a comment.
static const char *translate(Pool *p, const char *name, const char *page, Script *s) {
	Out o = {.p = p};
	if (starts(page, "\xEF\xBB\xBF")) page += 3;
	add_line(&o, 0); // lines are counted from 1
	static const char HEAD[] = "(function(include, data, $write, $escape) {";
	add(&o, HEAD, sizeof HEAD - 1, 1, true);
	int line = 1;
	while (*page) {
		const char *tag = strstr(page, "<%");
		size_t n = tag ? (size_t)(tag - page) : strlen(page);
		if (n && !(blank(page, n) && tag && continues(tag + 2))) {
			Buf b = {0};
			buf_str(&b, "$write(");
			json_quoten(&b, page, n);
			buf_ch(&b, ')');
			add(&o, b.p, b.n, line, true);
			buf_free(&b);
		}
		line += count_lines(page, n);
		if (!tag) break;
		const char *rest = tag + 2;
		if (*rest == '%') { // <%% writes <%
			add(&o, "$write(\"<%\")", 12, line, true);
			page = rest + 1;
			continue;
		}
		const char *end = starts(rest, "--") ? "--%>" : "%>", *stop = strstr(rest, end);
		if (!stop) {
			buf_free(&o.out);
			return pool_fmt(p, "%s line %d: %s is missing", name, line, end);
		}
		n = (size_t)(stop - rest);
		char kind = n && end[0] == '%' ? *rest : 0;
		if (end[0] == '-' || kind == '#') {
		} else if (kind == '=' || kind == '-') {
			const char *code = rest + 1, *last = stop;
			int first = line;
			while (code < last && isspace((uint8_t)*code)) first += *code++ == '\n';
			while (last > code && isspace((uint8_t)last[-1])) last--;
			while (last > code && last[-1] == ';') last--;
			Buf b = {0};
			buf_str(&b, kind == '-' ? "$write(" : "$escape(");
			buf_add(&b, code, (size_t)(last - code));
			buf_str(&b, "\n)");
			add(&o, b.p, b.n, first, false);
			buf_free(&b);
		} else add(&o, rest, n, line, false);
		line += count_lines(rest, n);
		page = stop + strlen(end);
		if (kind != '=' && kind != '-') { // the end of a line of code is not part of the page
			if (page[0] == '\r' && page[1] == '\n') page += 2, line++;
			else if (*page == '\n') page++, line++;
		}
	}
	buf_str(&o.out, "})");
	add_line(&o, line);
	*s = (Script){pool_dup(p, name), buf_pool(&o.out, p), o.lines, o.n};
	return NULL;
}

// where names the page and line of a stack trace.
static char *where(Run *r, const char *stack, bool *syntax) {
	for (const char *l = stack; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
		size_t n = strcspn(l, "\n");
		char *row = pool_dupn(r->p, l, n);
		for (int i = 0; i < r->nscripts; i++) {
			Script *s = &r->scripts[i];
			size_t m = strlen(s->name);
			for (char *f = row; (f = strstr(f, s->name)); f++) {
				if (f == row || (f[-1] != ' ' && f[-1] != '(') || f[m] != ':' || !isdigit((uint8_t)f[m + 1])) continue;
				int at = atoi(f + m + 1);
				if (syntax) *syntax = true;
				return pool_fmt(r->p, "%s line %d", s->name, s->lines[MIN(MAX(at, 0), s->nlines - 1)]);
			}
		}
	}
	return NULL;
}

static char *text_of(Run *r, JSValueConst v) { // NULL if it threw
	if (JS_IsUndefined(v) || JS_IsNull(v)) return "";
	size_t n;
	const char *s = JS_ToCStringLen(r->js, &n, v);
	if (!s) return NULL;
	char *t = utf8_ok(s, n) ? pool_dupn(r->p, s, n) : utf8_fix(r->p, s, n);
	JS_FreeCString(r->js, s);
	return t;
}

// explain describes the pending exception.
static const char *explain(Run *r, bool compiling) {
	JSContext *js = r->js;
	r->until = plat_ms() + 1000; // for the texts below
	JSValue ex = JS_GetException(js);
	if (r->ended) return NULL;
	JS_ClearUncatchableError(js, ex);
	char *msg = NULL, *stack = NULL;
	if (JS_IsError(ex)) {
		JSValue v = JS_GetPropertyStr(js, ex, "stack");
		if (JS_IsString(v)) stack = text_of(r, v);
	}
	msg = text_of(r, ex);
	if (!msg) JS_FreeValue(js, JS_GetException(js)), msg = "an error without a text";
	if (r->why) msg = (char *)r->why;
	else if (strstr(msg, "out of memory")) msg = "the page uses too much memory";
	else if (starts(msg, "RangeError: Maximum call stack") || strstr(msg, "stack overflow")) msg = "functions or includes call each other without end";
	char *at = where(r, stack, NULL);
	if (!at) return msg;
	return compiling ? pool_fmt(r->p, "%s: %s", at, msg) : pool_fmt(r->p, "%s (%s)", msg, at);
}

// ---- what pages can use ----

#define RUN Run *r = JS_GetContextOpaque(js); (void)self, (void)argc, (void)argv
#define ARG(i) ((i) < argc ? argv[i] : JS_UNDEFINED)
#define F(name) static JSValue name(JSContext *js, JSValueConst self, int argc, JSValueConst *argv)
#define TEXT(var, i) char *var = text_of(r, ARG(i)); if (!var) return JS_EXCEPTION

static JSValue stop(Run *r) { // ends the page without an error
	r->ended = true;
	JS_ThrowInternalError(r->js, "the page has ended");
	JSValue ex = JS_GetException(r->js);
	JS_SetUncatchableError(r->js, ex);
	return JS_Throw(r->js, ex);
}
static bool put(Run *r, const char *s, size_t n, bool escape) {
	if (r->out.n + n > MAX_PAGE) return JS_ThrowTypeError(r->js, "the page is larger than %d MB", MAX_PAGE >> 20), false;
	if (escape) html_escape(&r->out, s, n); else buf_add(&r->out, s, n);
	return true;
}
static JSValue put_value(JSContext *js, JSValueConst v, bool escape) {
	Run *r = JS_GetContextOpaque(js);
	if (JS_IsUndefined(v) || JS_IsNull(v)) return JS_UNDEFINED;
	size_t n;
	const char *s = JS_ToCStringLen(js, &n, v);
	if (!s) return JS_EXCEPTION;
	bool ok = put(r, s, n, escape);
	JS_FreeCString(js, s);
	return ok ? JS_UNDEFINED : JS_EXCEPTION;
}
F(f_write) { (void)self; return put_value(js, ARG(0), false); }
F(f_escape) { (void)self; return put_value(js, ARG(0), true); }
F(f_escape_html) {
	RUN;
	TEXT(s, 0);
	Buf b = {0};
	html_escape(&b, s, strlen(s));
	JSValue v = JS_NewStringLen(js, buf_c(&b), b.n);
	buf_free(&b);
	return v;
}
F(f_exit) { RUN; return stop(r); }
F(f_random_id) { RUN; return JS_NewString(js, random_hex(r->p, 32)); }
F(f_hash) {
	RUN;
	TEXT(s, 0);
	if (strlen(s) > 72) return JS_ThrowTypeError(js, "password length exceeds 72 bytes");
	return JS_NewString(js, bcrypt_make(r->p, s, 10));
}
F(f_check) {
	RUN;
	TEXT(a, 0);
	TEXT(b, 1);
	return JS_NewBool(js, bcrypt_ok(a, b));
}
F(f_log) {
	RUN;
	Buf b = {0};
	for (int i = 0; i < argc; i++) {
		char *s = text_of(r, argv[i]);
		if (!s) { buf_free(&b); return JS_EXCEPTION; }
		if (i) buf_ch(&b, ' ');
		buf_str(&b, s);
	}
	if (++r->logged <= MAX_LOG) log_note(":%d log: %s: %s", r->c->site->port, clean_text(r->p, r->c->rq->path), clean_text(r->p, buf_c(&b)));
	buf_free(&b);
	return JS_UNDEFINED;
}

static Change *saved(Run *r) {
	if (!r->change) {
		Change *c;
		const char *err = change_begin(r->c->site->data, r->p, &c);
		if (err) return JS_ThrowTypeError(r->js, "%s", err), NULL;
		r->change = c;
	}
	return r->change;
}
F(f_store_get) {
	RUN;
	TEXT(k, 0);
	if (!saved(r)) return JS_EXCEPTION;
	const char *v = change_get(r->change, k);
	return v ? JS_NewString(js, v) : JS_UNDEFINED;
}
F(f_store_set) {
	RUN;
	TEXT(k, 0);
	TEXT(v, 1);
	if (!saved(r)) return JS_EXCEPTION;
	if (strlen(v) > MAX_DATA || r->p->total > 6 * (size_t)MAX_DATA) return JS_ThrowTypeError(js, "the saved data would be larger than %d MB", MAX_DATA >> 20);
	change_set(r->change, k, v);
	return JS_UNDEFINED;
}
F(f_store_delete) {
	RUN;
	TEXT(k, 0);
	if (!saved(r)) return JS_EXCEPTION;
	change_set(r->change, k, NULL);
	return JS_UNDEFINED;
}
F(f_store_keys) {
	RUN;
	if (!saved(r)) return JS_EXCEPTION;
	char **k;
	int n = change_keys(r->change, &k);
	JSValue a = JS_NewArray(js);
	for (int i = 0; i < n; i++) JS_SetPropertyUint32(js, a, (uint32_t)i, JS_NewString(js, k[i]));
	return a;
}

F(f_values) {
	RUN;
	TEXT(k, 0);
	JSValue a = JS_NewArray(js);
	uint32_t n = 0;
	for (int i = 0; i < 2; i++) for (Field *f = i ? r->query : r->form; f; f = f->next)
		if (!strcmp(f->k, k)) JS_SetPropertyUint32(js, a, n++, JS_NewString(js, f->v));
	return a;
}
static bool is_token(const char *s) {
	if (!*s) return false;
	for (; *s; s++) if (*s <= ' ' || *s >= 127 || strchr("()<>@,;:\\\"/[]?={}", *s)) return false;
	return true;
}
F(f_set_header) {
	RUN;
	TEXT(k, 0);
	TEXT(v, 1);
	if (!is_token(k) || ieq(k, "Content-Length") || ieq(k, "Transfer-Encoding") || ieq(k, "Connection") || ieq(k, "Set-Cookie"))
		return JS_ThrowTypeError(js, "setHeader cannot set \"%s\"", k);
	rs_set(r->c->rq, &r->head, k, v);
	return JS_UNDEFINED;
}
F(f_redirect) {
	RUN;
	int32_t status = 303;
	if (!JS_IsUndefined(ARG(1)) && JS_ToInt32(js, &status, ARG(1))) return JS_EXCEPTION;
	TEXT(to, 0);
	if (!*to || status < 300 || status > 399 || status == 304) return JS_ThrowTypeError(js, "redirect needs an address, and a status from 300 to 399 if any");
	r->status = status;
	rs_set(r->c->rq, &r->head, "Location", to);
	return stop(r);
}
static char *cookie_escape(Pool *p, const char *s) {
	Buf b = {0};
	for (; *s; s++) {
		if (isalnum((uint8_t)*s) || strchr("-_.~$&+=:@", *s)) buf_ch(&b, *s);
		else buf_fmt(&b, "%%%02X", (uint8_t)*s);
	}
	return buf_pool(&b, p);
}
F(f_cookie) {
	RUN;
	TEXT(name, 0);
	TEXT(value, 1);
	if (!strcmp(name, USER_COOKIE) || !strcmp(name, SIGN_IN_COOKIE)) return JS_ThrowTypeError(js, "this cookie belongs to hi.login");
	if (!is_token(name)) return JS_ThrowTypeError(js, "\"%s\" cannot be the name of a cookie", name);
	bool gone = JS_IsUndefined(ARG(1)) || JS_IsNull(ARG(1)), http_only = true;
	double age = 0;
	char *path = "/";
	if (JS_IsObject(ARG(2))) {
		JSValue v = JS_GetPropertyStr(js, ARG(2), "days");
		if (!JS_IsUndefined(v) && !gone) { JS_ToFloat64(js, &age, v); age = age * 86400; }
		v = JS_GetPropertyStr(js, ARG(2), "path");
		if (!JS_IsUndefined(v) && !(path = text_of(r, v))) return JS_EXCEPTION;
		v = JS_GetPropertyStr(js, ARG(2), "httpOnly");
		if (!JS_IsUndefined(v)) http_only = JS_ToBool(js, v);
	}
	Buf b = {0};
	buf_fmt(&b, "%s=%s", name, cookie_escape(r->p, value));
	if (*path) buf_str(&b, "; Path=");
	for (; *path; path++) if ((uint8_t)*path >= ' ' && (uint8_t)*path < 127 && *path != ';') buf_ch(&b, *path);
	if (gone || age <= -1) buf_str(&b, "; Max-Age=0");
	else if (age >= 1) buf_fmt(&b, "; Max-Age=%lld", (long long)MIN(age, 2e9));
	if (http_only) buf_str(&b, "; HttpOnly");
	buf_str(&b, "; SameSite=Lax");
	rs_add(r->c->rq, &r->head, "Set-Cookie", buf_pool(&b, r->p));
	return JS_UNDEFINED;
}
F(f_get_status) { RUN; return JS_NewInt32(js, r->status); }
F(f_set_status) {
	RUN;
	int32_t n;
	if (JS_ToInt32(js, &n, ARG(0))) return JS_EXCEPTION;
	if (n < 200 || n > 599) return JS_ThrowTypeError(js, "the status must be from 200 to 599");
	r->status = n;
	return JS_UNDEFINED;
}
F(f_login) {
	RUN;
	const Request *q = r->c->rq;
	TEXT(to, 0);
	if (!*to) to = strcmp(q->method, "POST") && *q->query ? pool_fmt(r->p, "%s?%s", q->rawpath, q->query) : (char *)q->rawpath;
	if (!local_path(to)) return JS_ThrowTypeError(js, "hi.login needs an address on this site that starts with /");
	char *cookie, *location;
	const char *err = start_sign_in(r->c, r->key, to, &cookie, &location);
	if (err) return JS_ThrowTypeError(js, "%s", err);
	rs_add(r->c->rq, &r->head, "Set-Cookie", cookie);
	rs_set(r->c->rq, &r->head, "Location", location);
	r->status = 303;
	return stop(r);
}
F(f_logout) {
	RUN;
	rs_add(r->c->rq, &r->head, "Set-Cookie", set_cookie(r->p, USER_COOKIE, "", -1));
	JS_SetPropertyStr(js, self, "user", JS_NULL);
	return JS_UNDEFINED;
}

static JSValue compile(Run *r, const char *name, const char *text, const char **err) {
	if (r->nscripts == MAX_FILES) return *err = "too many files are included", JS_EXCEPTION;
	Script *s = &r->scripts[r->nscripts];
	if ((*err = translate(r->p, name, text, s))) return JS_EXCEPTION;
	r->nscripts++;
	JSValue f = JS_Eval(r->js, s->code, strlen(s->code), s->name, JS_EVAL_TYPE_GLOBAL);
	if (JS_IsException(f)) *err = explain(r, true);
	return f;
}
static char *read_file(Run *r, File *f, int64_t size, size_t max, size_t *n) {
	char *s = pool_alloc(r->p, (size_t)MIN(size, (int64_t)max) + 1);
	*n = 0;
	for (int got; *n < (size_t)size && *n < max; *n += (size_t)got) if ((got = fs_read(f, s + *n, (int)MIN((size_t)size - *n, 32768))) <= 0) break;
	return s;
}

// f_load finds the file of an include. It returns the folder of the file and the
// function that writes it; other files than JavaScript pages are written at once.
F(f_load) {
	RUN;
	TEXT(dir, 0);
	TEXT(name, 1);
	name = path_clean(r->p, *name == '/' ? name : pool_fmt(r->p, "%s/%s", dir, name)) + 1;
	for (int i = 0; i < r->nscripts; i++) if (!strcmp(r->scripts[i].name, name)) {
		// Compiled again rather than kept: it is quick, and includes are rarely repeated.
		Script *s = &r->scripts[i];
		JSValue f = JS_Eval(js, s->code, strlen(s->code), s->name, JS_EVAL_TYPE_GLOBAL), a = JS_NewArray(js);
		if (JS_IsException(f)) return f;
		char *slash = strrchr(name, '/');
		JS_SetPropertyUint32(js, a, 0, JS_NewString(js, slash ? pool_fmt(r->p, "/%.*s", (int)(slash - name), name) : "/"));
		JS_SetPropertyUint32(js, a, 1, f);
		return a;
	}
	File *f;
	FsInfo st;
	if (site_open(r->c, name, &f, &st)) return JS_ThrowTypeError(js, "include: %s", r->c->rs->reason);
	if (!f) return JS_ThrowTypeError(js, "include: %s is a folder", name);
	bool script = iends(name, SCRIPT_EXT);
	if (!script && is_program(name)) { fs_close(f); return JS_ThrowTypeError(js, "include: %s is a program of another kind", name); }
	if (st.size > (script ? MAX_SOURCE : MAX_PAGE)) { fs_close(f); return JS_ThrowTypeError(js, "include: %s is too large", name); }
	size_t n;
	char *text = read_file(r, f, st.size, MAX_PAGE, &n);
	fs_close(f);
	if (!script) return put(r, text, n, false) ? JS_UNDEFINED : JS_EXCEPTION;
	const char *err;
	JSValue fn = compile(r, name, text, &err);
	if (JS_IsException(fn)) return JS_ThrowTypeError(js, "include: %s", err ? err : "the page has ended");
	JSValue a = JS_NewArray(js);
	char *slash = strrchr(name, '/');
	JS_SetPropertyUint32(js, a, 0, JS_NewString(js, slash ? pool_fmt(r->p, "/%.*s", (int)(slash - name), name) : "/"));
	JS_SetPropertyUint32(js, a, 1, fn);
	return a;
}

// ---- what the visitor sent ----

static void field(Pool *p, Field ***last, const char *k, const char *v) {
	**last = pool_alloc(p, sizeof ***last);
	***last = (Field){utf8_fix(p, k, strlen(k)), utf8_fix(p, v, strlen(v)), NULL};
	*last = &(**last)->next;
}
static Field *fields(Pool *p, const char *s) {
	Field *first = NULL, **last = &first;
	for (int count = 0; s && *s && count < 5000; count++) {
		size_t n = strcspn(s, "&");
		char *k = pool_dupn(p, s, n), *v = strchr(k, '=');
		if (v) *v++ = 0; else v = "";
		if (n && !strchr(k, ';') && !strchr(v, ';') && url_unescape(k, true, NULL) && (!*v || url_unescape(v, true, NULL))) field(p, &last, k, v);
		s += n;
		if (*s) s++;
	}
	return first;
}
// param finds name="..." in a header such as Content-Disposition.
static char *param(Pool *p, const char *h, const char *name) {
	size_t n = strlen(name);
	for (const char *s = strchr(h, ';'); s; s = strchr(s, ';')) {
		s++;
		s += strspn(s, " \t");
		if (strncasecmp(s, name, n) || s[n] != '=') {
			for (bool q = false; *s && (q || *s != ';'); s++) if (*s == '"') q = !q;
			continue;
		}
		s += n + 1;
		if (*s != '"') return pool_dupn(p, s, strcspn(s, "; \t"));
		Buf b = {0};
		for (s++; *s && *s != '"'; s++) {
			if (*s == '\\' && s[1]) s++;
			buf_ch(&b, *s);
		}
		return buf_pool(&b, p);
	}
	return NULL;
}
static bool multipart(Pool *p, const char *type, const char *d, size_t n, Field **out) {
	char *mark = param(p, type, "boundary");
	if (!mark || !*mark || strlen(mark) > 100) return false;
	char *line = pool_fmt(p, "\r\n--%s", mark);
	size_t m = strlen(line);
	const char *end = d + n, *at;
	if (n >= m - 2 && !memcmp(d, line + 2, m - 2)) at = d + m - 2;
	else if ((at = memmem(d, n, line, m))) at += m;
	else return false;
	for (int count = 0; count < 1000; count++) {
		if (end - at >= 2 && !memcmp(at, "--", 2)) return true;
		while (at < end && (*at == ' ' || *at == '\t')) at++;
		if (end - at < 2 || memcmp(at, "\r\n", 2)) return false;
		const char *stop = memmem(at, (size_t)(end - at), "\r\n\r\n", 4), *next;
		if (!stop) return false;
		char *head = pool_dupn(p, at + 2, stop > at ? (size_t)(stop - at - 2) : 0);
		stop += 4;
		if (!(next = memmem(stop - 2, (size_t)(end - stop) + 2, line, m))) return false;
		for (char *l = head, *e; l; l = e) {
			if ((e = strstr(l, "\r\n"))) *e = 0, e += 2;
			if (!istarts(l, "Content-Disposition:")) continue;
			char *name = param(p, l, "name");
			if (name && !param(p, l, "filename")) field(p, &out, name, pool_dupn(p, stop, next > stop ? (size_t)(next - stop) : 0));
		}
		at = next + m;
	}
	return false;
}

// foreign finds forms that another site sent in the name of a visitor.
static const char *foreign(Ctx *c) {
	if (!strcmp(rq_get(c->rq, "Sec-Fetch-Site"), "cross-site")) return "a form of another site was sent here";
	static const char *const H[] = {"Origin", "Referer"};
	for (int i = 0; i < 2; i++) {
		const char *v = rq_get(c->rq, H[i]);
		if (!*v || !strcmp(v, "null")) continue;
		const char *h = strstr(v, "://");
		Request q = {.host = ""};
		if (h) {
			char *a = pool_dupn(c->p, h + 3, strcspn(h + 3, "/?#"));
			if (strchr(a, '@')) a = strrchr(a, '@') + 1;
			q.host = a;
		}
		if (!*q.host || !ieq(host_of(&q, c->p), host_of(c->rq, c->p))) return pool_fmt(c->p, "a form of another site was sent here: %s", quote(c->p, v));
		return NULL;
	}
	return NULL;
}

// ---- the page ----

static void put_text(JSContext *js, JSValueConst o, const char *k, const char *v) {
	JS_DefinePropertyValueStr(js, o, k, JS_NewString(js, v), JS_PROP_C_W_E);
}
static JSValue dict(Run *r, Field *f) { // the first value of each name counts
	JSValue o = JS_NewObjectProto(r->js, JS_NULL);
	for (; f; f = f->next) {
		JSAtom a = JS_NewAtom(r->js, f->k);
		if (JS_GetOwnProperty(r->js, NULL, o, a) == 0) put_text(r->js, o, f->k, f->v);
		JS_FreeAtom(r->js, a);
	}
	return o;
}
typedef struct { const char *name; JSCFunction *f; int args; } Func;
static void define(JSContext *js, JSValueConst o, const Func *f, size_t n) {
	for (size_t i = 0; i < n; i++) JS_SetPropertyStr(js, o, f[i].name, JS_NewCFunction(js, f[i].f, f[i].name, f[i].args));
}

static void set_up(Run *r, const char *body) {
	JSContext *js = r->js;
	Pool *p = r->p;
	const Request *q = r->c->rq;
	JSValue g = JS_GetGlobalObject(js);
	Field *cookies = NULL, **last = &cookies, *headers = NULL, **hlast = &headers;
	for (const Header *h = q->headers; h; h = h->next) {
		if (!ieq(h->name, "Cookie")) {
			if (!ieq(h->name, "Host")) field(p, &hlast, lower(p, h->name), rq_get(q, h->name));
			continue;
		}
		for (char *s = pool_dup(p, h->value), *next; s; s = next) {
			if ((next = strchr(s, ';'))) *next++ = 0;
			s = trim(s);
			char *v = strchr(s, '=');
			if (v) *v++ = 0; else v = "";
			size_t n = strlen(v);
			if (n > 1 && *v == '"' && v[n - 1] == '"') v[n - 1] = 0, v++;
			if (!is_token(s) || !strcmp(s, USER_COOKIE) || !strcmp(s, SIGN_IN_COOKIE)) continue;
			char *u = pool_dup(p, v);
			v = url_unescape(u, false, NULL) ? u : v;
			Field *old = cookies;
			while (old && strcmp(old->k, s)) old = old->next;
			if (old) old->v = utf8_fix(p, v, strlen(v)); // the last one counts
			else field(p, &last, s, v);
		}
	}
	JS_SetPropertyStr(js, g, "query", dict(r, r->query));
	JS_SetPropertyStr(js, g, "form", dict(r, r->form));
	JS_SetPropertyStr(js, g, "cookies", dict(r, cookies));

	JSValue o = JS_NewObject(js);
	put_text(js, o, "method", q->method);
	put_text(js, o, "path", utf8_fix(p, q->path, strlen(q->path)));
	put_text(js, o, "url", *q->query ? pool_fmt(p, "%s?%s", q->rawpath, q->query) : q->rawpath);
	put_text(js, o, "host", q->host);
	put_text(js, o, "ip", client_text(q, p));
	JS_SetPropertyStr(js, o, "headers", dict(r, headers));
	put_text(js, o, "body", body);
	static const Func REQUEST[] = {{"values", f_values, 1}};
	define(js, o, REQUEST, COUNT(REQUEST));
	JS_SetPropertyStr(js, g, "request", o);

	o = JS_NewObject(js);
	static const Func RESPONSE[] = {{"setHeader", f_set_header, 2}, {"redirect", f_redirect, 2}, {"cookie", f_cookie, 3}};
	define(js, o, RESPONSE, COUNT(RESPONSE));
	JS_DefinePropertyGetSet(js, o, JS_NewAtom(js, "status"), JS_NewCFunction(js, f_get_status, "status", 0), JS_NewCFunction(js, f_set_status, "status", 1), JS_PROP_ENUMERABLE);
	JS_SetPropertyStr(js, g, "response", o);

	o = JS_NewObject(js);
	static const Func STORE[] = {{"get", f_store_get, 1}, {"set", f_store_set, 2}, {"delete", f_store_delete, 1}, {"keys", f_store_keys, 0}};
	define(js, o, STORE, COUNT(STORE));
	JS_SetPropertyStr(js, g, "$store", o);

	static const Func GLOBAL[] = {{"$write", f_write, 1}, {"$escape", f_escape, 1}, {"$load", f_load, 2}, {"escapeHtml", f_escape_html, 1}, {"exit", f_exit, 0},
		{"randomId", f_random_id, 0}, {"hashPassword", f_hash, 1}, {"checkPassword", f_check, 2}, {"log", f_log, 1}};
	define(js, g, GLOBAL, COUNT(GLOBAL));

	o = JS_NewObject(js);
	JS_SetPropertyStr(js, o, "available", JS_NewBool(js, from_hi(q, p))); // whether hi.login can work at this address
	JSValue user = JS_NULL;
	Signed v = {0};
	if (get_signed(p, r->key, q, USER_COOKIE, &v)) {
		user = JS_NewObject(js);
		put_text(js, user, "id", v.id), put_text(js, user, "name", v.name);
	}
	JS_SetPropertyStr(js, o, "user", user);
	put_text(js, o, "token", site_token(p, r->key, q, v.id ? v.id : "")); // forms carry it, so that the page can tell its own from forged ones
	static const Func HI[] = {{"login", f_login, 1}, {"logout", f_logout, 0}};
	define(js, o, HI, COUNT(HI));
	JS_SetPropertyStr(js, g, "hi", o);
}

static int on_tick(JSContext *js, void *o) {
	(void)js;
	Run *r = o;
	if (r->until > plat_ms()) return 0;
	if (!r->why) r->why = "the page ran for more than 5 seconds";
	return 1;
}

static const char *run_page(Run *r, const char *name, const char *text, const char *body) {
	static const JSMallocFunctions MEM = {js_zero, js_get, js_put, js_more, js_size};
	heap.at = 0;
	memset(heap.bin, 0, sizeof heap.bin);
	r->until = plat_ms() + SCRIPT_MS;
	JSRuntime *rt = JS_NewRuntime2(&MEM, NULL);
	JSContext *js = r->js = rt ? JS_NewContext(rt) : NULL;
	if (!js) return "there is not enough memory for a page";
	JS_SetMaxStackSize(rt, JS_STACK);
	JS_UpdateStackTop(rt);
	JS_SetInterruptHandler(rt, on_tick, r);
	JS_SetContextOpaque(js, r);
	set_up(r, body);
	JSValue prelude = JS_Eval(js, (const char *)PRELUDE, sizeof PRELUDE - 1, "hi-host", JS_EVAL_TYPE_GLOBAL);
	if (JS_IsException(prelude)) return explain(r, false);
	const char *err;
	JSValue main = compile(r, name, text, &err);
	if (JS_IsException(main)) return err;
	JSValue arg = JS_NewString(js, name), v = JS_Call(js, prelude, JS_UNDEFINED, 1, &arg);
	if (JS_IsException(v)) return explain(r, false);
	JSContext *other;
	for (int k; (k = JS_ExecutePendingJob(rt, &other));) if (k < 0) return explain(r, false);
	return NULL;
}

// script_run answers with a JavaScript page. name is its path without a slash.
void script_run(Ctx *c, const char *name, File *f, FsInfo *st) {
	Request *q = c->rq;
	Response *s = c->rs;
	Pool *p = c->p;
	bool post = !strcmp(q->method, "POST");
	const char *why = post ? foreign(c) : NULL, *body = "";
	if (why) { fail(c, 403, why); return; }
	if (q->body_error) { fail(c, q->body_error, q->body_error == 413 ? "the form cannot be read: it is larger than 1 MB" : "the form cannot be read"); return; }
	if (st->size > MAX_SOURCE) { fail(c, 500, pool_fmt(p, "%s is too large for a JavaScript page", name)); return; }
	Run *r = pool_alloc(p, sizeof *r);
	r->c = c, r->p = p, r->status = 200;
	r->query = fields(p, q->query);
	if (post && q->body) {
		const char *type = rq_get(q, "Content-Type");
		char *kind = trim(lower(p, pool_dupn(p, type, strcspn(type, ";"))));
		if (!strcmp(kind, "application/x-www-form-urlencoded")) r->form = fields(p, q->body);
		else if (!strcmp(kind, "multipart/form-data")) {
			if (!multipart(p, type, q->body, q->body_len, &r->form)) { fail(c, 400, "the form cannot be read: it is not complete"); return; }
		} else body = utf8_fix(p, q->body, q->body_len);
	}
	size_t n;
	char *text = read_file(r, f, st->size, MAX_SOURCE, &n);
	const char *err = data_key(c->site->data, p, &r->key);
	if (err) { fail(c, 500, clean_text(p, err)); return; }
	if (!take_turn()) { fail(c, 503, "too many pages are running"); return; }
	rs_set(q, &r->head, "Content-Type", "text/html; charset=utf-8");
	rs_set(q, &r->head, "Cache-Control", "no-store");
	err = run_page(r, name, text, body);
	if (r->change) {
		const char *e = change_end(r->change, !err);
		if (!err) err = e;
	}
	end_turn();
	if (err) { buf_free(&r->out); fail(c, 500, clean_text(p, err)); return; }
	s->reason = NULL;
	for (Header *h = r->head.headers; h; h = h->next) rs_del(s, h->name);
	for (Header *h = r->head.headers; h; h = h->next) rs_add(q, s, h->name, h->value);
	if (r->status >= 300) {
		c->page_type = rs_get(&r->head, "Content-Type");
		c->page = buf_pool(&r->out, p);
		s->reason = pool_fmt(p, "status set by %s", name);
		reply(c, r->status);
		return;
	}
	if (r->status == 204) buf_free(&r->out);
	s->body = r->out;
	reply(c, r->status);
}
