// Answers the requests of one folder: files.go, pages.go and log.go of hi-host.
#include "hosting.h"
#include "log.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static const char *const MIME[][2] = {
	{".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"}, {".css", "text/css; charset=utf-8"},
	{".js", "text/javascript; charset=utf-8"}, {".mjs", "text/javascript; charset=utf-8"}, {".json", "application/json"},
	{".txt", "text/plain; charset=utf-8"}, {".xml", "text/xml; charset=utf-8"}, {".svg", "image/svg+xml"}, {".png", "image/png"},
	{".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".gif", "image/gif"}, {".webp", "image/webp"}, {".avif", "image/avif"},
	{".ico", "image/x-icon"}, {".wasm", "application/wasm"}, {".woff", "font/woff"}, {".woff2", "font/woff2"}, {".pdf", "application/pdf"},
	{".mp3", "audio/mpeg"}, {".mp4", "video/mp4"}, {".webm", "video/webm"},
	// Linux and Windows know these from elsewhere.
	{".xhtml", "application/xhtml+xml"}, {".md", "text/markdown; charset=utf-8"}, {".csv", "text/csv; charset=utf-8"}, {".rtf", "application/rtf"},
	{".ics", "text/calendar; charset=utf-8"}, {".vtt", "text/vtt; charset=utf-8"}, {".rss", "application/rss+xml"}, {".atom", "application/atom+xml"},
	{".webmanifest", "application/manifest+json"}, {".map", "application/json"}, {".bmp", "image/bmp"}, {".tif", "image/tiff"}, {".tiff", "image/tiff"},
	{".apng", "image/apng"}, {".ttf", "font/ttf"}, {".otf", "font/otf"}, {".eot", "application/vnd.ms-fontobject"}, {".wav", "audio/x-wav"},
	{".ogg", "audio/ogg"}, {".oga", "audio/ogg"}, {".opus", "audio/ogg"}, {".flac", "audio/flac"}, {".m4a", "audio/mp4"}, {".aac", "audio/aac"},
	{".mid", "audio/midi"}, {".midi", "audio/midi"}, {".weba", "audio/webm"}, {".ogv", "video/ogg"}, {".mov", "video/quicktime"}, {".avi", "video/x-msvideo"},
	{".mkv", "video/x-matroska"}, {".mpg", "video/mpeg"}, {".mpeg", "video/mpeg"}, {".m4v", "video/x-m4v"}, {".zip", "application/zip"},
	{".gz", "application/gzip"}, {".tgz", "application/gzip"}, {".bz2", "application/x-bzip2"}, {".xz", "application/x-xz"}, {".7z", "application/x-7z-compressed"},
	{".rar", "application/vnd.rar"}, {".tar", "application/x-tar"}, {".swf", "application/vnd.adobe.flash.movie"}, {".epub", "application/epub+zip"},
	{".doc", "application/msword"}, {".xls", "application/vnd.ms-excel"}, {".ppt", "application/vnd.ms-powerpoint"},
	{".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"}, {".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
	{".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"}, {".jar", "application/java-archive"}, {".apk", "application/vnd.android.package-archive"},
	{".exe", "application/octet-stream"}, {".dol", "application/octet-stream"}, {".bin", "application/octet-stream"}, {".iso", "application/octet-stream"},
};
const char *mime_type(const char *e) {
	for (size_t i = 0; i < COUNT(MIME); i++) if (!strcmp(MIME[i][0], e)) return MIME[i][1];
	return NULL;
}
// sniff guesses the type of a file without a known ending, as browsers do.
static const char *sniff(const uint8_t *d, size_t n) {
	size_t w = 0;
	while (w < n && strchr("\t\n\f\r ", d[w]) && d[w]) w++;
	static const char *const TAG[] = {"<!DOCTYPE HTML", "<HTML", "<HEAD", "<SCRIPT", "<IFRAME", "<H1", "<DIV", "<FONT", "<TABLE", "<A", "<STYLE", "<TITLE", "<B", "<BODY", "<BR", "<P", "<!--"};
	for (size_t i = 0; i < COUNT(TAG); i++) {
		size_t l = strlen(TAG[i]);
		if (n - w > l && !strncasecmp((const char *)d + w, TAG[i], l) && (d[w + l] == ' ' || d[w + l] == '>')) return "text/html; charset=utf-8";
	}
	if (n - w >= 5 && !memcmp(d + w, "<?xml", 5)) return "text/xml; charset=utf-8";
	static const struct { const char *sig; size_t n; const char *type; } S[] = {{"%PDF-", 5, "application/pdf"}, {"%!PS-Adobe-", 11, "application/postscript"},
		{"\xFE\xFF", 2, "text/plain; charset=utf-16be"}, {"\xFF\xFE", 2, "text/plain; charset=utf-16le"}, {"\xEF\xBB\xBF", 3, "text/plain; charset=utf-8"},
		{"\0\0\1\0", 4, "image/x-icon"}, {"BM", 2, "image/bmp"}, {"GIF87a", 6, "image/gif"}, {"GIF89a", 6, "image/gif"}, {"\x89PNG\r\n\x1A\n", 8, "image/png"},
		{"\xFF\xD8\xFF", 3, "image/jpeg"}, {"OggS\0", 5, "application/ogg"}, {"ID3", 3, "audio/mpeg"}, {"\x1A\x45\xDF\xA3", 4, "video/webm"},
		{"\0\1\0\0", 4, "font/ttf"}, {"OTTO", 4, "font/otf"}, {"wOFF", 4, "font/woff"}, {"wOF2", 4, "font/woff2"}, {"\x1F\x8B\x08", 3, "application/x-gzip"},
		{"PK\3\4", 4, "application/zip"}, {"Rar!\x1A\7", 6, "application/x-rar-compressed"}, {"\0asm", 4, "application/wasm"}};
	for (size_t i = 0; i < COUNT(S); i++) if (n >= S[i].n && !memcmp(d, S[i].sig, S[i].n)) return S[i].type;
	if (n >= 12 && !memcmp(d, "RIFF", 4)) {
		if (!memcmp(d + 8, "WEBPVP", MIN(n - 8, 6))) return "image/webp";
		if (!memcmp(d + 8, "WAVE", 4)) return "audio/wave";
		if (!memcmp(d + 8, "AVI ", 4)) return "video/avi";
	}
	if (n >= 12 && !memcmp(d + 4, "ftyp", 4)) return "video/mp4";
	for (; w < n; w++) if (d[w] <= 8 || d[w] == 0x0B || (d[w] >= 0x0E && d[w] <= 0x1A) || (d[w] >= 0x1C && d[w] <= 0x1F)) return "application/octet-stream";
	return "text/plain; charset=utf-8";
}

// ---- the visitor ----

const char *host_of(const Request *r, Pool *p) {
	const char *h = r->host, *c = strrchr(h, ':');
	if (*h == '[') {
		const char *e = strchr(h, ']');
		return pool_dupn(p, h + 1, e ? (size_t)(e - h - 1) : strlen(h + 1));
	}
	return c && strchr(h, ':') == c ? pool_dupn(p, h, (size_t)(c - h)) : h;
}
#ifdef HI_TEST
bool test_hosts; // names in the address count as hi domains, as they do for hi-host
#endif
bool from_hi(const Request *r, Pool *p) {
#ifdef HI_TEST
	const char *h = host_of(r, p);
	if (test_hosts && *h && !ieq(h, "localhost") && h[strspn(h, "0123456789.")] && !strchr(h, ':')) return true;
#endif
	(void)p;
	return r->tunnel;
}
uint32_t client_ip(const Request *r, Pool *p) { return from_hi(r, p) || *rq_get(r, "X-Forwarded-For") ? 0 : r->ip; }
static char *ip_text(Pool *p, uint32_t ip) { return ip ? pool_fmt(p, "%u.%u.%u.%u", (unsigned)(ip >> 24), (unsigned)(ip >> 16 & 255), (unsigned)(ip >> 8 & 255), (unsigned)(ip & 255)) : ""; }
const char *client_text(const Request *r, Pool *p) { return ip_text(p, client_ip(r, p)); }

char *quote(Pool *p, const char *s) { // as Go's strconv.Quote
	if (!*s) return "\"-\"";
	Buf b = {0};
	size_t n = strlen(s), most = MIN(n, 500);
	buf_ch(&b, '"');
	for (size_t i = 0; i < most;) {
		uint32_t r;
		int l = utf8_next(s + i, most - i, &r);
		if (r == '"' || r == '\\') buf_ch(&b, '\\'), buf_ch(&b, (char)r);
		else if (r == '\n') buf_str(&b, "\\n");
		else if (r == '\r') buf_str(&b, "\\r");
		else if (r == '\t') buf_str(&b, "\\t");
		else if (r < 32 || r == 127 || (r == 0xFFFD && l == 1)) buf_fmt(&b, "\\x%02x", (uint8_t)s[i]);
		else if ((r >= 0x80 && r < 0xA1) || r == 0xAD || (r >= 0x2000 && r <= 0x200F) || (r >= 0x2028 && r <= 0x202F) || (r >= 0x205F && r <= 0x206F) || r == 0xFEFF || (r >= 0xE000 && r < 0xF900)) buf_fmt(&b, "\\u%04x", (unsigned)r);
		else buf_add(&b, s + i, (size_t)l);
		i += (size_t)l;
	}
	if (n > most) buf_str(&b, "...");
	buf_ch(&b, '"');
	return buf_pool(&b, p);
}
char *clean_text(Pool *p, const char *s) {
	char *r = utf8_fix(p, s, strlen(s));
	Buf b = {0};
	for (size_t n = strlen(r), i = 0; i < n;) {
		uint32_t c;
		int l = utf8_next(r + i, n - i, &c);
		if (b.n + (size_t)l > 2000) { buf_str(&b, "..."); break; }
		if (c == '\n' || c == '\t') buf_ch(&b, ' ');
		else if (c < 32 || (c >= 127 && c < 0xA0) || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069) || (c >= 0x200B && c <= 0x200F)) buf_str(&b, "\xEF\xBF\xBD");
		else buf_add(&b, r + i, (size_t)l);
		i += (size_t)l;
	}
	return buf_pool(&b, p);
}

