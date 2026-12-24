#include "util.h"
#include "plat.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

static void *must(void *p, size_t n) {
	if (!p) plat_die("out of memory (%u bytes)", (unsigned)n);
	return p;
}
void *xmalloc(size_t n) { return must(malloc(n ? n : 1), n); }
void *xcalloc(size_t n) { return must(calloc(1, n ? n : 1), n); }
void *xrealloc(void *p, size_t n) { return must(realloc(p, n ? n : 1), n); }
char *xstrdup(const char *s) { size_t n = strlen(s) + 1; return memcpy(xmalloc(n), s, n); }

struct PoolBlock { PoolBlock *next; size_t used, size; uint64_t data[]; };

void *pool_alloc(Pool *p, size_t n) {
	n = (MAX(n, 1) + 7) & ~(size_t)7;
	PoolBlock *b = p->head;
	if (!b || b->size - b->used < n) {
		size_t size = MAX(n, 2048 - sizeof *b);
		PoolBlock *nb = xmalloc(sizeof *nb + size);
		nb->used = 0, nb->size = size;
		p->total += size;
		if (b && n > 1024) { // a big one goes behind, so the rest of b stays in use
			nb->next = b->next, b->next = nb;
		} else {
			nb->next = b, p->head = nb;
		}
		b = nb;
	}
	void *r = (char *)b->data + b->used;
	b->used += n;
	return memset(r, 0, n);
}
char *pool_dupn(Pool *p, const char *s, size_t n) {
	char *r = pool_alloc(p, n + 1);
	if (n) memcpy(r, s, n);
	return r;
}
char *pool_dup(Pool *p, const char *s) { return pool_dupn(p, s, strlen(s)); }
char *pool_fmt(Pool *p, const char *f, ...) {
	va_list a, b;
	va_start(a, f);
	va_copy(b, a);
	int n = vsnprintf(NULL, 0, f, a);
	va_end(a);
	char *r = pool_alloc(p, (size_t)MAX(n, 0) + 1);
	vsnprintf(r, (size_t)MAX(n, 0) + 1, f, b);
	va_end(b);
	return r;
}
void pool_free(Pool *p) {
	for (PoolBlock *b = p->head, *n; b; b = n) n = b->next, free(b);
	p->head = NULL, p->total = 0;
}

void buf_reserve(Buf *b, size_t extra) {
	size_t need = b->n + extra + 1;
	if (need <= b->cap) return;
	size_t cap = MAX(b->cap + b->cap / 2, 128);
	b->cap = MAX(cap, need);
	b->p = xrealloc(b->p, b->cap);
}
void buf_add(Buf *b, const void *p, size_t n) {
	buf_reserve(b, n);
	if (n) memcpy(b->p + b->n, p, n);
	b->p[b->n += n] = 0;
}
void buf_str(Buf *b, const char *s) { buf_add(b, s, strlen(s)); }
void buf_ch(Buf *b, char c) { buf_add(b, &c, 1); }
void buf_vfmt(Buf *b, const char *f, va_list a) {
	va_list c;
	va_copy(c, a);
	int n = vsnprintf(NULL, 0, f, c);
	if (n < 0) n = 0;
	va_end(c);
	buf_reserve(b, (size_t)n);
	vsnprintf(b->p + b->n, (size_t)n + 1, f, a);
	b->n += (size_t)n;
}
void buf_fmt(Buf *b, const char *f, ...) {
	va_list a;
	va_start(a, f);
	buf_vfmt(b, f, a);
	va_end(a);
}
void buf_drop(Buf *b, size_t n) {
	if (n >= b->n) b->n = 0;
	else memmove(b->p, b->p + n, b->n -= n);
	if (b->p) b->p[b->n] = 0;
}
void buf_free(Buf *b) { free(b->p); *b = (Buf){0}; }
char *buf_pool(Buf *b, Pool *p) {
	char *r = pool_dupn(p, b->p, b->n);
	buf_free(b);
	return r;
}

