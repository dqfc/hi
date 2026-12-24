// Memory, text and JSON helpers shared by everything.
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define PRINTF(a, b) __attribute__((format(printf, a, b)))
#define COUNT(a) (sizeof(a) / sizeof *(a))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

// These never return NULL. Everything a visitor can make the program allocate is
// bounded, so running out means something is broken: the program then restarts.
void *xmalloc(size_t n);
void *xcalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);

// Pool is memory for one task, freed all at once. Nothing can leak out of it.
typedef struct PoolBlock PoolBlock;
typedef struct { PoolBlock *head; size_t total; } Pool;
void *pool_alloc(Pool *p, size_t n); // zeroed
char *pool_dup(Pool *p, const char *s);
char *pool_dupn(Pool *p, const char *s, size_t n);
char *pool_fmt(Pool *p, const char *f, ...) PRINTF(2, 3);
void pool_free(Pool *p);

// Buf is a growing byte buffer; p is always followed by a zero byte once used.
typedef struct { char *p; size_t n, cap; } Buf;
void buf_reserve(Buf *b, size_t extra);
void buf_add(Buf *b, const void *p, size_t n);
void buf_str(Buf *b, const char *s);
void buf_ch(Buf *b, char c);
void buf_fmt(Buf *b, const char *f, ...) PRINTF(2, 3);
void buf_vfmt(Buf *b, const char *f, va_list a);
void buf_drop(Buf *b, size_t n); // removes from the front
void buf_free(Buf *b);
char *buf_pool(Buf *b, Pool *p); // moves the text into a pool and frees b
static inline const char *buf_c(Buf *b) { return b->n ? b->p : ""; }

bool ieq(const char *a, const char *b);
bool starts(const char *s, const char *prefix);
bool istarts(const char *s, const char *prefix);
bool ends(const char *s, const char *suffix);
bool iends(const char *s, const char *suffix);
char *lower(Pool *p, const char *s);
char *trim(char *s); // in place
bool icontains(const char *s, const char *lowered);
bool parse_int(const char *s, long lo, long hi, long *out); // the whole text

// UTF-8
int utf8_next(const char *s, size_t n, uint32_t *rune); // bytes used; 0xFFFD for bad ones
bool utf8_ok(const char *s, size_t n);
char *utf8_fix(Pool *p, const char *s, size_t n); // bad bytes become U+FFFD
size_t utf8_len(const char *s);
int utf8_put(char *out, uint32_t rune);

void html_escape(Buf *b, const char *s, size_t n); // as Go's html.EscapeString
char *path_escape(Pool *p, const char *s);         // keeps /
char *link_escape(Pool *p, const char *s);         // as Go's url.URL
char *query_escape(Pool *p, const char *s);
bool url_unescape(char *s, bool plus, size_t *n);  // in place, false if malformed
char *b64(Pool *p, const void *d, size_t n, bool url);
bool unb64(Pool *p, const char *s, bool url, uint8_t **out, size_t *n);
void hex(char *out, const void *d, size_t n);
bool same_secret(const void *a, size_t an, const void *b, size_t bn); // in constant time
void sha256(const void *d, size_t n, uint8_t out[32]);
void hmac256(const void *k, size_t kn, const void *d, size_t n, uint8_t out[32]);
char *random_hex(Pool *p, size_t bytes);

char *path_clean(Pool *p, const char *s); // as Go's path.Clean("/"+s)

// JSON. Values point into the pool given to json_parse.
typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;
typedef struct Json Json;
struct Json {
	JType type;
	const char *key, *str;
	double num; // and bools
	Json *child, *next;
	const char *raw; size_t rawlen; // the text it was read from
};
Json *json_parse(Pool *p, const char *s, size_t n); // NULL if malformed
Json *json_get(const Json *o, const char *key);
const char *json_str(const Json *o, const char *key); // "" if missing
double json_num(const Json *o, const char *key, double or);
bool json_bool(const Json *o, const char *key, bool or);
void json_quote(Buf *b, const char *s);
void json_quoten(Buf *b, const char *s, size_t n);