// log_request writes nginx's "combined" format, with the port in front, and the
// domain, the time taken and the reason of an error behind.
void log_request(Request *r, Response *s, int port) {
	Pool *p = &r->pool;
	const char *who = client_text(r, p), *f = rq_get(r, "X-Forwarded-For");
	if (*f) {
		char *one = pool_dupn(p, f, strcspn(f, ","));
		int a[4], n = 0;
		one = trim(one);
		if (sscanf(one, "%3d.%3d.%3d.%3d%n", &a[0], &a[1], &a[2], &a[3], &n) == 4 && !one[n]) who = one;
	}
	if (!*who) who = from_hi(r, p) ? "hi-visitor" : ip_text(p, r->ip);
	char *user = "-";
	if (s->user && *s->user) {
		user = quote(p, s->user);
		user = pool_dupn(p, user + 1, strlen(user) - 2);
		for (char *c = user; *c; c++) if (*c == ' ') *c = '_';
	}
	struct tm t;
	char when[40];
	local_time(r->when, &t);
	strftime(when, sizeof when, "%d/%b/%Y:%H:%M:%S", &t);
	int z = abs(zone_minutes);
	Buf b = {0};
	buf_fmt(&b, ":%d %s - %s [%s %c%02d%02d] %s %d %lld %s %s host=%s %llums", port, who, user, when, zone_minutes < 0 ? '-' : '+', z / 60, z % 60,
		quote(p, pool_fmt(p, "%s %s %s", r->method, r->target, r->proto)), s->status, (long long)s->sent, quote(p, rq_get(r, "Referer")),
		quote(p, rq_get(r, "User-Agent")), quote(p, r->host), (unsigned long long)(plat_ms() - r->start));
	if (s->status >= 400 && s->reason) buf_str(&b, " error: "), buf_str(&b, s->reason);
	char brief[96];
	const char *path = clean_text(p, r->path);
	snprintf(brief, sizeof brief, "%02d:%02d:%02d %3d %s %s%s", t.tm_hour, t.tm_min, t.tm_sec, s->status, r->method, r->tunnel ? host_of(r, p) : who, path);
	log_access(buf_c(&b), brief);
	buf_free(&b);
}

