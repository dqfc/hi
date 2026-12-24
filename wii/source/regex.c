// Regular expressions for .htaccess: a second copy of QuickJS's, with a time limit
// of its own and without the need for a JavaScript context.
#define lre_compile hre_compile
#define lre_exec hre_exec
#define lre_check_bytecode hre_check_bytecode
#define lre_get_alloc_count hre_get_alloc_count
#define lre_get_capture_count hre_get_capture_count
#define lre_get_flags hre_get_flags
#define lre_get_groupnames hre_get_groupnames
#define lre_parse_escape hre_parse_escape
#define lre_check_stack_overflow hre_check_stack_overflow
#define lre_check_timeout hre_check_timeout
#define lre_realloc hre_realloc
#define lre_id_continue_table_ascii hre_id_continue_table_ascii
#define lre_id_start_table_ascii hre_id_start_table_ascii
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "libregexp.c"
#pragma GCC diagnostic pop
#undef countof

#include "hosting.h"

typedef struct { uint64_t until; size_t used; } Limits;
enum { MATCH_MS = 250, MATCH_BYTES = 2 << 20 };
bool lre_check_stack_overflow(void *o, size_t n) { (void)o, (void)n; return false; } // re_new limits the depth
int lre_check_timeout(void *o) { return o && plat_ms() > ((Limits *)o)->until; }
void *lre_realloc(void *o, void *ptr, size_t size) {
	(void)o;
	if (!size) return free(ptr), NULL;
	return size > MATCH_BYTES ? NULL : realloc(ptr, size);
}

struct Regex { int groups; uint8_t code[] __attribute__((aligned(8))); };

Regex *re_new(Pool *p, const char *s, bool nocase, const char **why) {
	if (strlen(s) > 4000) return *why = "the pattern is too long", NULL;
	int depth = 0, deepest = 0, flags = 0;
	if (starts(s, "(?i)")) s += 4, nocase = true;
	Buf b = {0};
	bool set = false;
	for (const char *c = s; *c; c++) {
		if (*c == '\\' && c[1]) {
			c++;
			// Perl's names for the start and the end
			if (!set && *c == 'A') buf_ch(&b, '^');
			else if (!set && *c == 'z') buf_ch(&b, '$');
			else if (!set && *c == 'Z') buf_str(&b, "(?=\\n?$)");
			else buf_ch(&b, '\\'), buf_ch(&b, *c);
			continue;
		}
		if (*c == '[' && set && c[1] == ':') { // [[:alpha:]]
			static const char *const N[][2] = {{"alpha", "a-zA-Z"}, {"digit", "0-9"}, {"alnum", "a-zA-Z0-9"}, {"upper", "A-Z"}, {"lower", "a-z"},
				{"space", "\\s"}, {"xdigit", "0-9A-Fa-f"}, {"word", "\\w"}, {"punct", "!-\\/:-@\\[-`{-~"}, {"blank", " \\t"}};
			const char *end = strstr(c, ":]");
			size_t i = 0;
			for (; end && i < COUNT(N); i++) if ((size_t)(end - c - 2) == strlen(N[i][0]) && !strncmp(c + 2, N[i][0], strlen(N[i][0]))) break;
			if (end && i < COUNT(N)) { buf_str(&b, N[i][1]); c = end + 1; continue; }
		}
		if (*c == '[') set = true;
		if (*c == ']') set = false;
		if (*c == '(' && !set) deepest = MAX(deepest, ++depth);
		if (*c == ')' && !set) depth--;
		buf_ch(&b, *c);
	}
	if (deepest > 60) { buf_free(&b); return *why = "the pattern has too many parentheses inside each other", NULL; }
	char err[100] = "";
	int len;
	if (nocase) flags |= LRE_FLAG_IGNORECASE;
	uint8_t *code = lre_compile(&len, err, sizeof err, buf_c(&b), b.n, flags, NULL);
	buf_free(&b);
	if (!code) return *why = pool_fmt(p, "the pattern %s is wrong: %s", s, err), NULL;
	Regex *r = pool_alloc(p, sizeof *r + (size_t)len);
	memcpy(r->code, code, (size_t)len);
	r->groups = lre_get_capture_count(code);
	free(code);
	return r;
}

int re_match(Pool *p, const Regex *r, const char *s, char ***out, int *count) {
	size_t n = strlen(s);
	bool wide = false;
	for (size_t i = 0; i < n; i++) wide |= (uint8_t)s[i] >= 0x80;
	const uint8_t *text = (const uint8_t *)s;
	uint32_t *at = NULL; // byte offsets of the UTF-16 units
	int units = (int)n;
	if (wide) {
		uint16_t *w = pool_alloc(p, 2 * n + 2);
		at = pool_alloc(p, sizeof *at * (n + 2));
		units = 0;
		for (size_t i = 0; i < n;) {
			uint32_t c;
			int l = utf8_next(s + i, n - i, &c);
			at[units] = (uint32_t)i;
			if (c >= 0x10000) w[units++] = (uint16_t)(0xD800 + ((c - 0x10000) >> 10)), at[units] = (uint32_t)i, c = 0xDC00 + (c & 0x3FF);
			w[units++] = (uint16_t)c;
			i += (size_t)l;
		}
		at[units] = (uint32_t)n;
		text = (const uint8_t *)w;
	}
	uint8_t **cap = pool_alloc(p, sizeof *cap * (size_t)MAX(lre_get_alloc_count(r->code), 2 * r->groups + 2));
	Limits lim = {plat_ms() + MATCH_MS, 0};
	int hit = lre_exec(cap, r->code, text, 0, units, wide, &lim);
	if (hit < 0) return -1;
	if (hit == 1 && out) {
		char **g = pool_alloc(p, sizeof *g * (size_t)r->groups);
		for (int i = 0; i < r->groups; i++) {
			g[i] = "";
			if (!cap[2 * i] || !cap[2 * i + 1]) continue;
			size_t a = (size_t)(cap[2 * i] - text) >> wide, z = (size_t)(cap[2 * i + 1] - text) >> wide;
			if (wide) a = at[a], z = at[z];
			if (z > a) g[i] = pool_dupn(p, s + a, z - a);
		}
		*out = g, *count = r->groups;
	}
	return hit;
}