bool ieq(const char *a, const char *b) { return strcasecmp(a, b) == 0; }
bool starts(const char *s, const char *x) { return strncmp(s, x, strlen(x)) == 0; }
bool istarts(const char *s, const char *x) { return strncasecmp(s, x, strlen(x)) == 0; }
bool ends(const char *s, const char *x) { size_t a = strlen(s), b = strlen(x); return a >= b && !strcmp(s + a - b, x); }
bool iends(const char *s, const char *x) { size_t a = strlen(s), b = strlen(x); return a >= b && !strcasecmp(s + a - b, x); }
char *lower(Pool *p, const char *s) {
	char *r = pool_dup(p, s);
	for (char *c = r; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
	return r;
}
static bool blank(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
char *trim(char *s) {
	while (blank(*s)) s++;
	size_t n = strlen(s);
	while (n && blank(s[n - 1])) s[--n] = 0;
	return s;
}
bool icontains(const char *s, const char *l) {
	size_t n = strlen(l);
	if (!n) return true;
	for (; *s; s++) if (tolower((uint8_t)*s) == (uint8_t)*l && !strncasecmp(s, l, n)) return true;
	return false;
}
bool parse_int(const char *s, long lo, long hi, long *out) {
	char *end;
	if (!*s || blank(*s)) return false;
	long v = strtol(s, &end, 10);
	if (*end || v < lo || v > hi) return false;
	*out = v;
	return true;
}

int utf8_next(const char *s, size_t n, uint32_t *r) {
	const uint8_t *u = (const uint8_t *)s;
	*r = 0xFFFD;
	if (!n) return 0;
	if (u[0] < 0x80) return *r = u[0], 1;
	int len = u[0] >= 0xF0 ? 4 : u[0] >= 0xE0 ? 3 : 2;
	if (u[0] < 0xC2 || u[0] > 0xF4 || (size_t)len > n) return 1;
	uint32_t v = u[0] & (0xFF >> (len + 1));
	for (int i = 1; i < len; i++) {
		if ((u[i] & 0xC0) != 0x80) return 1;
		v = v << 6 | (u[i] & 0x3F);
	}
	if ((len == 3 && v < 0x800) || (len == 4 && v < 0x10000) || v > 0x10FFFF || (v >= 0xD800 && v < 0xE000)) return 1;
	*r = v;
	return len;
}
int utf8_put(char *o, uint32_t r) {
	if (r < 0x80) return o[0] = (char)r, 1;
	if (r < 0x800) return o[0] = (char)(0xC0 | r >> 6), o[1] = (char)(0x80 | (r & 63)), 2;
	if (r < 0x10000) return o[0] = (char)(0xE0 | r >> 12), o[1] = (char)(0x80 | (r >> 6 & 63)), o[2] = (char)(0x80 | (r & 63)), 3;
	return o[0] = (char)(0xF0 | r >> 18), o[1] = (char)(0x80 | (r >> 12 & 63)), o[2] = (char)(0x80 | (r >> 6 & 63)), o[3] = (char)(0x80 | (r & 63)), 4;
}
static bool bad_rune(uint32_t r, int len) { return r == 0xFFFD && len == 1; }
bool utf8_ok(const char *s, size_t n) {
	uint32_t r;
	for (size_t i = 0; i < n;) {
		int l = utf8_next(s + i, n - i, &r);
		if (bad_rune(r, l)) return false;
		i += (size_t)l;
	}
	return true;
}
char *utf8_fix(Pool *p, const char *s, size_t n) {
	if (utf8_ok(s, n)) return pool_dupn(p, s, n);
	Buf b = {0};
	uint32_t r;
	bool was = false; // Go writes one mark for a run of bad bytes
	for (size_t i = 0; i < n;) {
		int l = utf8_next(s + i, n - i, &r);
		bool bad = bad_rune(r, l);
		if (!bad) buf_add(&b, s + i, (size_t)l);
		else if (!was) buf_str(&b, "\xEF\xBF\xBD");
		was = bad;
		i += (size_t)l;
	}
	return buf_pool(&b, p);
}
size_t utf8_len(const char *s) {
	size_t n = strlen(s), c = 0;
	uint32_t r;
	for (size_t i = 0; i < n; c++) i += (size_t)utf8_next(s + i, n - i, &r);
	return c;
}

void html_escape(Buf *b, const char *s, size_t n) {
	size_t from = 0;
	for (size_t i = 0; i < n; i++) {
		const char *e = s[i] == '&' ? "&amp;" : s[i] == '<' ? "&lt;" : s[i] == '>' ? "&gt;" : s[i] == '"' ? "&#34;" : s[i] == '\'' ? "&#39;" : NULL;
		if (!e) continue;
		buf_add(b, s + from, i - from);
		buf_str(b, e);
		from = i + 1;
	}
	buf_add(b, s + from, n - from);
}
static char *escape(Pool *p, const char *s, const char *keep, bool plus) {
	char *r = pool_alloc(p, strlen(s) * 3 + 1), *o = r;
	for (; *s; s++) {
		uint8_t c = (uint8_t)*s;
		if (isalnum(c) && c < 0x80) *o++ = (char)c;
		else if (c < 0x80 && strchr(keep, c)) *o++ = (char)c;
		else if (plus && c == ' ') *o++ = '+';
		else o += sprintf(o, "%%%02X", c);
	}
	return r;
}
char *path_escape(Pool *p, const char *s) { return escape(p, s, "$-_.+!*'(),:@&=/~;", false); }
char *link_escape(Pool *p, const char *s) { return escape(p, s, "$-_.+,:@&=/~;", false); }
char *query_escape(Pool *p, const char *s) { return escape(p, s, "-_.~", true); }
static int unhex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
bool url_unescape(char *s, bool plus, size_t *n) {
	char *o = s, *begin = s;
	for (; *s; s++) {
		if (*s == '%') {
			int a = unhex(s[1]), b = a < 0 ? -1 : unhex(s[2]);
			if (b < 0) return false;
			*o++ = (char)(a << 4 | b), s += 2;
		} else *o++ = plus && *s == '+' ? ' ' : *s;
	}
	*o = 0;
	if (n) *n = (size_t)(o - begin);
	return true;
}

static const char B64S[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char B64U[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
char *b64(Pool *p, const void *d, size_t n, bool url) {
	const uint8_t *u = d;
	const char *t = url ? B64U : B64S;
	char *r = pool_alloc(p, n * 4 / 3 + 5), *o = r;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)u[i] << 16 | (i + 1 < n ? (uint32_t)u[i + 1] << 8 : 0) | (i + 2 < n ? u[i + 2] : 0);
		*o++ = t[v >> 18], *o++ = t[v >> 12 & 63];
		if (i + 1 < n) *o++ = t[v >> 6 & 63]; else if (!url) *o++ = '=';
		if (i + 2 < n) *o++ = t[v & 63]; else if (!url) *o++ = '=';
	}
	return r;
}
bool unb64(Pool *p, const char *s, bool url, uint8_t **out, size_t *n) {
	const char *t = url ? B64U : B64S;
	size_t len = strlen(s), k = 0;
	while (!url && len && s[len - 1] == '=') len--;
	uint8_t *o = pool_alloc(p, len + 1);
	uint32_t v = 0;
	int bits = 0;
	for (size_t i = 0; i < len; i++) {
		const char *c = strchr(t, s[i]);
		if (!c || !*c) return false;
		v = v << 6 | (uint32_t)(c - t), bits += 6;
		if (bits >= 8) bits -= 8, o[k++] = (uint8_t)(v >> bits);
	}
	*out = o, *n = k;
	return len % 4 != 1;
}
void hex(char *out, const void *d, size_t n) {
	for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", ((const uint8_t *)d)[i]);
	out[2 * n] = 0;
}
bool same_secret(const void *a, size_t an, const void *b, size_t bn) {
	if (an != bn) return false;
	const volatile uint8_t *x = a, *y = b;
	uint8_t d = 0;
	for (size_t i = 0; i < an; i++) d |= x[i] ^ y[i];
	return d == 0;
}
void sha256(const void *d, size_t n, uint8_t out[32]) { mbedtls_sha256(d, n, out, 0); }
void hmac256(const void *k, size_t kn, const void *d, size_t n, uint8_t out[32]) {
	mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), k, kn, d, n, out);
}
char *random_hex(Pool *p, size_t n) {
	uint8_t b[64];
	n = MIN(n, sizeof b);
	plat_random(b, n);
	char *r = pool_alloc(p, 2 * n + 1);
	hex(r, b, n);
	return r;
}