// ---- files ----

static bool hidden(const char *n) { return *n == '.' && strcmp(n, ".") && strcmp(n, ".well-known"); }
bool bad_name(const char *n) { return fold_names && strcmp(n, ".") && (strpbrk(n, "\\/:*?\"<>|") || ends(n, ".") || ends(n, " ")); }
bool is_program(const char *name) {
	Pool p = {0};
	char *n = lower(&p, name);
	bool yes = strstr(n, ".php") || strstr(n, SCRIPT_EXT) || ends(n, ".phtml") || ends(n, ".phar");
	pool_free(&p);
	return yes;
}

int site_open(Ctx *c, const char *name, File **f, FsInfo *st) {
	Pool *p = c->p;
	*f = NULL;
	char *full = *name && strcmp(name, ".") ? pool_fmt(p, "%s/%s", c->site->dir, name) : c->site->dir;
#define NO(status, ...) return c->rs->reason = pool_fmt(p, "%s: %s", pool_fmt(p, __VA_ARGS__), quote(p, full)), status
	if (fs_private(full)) NO(404, "the settings of the Wii are not served");
	char *parent = c->site->dir;
	for (char *part = pool_dup(p, name), *next; part && *part; part = next) {
		if ((next = strchr(part, '/'))) *next++ = 0;
		if (hidden(part)) NO(404, "names that start with a dot are not served");
		bool alias = fold_names && fs_alias(part);
		if (bad_name(part) || (fold_names && (alias || strchr(part, '~')) && !fs_lists(parent, part, alias))) NO(404, "this is not the real name of a file");
		parent = pool_fmt(p, "%s/%s", parent, part);
	}
	if (!fs_stat(full, st)) {
		if (errno == ENOENT) NO(404, "there is no such file");
		if (errno == EACCES) NO(403, "hi-host may not read this file");
		NO(404, "cannot be opened (%s)", strerror(errno));
	}
	if (st->dir) return 0;
	if (!st->regular) NO(404, "not an ordinary file");
	if ((*f = fs_open(full, FS_READ))) return 0;
	if (errno == EBUSY) NO(503, "the file is being written at this moment");
	if (errno == EACCES) NO(403, "hi-host may not read this file");
	NO(404, "cannot be opened (%s)", strerror(errno));
#undef NO
}

// ---- answers ----

static void add_headers(Ctx *c) {
	Response *s = c->rs;
	for (int i = 0; c->section && i < c->section->nheaders; i++) {
		HeaderOp *o = &c->section->headers[i];
		if (s->status >= 400 && !o->always) continue;
		if (ieq(o->name, "content-length") || ieq(o->name, "transfer-encoding") || ieq(o->name, "connection")) continue; // a wrong one would break the answer
		if (!*o->name || o->name[strcspn(o->name, " :\t\r\n")]) continue;
		char *old = NULL;
		bool merged = false;
		for (Header *h = s->headers; h; h = h->next) if (ieq(h->name, o->name)) {
			old = old ? pool_fmt(c->p, "%s, %s", old, h->value) : (char *)h->value;
		}
		if (!strcmp(o->op, "set")) rs_set(c->rq, s, o->name, o->value);
		else if (!strcmp(o->op, "setifempty")) { if (!old) rs_set(c->rq, s, o->name, o->value); }
		else if (!strcmp(o->op, "add")) rs_add(c->rq, s, o->name, o->value);
		else if (!strcmp(o->op, "unset")) rs_del(s, o->name);
		else {
			if (!strcmp(o->op, "merge") && old) for (char *part = pool_dup(c->p, old), *next; part; part = next) {
				if ((next = strstr(part, ", "))) *next = 0, next += 2;
				merged |= !strcmp(part, o->value);
			}
			if (!merged) rs_set(c->rq, s, o->name, old && *old ? pool_fmt(c->p, "%s, %s", old, o->value) : o->value);
		}
	}
}
void reply(Ctx *c, int status) {
	Response *s = c->rs;
	s->status = status;
	add_headers(c);
	if (status < 300 || status == 304) return;
	rs_del(s, "Content-Encoding");
	rs_del(s, "Content-Length");
	buf_free(&s->body);
	if (s->file) fs_close(s->file), s->file = NULL;
	if (c->page && *c->page && status >= 400) {
		rs_set(c->rq, s, "Content-Type", c->page_type);
		buf_str(&s->body, c->page);
		return;
	}
	rs_set(c->rq, s, "Content-Type", "text/html; charset=utf-8");
	char t[80];
	snprintf(t, sizeof t, "%d %s", status, status == 405 ? "Not Allowed" : status_text(status));
	buf_fmt(&s->body, "<html>\r\n<head><title>%s</title></head>\r\n<body>\r\n<center><h1>%s</h1></center>\r\n<hr><center>hi-host</center>\r\n</body>\r\n</html>\r\n", t, t);
}