char *path_clean(Pool *p, const char *s) {
	char *r = pool_alloc(p, strlen(s) + 2);
	size_t n = 0;
	while (*s) {
		while (*s == '/') s++;
		size_t l = strcspn(s, "/");
		if (!l) break;
		if (l == 2 && s[0] == '.' && s[1] == '.') {
			while (n && r[--n] != '/') {}
		} else if (!(l == 1 && s[0] == '.')) {
			r[n++] = '/';
			memcpy(r + n, s, l), n += l;
		}
		s += l;
	}
	if (!n) r[n++] = '/';
	r[n] = 0;
	return r;
}

// ---- JSON ----

typedef struct { Pool *p; const char *s, *end; int depth; } JP;
static void ws(JP *j) { while (j->s < j->end && strchr(" \t\r\n", *j->s) && *j->s) j->s++; }

static const char *jstring(JP *j) { // after the opening quote
	const char *from = j->s;
	while (j->s < j->end && *j->s != '"') {
		if ((uint8_t)*j->s < 0x20) return NULL;
		j->s += *j->s == '\\' ? 2 : 1;
	}
	if (j->s >= j->end) return NULL;
	char *r = pool_alloc(j->p, (size_t)(j->s - from) + 1), *o = r;
	for (const char *s = from; s < j->s;) {
		if (*s != '\\') { *o++ = *s++; continue; }
		char c = s[1];
		s += 2;
		if (c == 'u') {
			uint32_t v[2] = {0, 0};
			for (int k = 0; k < 2; k++) {
				if (j->s - s < 4) return NULL;
				for (int i = 0; i < 4; i++) {
					int h = unhex(s[i]);
					if (h < 0) return NULL;
					v[k] = v[k] << 4 | (uint32_t)h;
				}
				s += 4;
				if (k == 0 && v[0] >= 0xD800 && v[0] < 0xDC00 && j->s - s >= 6 && s[0] == '\\' && s[1] == 'u') { s += 2; continue; }
				break;
			}
			if (v[1] >= 0xDC00 && v[1] < 0xE000) v[0] = 0x10000 + ((v[0] - 0xD800) << 10) + (v[1] - 0xDC00);
			else if (v[0] >= 0xD800 && v[0] < 0xE000) v[0] = 0xFFFD;
			if (!v[0]) v[0] = 0xFFFD; // C strings cannot hold it
			o += utf8_put(o, v[0]);
		} else {
			const char *at = strchr("\"\\/bfnrt", c);
			if (!c || !at) return NULL;
			*o++ = "\"\\/\b\f\n\r\t"[at - "\"\\/bfnrt"];
		}
	}
	j->s++;
	*o = 0;
	return r;
}