static char *base_name(const char *path) { char *s = strrchr(path, '/'); return s ? s + 1 : (char *)path; }
static const char *inner(const char *path) { // without slashes around it
	return path + strspn(path, "/");
}
static char *inner_dup(Pool *p, const char *path) {
	char *s = pool_dup(p, inner(path));
	for (size_t n = strlen(s); n && s[n - 1] == '/';) s[--n] = 0;
	return s;
}

// error_file reads the page for an error, if the visitor may see it.
static void error_file(Ctx *c, const char *doc) {
	Pool *p = c->p;
	doc = clean_path(p, pool_dupn(p, doc, strcspn(doc, "?")));
	Settings *t;
	if (settings_for(c, doc, false, &t)) return;
	const char *name = base_name(doc);
	Access a = access_check(c, settings_file(c, t, name));
	File *f;
	FsInfo st;
	if (a.status || is_program(name) || site_open(c, inner_dup(p, doc), &f, &st) || !f) return;
	size_t n = (size_t)MIN(st.size, 256 << 10), at = 0;
	char *text = pool_alloc(p, n + 1);
	for (int got; at < n && (got = fs_read(f, text + at, (int)MIN(n - at, 32768))) > 0;) at += (size_t)got;
	fs_close(f);
	c->page = text;
	c->page_type = mime_type(file_ext(p, name));
	if (!c->page_type) c->page_type = "text/html; charset=utf-8";
}

void fail(Ctx *c, int status, const char *why) {
	Pool *p = c->p;
	if (why && *why) c->rs->reason = why;
	why = c->rs->reason;
	const Section *s = c->section;
	if (status == 401) {
		Buf b = {0};
		buf_str(&b, "Basic realm=\"");
		for (const char *r = s && s->auth_name ? s->auth_name : "hi-host"; *r; r++) {
			if (*r == '\\' || *r == '"') buf_ch(&b, '\\');
			buf_ch(&b, *r);
		}
		buf_str(&b, "\", charset=\"UTF-8\"");
		rs_set(c->rq, c->rs, "WWW-Authenticate", buf_pool(&b, p));
	}
	const char *doc = s && !c->unruly ? kv(s->error_docs, pool_fmt(p, "%d", status)) : NULL;
	if (!doc || !*doc || ieq(doc, "default")) {
	} else if (absolute(doc, NULL)) {
		if (status != 401) rs_set(c->rq, c->rs, "Location", doc), status = 302;
	} else if (*doc == '/') error_file(c, doc);
	else c->page = doc, c->page_type = "text/html; charset=utf-8";
	c->rs->reason = why;
	reply(c, status);
}

static void go_to(Ctx *c, int status, const char *location) {
	c->rs->reason = NULL;
	if (status >= 400) { fail(c, status, "a rule in .htaccess"); return; }
	rs_set(c->rq, c->rs, "Location", location);
	reply(c, status);
}

// ---- lists of folders ----

static int by_name(const void *a, const void *b) {
	const FsEntry *x = a, *y = b;
	return x->info.dir != y->info.dir ? y->info.dir - x->info.dir : strcmp(x->name, y->name);
}
static bool folder(Ctx *c, Settings *t) {
	Pool *p = c->p;
	FsEntry *e;
	char *in = inner_dup(p, c->path), *dir = *in ? pool_fmt(p, "%s/%s", c->site->dir, in) : c->site->dir;
	int all = fs_list(p, dir, &e), n = 0;
	if (all < 0) { fail(c, 403, strerror(errno)); return false; }
	for (int i = 0; i < all; i++) {
		if (hidden(e[i].name) || (!e[i].info.dir && !e[i].info.regular) || fs_private(pool_fmt(p, "%s/%s", dir, e[i].name))) continue;
		bool skip = false;
		for (int k = 0; !skip && k < t->s.nignore; k++) skip = glob_match(t->s.ignore[k], e[i].name);
		if (!skip && !e[i].info.dir && t->nfiles) skip = access_check(c, settings_file(c, t, e[i].name)).status != 0;
		if (!skip) e[n++] = e[i];
	}
	qsort(e, (size_t)n, sizeof *e, by_name);
	Buf *b = &c->rs->body;
	for (int i = 0; i < 2; i++) {
		buf_str(b, i ? "</title></head>\r\n<body>\r\n<h1>Index of " : "<html>\r\n<head><title>Index of ");
		html_escape(b, c->path, strlen(c->path));
	}
	buf_str(b, "</h1><hr><pre>");
	if (strcmp(c->path, "/")) buf_str(b, "<a href=\"../\">../</a>\r\n");
	for (int i = 0; i < n; i++) {
		enum { WIDTH = 50 };
		char *name = e[i].info.dir ? pool_fmt(p, "%s/", e[i].name) : e[i].name, size[24] = "-", when[24];
		char *link = link_escape(p, name);
		if (strchr(strtok(pool_dup(p, link), "/"), ':')) link = pool_fmt(p, "./%s", link); // not a scheme
		size_t len = utf8_len(name);
		if (len > WIDTH) {
			size_t at = 0;
			uint32_t r;
			for (int k = 0; k < WIDTH - 3; k++) at += (size_t)utf8_next(name + at, strlen(name + at), &r);
			name = pool_fmt(p, "%.*s..>", (int)at, name), len = WIDTH;
		}
		if (!e[i].info.dir) snprintf(size, sizeof size, "%lld", (long long)e[i].info.size);
		struct tm m;
		gmtime_r(&e[i].info.mtime, &m);
		strftime(when, sizeof when, "%d-%b-%Y %H:%M", &m);
		buf_str(b, "<a href=\"");
		html_escape(b, link, strlen(link));
		buf_str(b, "\">");
		html_escape(b, name, strlen(name));
		buf_fmt(b, "</a>%*s %s %19s\r\n", (int)(WIDTH - len), "", when, size);
	}
	buf_str(b, "</pre><hr></body>\r\n</html>\r\n");
	return true;
}

// ---- sending a file ----

// range reads one part of a file, as in bytes=0-99. It returns 1, 0 to send all of
// it, or -1 if the part does not exist.
static int range(const char *s, int64_t size, int64_t *off, int64_t *len) {
	if (!*s) return 0;
	if (!starts(s, "bytes=")) return -1;
	s += 6;
	if (strchr(s, ',')) return 0; // several parts: all of it is a valid answer, too
	while (*s == ' ' || *s == '\t') s++;
	if (!*s) return 0;
	char *e;
	if (*s == '-') {
		if (!isdigit((uint8_t)s[1])) return -1;
		int64_t n = strtoll(s + 1, &e, 10);
		if (e[strspn(e, " \t")] || n < 0) return -1;
		n = MIN(n, size);
		if (!n) return size ? -1 : 0;
		*off = size - n, *len = n;
		return 1;
	}
	if (!isdigit((uint8_t)*s)) return -1;
	int64_t a = strtoll(s, &e, 10), z = size - 1;
	e += strspn(e, " \t");
	if (*e++ != '-') return -1;
	e += strspn(e, " \t");
	if (isdigit((uint8_t)*e)) {
		z = strtoll(e, &e, 10);
		if (z < a) return -1;
	}
	if (e[strspn(e, " \t")]) return -1;
	if (a >= size) return size ? -1 : 0;
	z = MIN(z, size - 1);
	*off = a, *len = z - a + 1;
	return 1;
}