static Json *jvalue(JP *j) {
	ws(j);
	if (j->s >= j->end || j->depth > 40) return NULL;
	Json *v = pool_alloc(j->p, sizeof *v);
	v->raw = j->s, v->str = "";
	char c = *j->s;
	if (c == '{' || c == '[') {
		char close = c == '{' ? '}' : ']';
		v->type = c == '{' ? J_OBJ : J_ARR;
		Json **last = &v->child;
		j->s++, j->depth++;
		ws(j);
		if (j->s < j->end && *j->s == close) j->s++;
		else for (;;) {
			const char *key = NULL;
			if (close == '}') {
				ws(j);
				if (j->s >= j->end || *j->s++ != '"' || !(key = jstring(j))) return NULL;
				ws(j);
				if (j->s >= j->end || *j->s++ != ':') return NULL;
			}
			Json *e = jvalue(j);
			if (!e) return NULL;
			e->key = key, *last = e, last = &e->next;
			ws(j);
			if (j->s >= j->end) return NULL;
			if (*j->s == ',') { j->s++; continue; }
			if (*j->s++ != close) return NULL;
			break;
		}
		j->depth--;
	} else if (c == '"') {
		j->s++, v->type = J_STR;
		if (!(v->str = jstring(j))) return NULL;
	} else {
		size_t left = (size_t)(j->end - j->s);
		if (left >= 4 && !memcmp(j->s, "true", 4)) v->type = J_BOOL, v->num = 1, j->s += 4;
		else if (left >= 5 && !memcmp(j->s, "false", 5)) v->type = J_BOOL, j->s += 5;
		else if (left >= 4 && !memcmp(j->s, "null", 4)) j->s += 4;
		else {
			char t[40];
			size_t n = 0;
			while (n < left && n < sizeof t - 1 && j->s[n] && strchr("+-.0123456789eE", j->s[n])) t[n] = j->s[n], n++;
			t[n] = 0;
			char *e;
			if (!n || (t[0] != '-' && !isdigit((uint8_t)t[0]))) return NULL;
			v->type = J_NUM, v->num = strtod(t, &e);
			if (*e) return NULL;
			j->s += n;
		}
	}
	v->rawlen = (size_t)(j->s - v->raw);
	return v;
}
Json *json_parse(Pool *p, const char *s, size_t n) {
	JP j = {p, s, s + n, 0};
	Json *v = jvalue(&j);
	ws(&j);
	return v && j.s == j.end ? v : NULL;
}
Json *json_get(const Json *o, const char *key) {
	if (!o || o->type != J_OBJ) return NULL;
	Json *hit = NULL;
	for (Json *c = o->child; c; c = c->next) if (!strcmp(c->key, key)) hit = c;
	return hit;
}
const char *json_str(const Json *o, const char *k) { Json *v = json_get(o, k); return v && v->type == J_STR ? v->str : ""; }
double json_num(const Json *o, const char *k, double or) { Json *v = json_get(o, k); return v && v->type == J_NUM ? v->num : or; }
bool json_bool(const Json *o, const char *k, bool or) { Json *v = json_get(o, k); return v && v->type == J_BOOL ? v->num != 0 : or; }

void json_quoten(Buf *b, const char *s, size_t n) {
	buf_ch(b, '"');
	uint32_t r;
	for (size_t i = 0; i < n;) {
		int l = utf8_next(s + i, n - i, &r);
		char c = s[i];
		if (bad_rune(r, l)) buf_str(b, "\\ufffd");
		else if (r == 0x2028 || r == 0x2029) buf_fmt(b, "\\u%04x", (unsigned)r);
		else if (l > 1) buf_add(b, s + i, (size_t)l);
		else if (c == '"' || c == '\\') buf_ch(b, '\\'), buf_ch(b, c);
		else if (c == '\n') buf_str(b, "\\n");
		else if (c == '\r') buf_str(b, "\\r");
		else if (c == '\t') buf_str(b, "\\t");
		else if (r < 0x20 || c == '<' || c == '>' || c == '&' || r == 0x7f) buf_fmt(b, "\\u%04x", (unsigned)r);
		else buf_ch(b, c);
		i += (size_t)l;
	}
	buf_ch(b, '"');
}
void json_quote(Buf *b, const char *s) { json_quoten(b, s, strlen(s)); }