static void send_file(Ctx *c, const char *name, FsInfo *st, File *file, const char *force) {
	Pool *p = c->p;
	Request *r = c->rq;
	Response *s = c->rs;
	const Section *f = c->section;
	s->reason = NULL;
	s->file = file;
	char *e = file_ext(p, name);
	const char *enc = kv(f->encodings, e);
	if (enc && *enc) {
		rs_set(r, s, "Content-Encoding", enc);
		char *stem = lower(p, name);
		stem[strlen(stem) - strlen(e)] = 0;
		e = file_ext(p, stem);
	}
	const char *typ = kv(f->types, e);
	bool own = typ;
	if (!own && !(typ = mime_type(e))) typ = "";
	char *kind = pool_dupn(p, typ, strcspn(typ, ";"));
	const char *cs = kv(f->charsets, e);
	if (cs && *cs && *kind) typ = pool_fmt(p, "%s; charset=%s", kind, cs);
	else if ((cs = f->default_charset) && (!strcmp(kind, "text/html") || !strcmp(kind, "text/plain")) && !(own && strchr(typ, ';') && strchr(typ, ';')[1]))
		typ = *cs ? pool_fmt(p, "%s; charset=%s", kind, cs) : kind;
	if (f->force_type && *f->force_type) typ = f->force_type;
	if (force) typ = force;
	if (!*typ && enc && *enc) typ = "application/octet-stream";
	const char *known = typ;
	if (!*typ) {
		uint8_t head[512];
		int n = fs_read(file, head, sizeof head);
		typ = sniff(head, n > 0 ? (size_t)n : 0);
		fs_seek(file, 0);
	}
	rs_set(r, s, "Content-Type", typ);
	if (f->expires_on == 1) {
		char *k = trim(lower(p, pool_dupn(p, known, strcspn(known, ";"))));
		const Expiry *x = f->expires_default;
		for (const ExpiryKV *l = f->expires_by; l; l = l->next) if (!strcmp(l->k, k)) { x = &l->v; break; }
		if (x) {
			time_t now = plat_time(), until = (time_t)((x->modified ? st->mtime : now) + x->after);
			char d[40];
			http_date(d, until);
			rs_set(r, s, "Expires", d);
			rs_set(r, s, "Cache-Control", pool_fmt(p, "max-age=%lld", (long long)MAX(0, until - now)));
		}
	}
	char modified[40];
	http_date(modified, st->mtime);
	if (st->mtime > 0) rs_set(r, s, "Last-Modified", modified);
	// Files have no ETag, so only the dates can match.
	const char *q = rq_get(r, "If-Match");
	time_t t = -1;
	bool not_met = *q ? strcmp(trim(pool_dup(p, q)), "*") != 0 : (t = http_parse_date(rq_get(r, "If-Unmodified-Since"))) >= 0 && st->mtime > t;
	if (not_met) { reply(c, 412); return; }
	q = rq_get(r, "If-None-Match");
	bool same = *q ? !strcmp(trim(pool_dup(p, q)), "*") : (t = http_parse_date(rq_get(r, "If-Modified-Since"))) >= 0 && st->mtime > 0 && st->mtime <= t;
	if (same) {
		rs_del(s, "Content-Type"), rs_del(s, "Content-Encoding");
		reply(c, 304);
		return;
	}
	s->off = 0, s->len = st->size;
	q = rq_get(r, "Range");
	if (*rq_get(r, "If-Range") && http_parse_date(rq_get(r, "If-Range")) != st->mtime) q = "";
	int part = range(q, st->size, &s->off, &s->len);
	if (part < 0) {
		rs_del(s, "Last-Modified"), rs_del(s, "Cache-Control");
		rs_set(r, s, "Content-Range", pool_fmt(p, "bytes */%lld", (long long)st->size));
		s->reason = "the file has no such part";
		reply(c, 416);
		return;
	}
	if (part && s->off && !fs_seek(file, s->off)) { reply(c, 500); return; }
	rs_set(r, s, "Accept-Ranges", "bytes");
	if (part) rs_set(r, s, "Content-Range", pool_fmt(p, "bytes %lld-%lld/%lld", (long long)s->off, (long long)(s->off + s->len - 1), (long long)st->size));
	reply(c, part ? 206 : 200);
}

// ---- the whole request ----

static const char *index_of(Ctx *c, bool scripts) {
	static char *const PAGES[] = {"index" SCRIPT_EXT, "index.html"};
	const Section *f = c->section;
	char *const *names = f->has_index ? f->index : scripts ? PAGES : PAGES + 1;
	int n = f->has_index ? f->nindex : scripts ? 2 : 1;
	for (int i = 0; i < n; i++) {
		char *next = clean_path(c->p, *names[i] == '/' ? names[i] : pool_fmt(c->p, "%s%s", c->path, names[i]));
		File *file;
		FsInfo st;
		if (site_open(c, inner_dup(c->p, next), &file, &st) || !file) continue;
		fs_close(file);
		if (!ends(next, "/")) return next;
	}
	return NULL;
}

static void serve(Ctx *c) {
	Request *r = c->rq;
	Response *s = c->rs;
	Pool *p = c->p;
	bool scripts = c->site->scripts, post = !strcmp(r->method, "POST");
	if (strcmp(r->method, "GET") && strcmp(r->method, "HEAD") && !(post && scripts)) {
		rs_set(r, s, "Allow", "GET, HEAD");
		s->reason = pool_fmt(p, "only files are served, so %s is not possible", quote(p, r->method));
		reply(c, 405);
		return;
	}
	if (scripts && !strcmp(r->method, "GET") && !strcmp(r->path, SIGN_IN_PATH)) { finish_sign_in(c); return; }
	FsInfo st;
	if (!fs_stat(c->site->dir, &st) || !st.dir) {
		s->reason = pool_fmt(p, "the folder of the site cannot be opened: %s", quote(p, c->site->dir));
		reply(c, 404);
		return;
	}
	rs_set(r, s, "Cache-Control", "no-cache"); // ask again each time, so that edited files show up at once
	c->path = clean_path(p, r->path), c->query = r->query;
#define NOT_POSTED if (post) { rs_set(r, s, "Allow", "GET, HEAD"); fail(c, 405, "only " SCRIPT_EXT " pages can receive a form"); return; }
	bool rules_done = false, fell_back = false; // no more rewriting; FallbackResource was used
	const char *type = NULL;
	for (int round = 0;; round++) {
		if (round > 10) { fail(c, 500, "the rules in .htaccess lead in circles"); return; }
		c->again = round > 0;
		Settings *t;
		const char *err = settings_for(c, c->path, post, &t);
		if ((c->unruly = err)) { fail(c, 500, err); return; }
		const char *name = ends(c->path, "/") ? "" : base_name(c->path);
		Section *f = settings_file(c, t, name);
		c->section = f;

		// First who may see it, as in Apache. Every changed address is checked anew.
		Access a = access_check(c, f);
		if (a.user) s->user = a.user;
		if (a.status) { fail(c, a.status, a.why); return; }

		if (!rules_done) {
			if (t->rewrite && t->rewrite->on) {
				Outcome o = {0};
				if (!rewrite_run(c, t->rewrite, t->rewrite_dir, &o, &err)) { fail(c, 500, err); return; }
				if (o.status) { go_to(c, o.status, o.location); return; }
				if (o.content_type) type = o.content_type;
				rules_done = o.end;
				if (o.changed) continue;
			}
			for (int i = 0; i < f->nredirects; i++) {
				char *to;
				err = NULL;
				bool hit = redirect_target(c, &f->redirects[i], &to, &err);
				if (err) { fail(c, 500, err); return; }
				if (hit) { go_to(c, f->redirects[i].status, to); return; }
			}
		}
		bool fallback = f->fallback && *f->fallback && !fell_back;
#define FALL_BACK { fell_back = rules_done = true, c->path = clean_path(p, f->fallback); continue; }
		char *in = inner_dup(p, c->path);
		File *file;
		int status = site_open(c, in, &file, &st);
		if (status == 404 && fallback) FALL_BACK
		if (status) { fail(c, status, NULL); return; }
		if (file) {
			const char *why = NULL;
			int code = 403;
			if (!*name) code = 404, why = "this is a file, so its address has no / at the end";
			else if (iends(name, SCRIPT_EXT)) {
				if (scripts) {
					script_run(c, in, file, &st);
					fs_close(file);
					return;
				}
				why = "scripts are turned off for this site in hi-host";
			} else if (is_program(name) || kv(f->programs, file_ext(p, name))) why = "this is a program; hi-host cannot run it and does not show its source";
			if (why) { fs_close(file); fail(c, code, why); return; }
			if (post) fs_close(file);
			NOT_POSTED
			send_file(c, name, &st, file, type);
			return;
		}
		if (*name) {
			go_to(c, 301, pool_fmt(p, *c->query ? "%s/?%s" : "%s/", path_escape(p, c->path), c->query));
			return;
		}
		const char *next = index_of(c, scripts);
		if (next) { c->path = next, rules_done = true; continue; }
		if (fallback) FALL_BACK
		if (!f->indexes) { fail(c, 403, "there is no index file, and .htaccess forbids the list of files"); return; }
		NOT_POSTED
		if (!folder(c, t)) return;
		s->reason = NULL;
		rs_set(r, s, "Content-Type", "text/html; charset=utf-8");
		reply(c, 200);
		return;
	}
}

void site_answer(Request *r, Response *s) {
	Ctx *c = pool_alloc(&r->pool, sizeof *c);
	c->site = r->site, c->rq = r, c->rs = s, c->p = &r->pool;
	s->head = !strcmp(r->method, "HEAD");
	serve(c);
	for (int i = 0; i < c->nall; i++) for (int k = 0; k < c->all[i].nheld; k++) htaccess_free(c->all[i].held[k]);
}

enum { MAX_BODY = 1 << 20 };
Plan site_plan(Request *r, size_t *max) {
	*max = MAX_BODY;
	return r->site->scripts && !strcmp(r->method, "POST") ? PLAN_READ : PLAN_IGNORE;
}
