#include "http.h"
#include "plat.h"
#include "server_i.h"

#include <stdio.h>
#include <stdlib.h>

const char *rq_get(const Request *r, const char *name) {
	const char *v = NULL;
	for (Header *h = r->headers; h; h = h->next)
		if (ieq(h->name, name)) v = v ? pool_fmt((Pool *)&r->pool, "%s, %s", v, h->value) : h->value;
	return v ? v : "";
}
const char *rs_get(const Response *r, const char *name) {
	for (Header *h = r->headers; h; h = h->next) if (ieq(h->name, name)) return h->value;
	return "";
}
void rs_del(Response *r, const char *name) {
	for (Header **h = &r->headers; *h;) if (ieq((*h)->name, name)) *h = (*h)->next; else h = &(*h)->next;
}
static char *one_line(Pool *p, const char *s) {
	char *v = pool_dup(p, s);
	for (char *c = v; *c; c++) if (*c == '\r' || *c == '\n') *c = ' ';
	return v;
}
void rs_add(Request *q, Response *r, const char *name, const char *value) {
	Header **h = &r->headers;
	while (*h) h = &(*h)->next;
	*h = pool_alloc(&q->pool, sizeof **h);
	**h = (Header){one_line(&q->pool, name), one_line(&q->pool, value), NULL};
}
void rs_set(Request *q, Response *r, const char *name, const char *value) {
	rs_del(r, name);
	rs_add(q, r, name, value);
}

const char *status_text(int s) {
	switch (s) {
	case 100: return "Continue"; case 101: return "Switching Protocols";
	case 200: return "OK"; case 201: return "Created"; case 202: return "Accepted";
	case 203: return "Non-Authoritative Information"; case 204: return "No Content";
	case 205: return "Reset Content"; case 206: return "Partial Content";
	case 300: return "Multiple Choices"; case 301: return "Moved Permanently"; case 302: return "Found";
	case 303: return "See Other"; case 304: return "Not Modified"; case 305: return "Use Proxy";
	case 307: return "Temporary Redirect"; case 308: return "Permanent Redirect";
	case 400: return "Bad Request"; case 401: return "Unauthorized"; case 402: return "Payment Required";
	case 403: return "Forbidden"; case 404: return "Not Found"; case 405: return "Method Not Allowed";
	case 406: return "Not Acceptable"; case 407: return "Proxy Authentication Required";
	case 408: return "Request Timeout"; case 409: return "Conflict"; case 410: return "Gone";
	case 411: return "Length Required"; case 412: return "Precondition Failed";
	case 413: return "Request Entity Too Large"; case 414: return "Request URI Too Long";
	case 415: return "Unsupported Media Type"; case 416: return "Requested Range Not Satisfiable";
	case 417: return "Expectation Failed"; case 418: return "I'm a teapot";
	case 421: return "Misdirected Request"; case 422: return "Unprocessable Entity"; case 423: return "Locked";
	case 424: return "Failed Dependency"; case 425: return "Too Early"; case 426: return "Upgrade Required";
	case 428: return "Precondition Required"; case 429: return "Too Many Requests";
	case 431: return "Request Header Fields Too Large"; case 451: return "Unavailable For Legal Reasons";
	case 500: return "Internal Server Error"; case 501: return "Not Implemented"; case 502: return "Bad Gateway";
	case 503: return "Service Unavailable"; case 504: return "Gateway Timeout";
	case 505: return "HTTP Version Not Supported"; case 507: return "Insufficient Storage";
	}
	return "";
}

static const char *const DAY[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const MON[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
void http_date(char out[40], time_t t) {
	struct tm m;
	gmtime_r(&t, &m);
	snprintf(out, 40, "%s, %02d %s %d %02d:%02d:%02d GMT", DAY[m.tm_wday & 7], m.tm_mday, MON[m.tm_mon % 12], m.tm_year + 1900, m.tm_hour, m.tm_min, m.tm_sec);
}
static int64_t days(int y, int m, int d) { // since 1970, m from 1
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int yoe = (int)(y - era * 400), doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
time_t http_parse_date(const char *s) {
	int d, y, h, m, sec;
	char mon[4];
	if (sscanf(s, "%*3s, %2d %3s %4d %2d:%2d:%2d GMT", &d, mon, &y, &h, &m, &sec) != 6) return -1;
	for (int i = 0; i < 12; i++) if (!strcmp(mon, MON[i])) return (time_t)(days(y, i + 1, d) * 86400 + h * 3600 + m * 60 + sec);
	return -1;
}

static bool token(const char *s) {
	if (!*s) return false;
	for (; *s; s++) if (*s <= ' ' || *s >= 127 || strchr("()<>@,;:\\\"/[]?={}", *s)) return false;
	return true;
}

int parse_request(Request *r, char *head) {
	Pool *p = &r->pool;
	char *line = head, *next = strstr(head, "\r\n");
	if (next) *next = 0, next += 2;
	char *sp = strchr(line, ' '), *sp2 = strrchr(line, ' ');
	if (!sp || sp == sp2) return 400;
	*sp = 0, *sp2 = 0;
	r->method = line, r->target = sp + 1, r->proto = sp2 + 1;
	if (!token(r->method)) return 400;
	if (strcmp(r->proto, "HTTP/1.1") && strcmp(r->proto, "HTTP/1.0")) return starts(r->proto, "HTTP/") ? 505 : 400;
	for (const char *c = r->target; *c; c++) if ((uint8_t)*c <= ' ' || *c == 127) return 400;
	Header **last = &r->headers;
	for (line = next; line && *line; line = next) {
		next = strstr(line, "\r\n");
		if (next) *next = 0, next += 2;
		char *colon = strchr(line, ':');
		if (!colon) return 400;
		*colon = 0;
		if (!token(line)) return 400; // also a space before the colon, and folded lines
		for (char *c = colon + 1; *c; c++) if ((uint8_t)*c < 32 && *c != '\t') return 400;
		*last = pool_alloc(p, sizeof **last);
		**last = (Header){line, trim(colon + 1), NULL};
		last = &(*last)->next;
	}
	int hosts = 0;
	for (Header *h = r->headers; h; h = h->next) if (ieq(h->name, "Host")) r->host = h->value, hosts++;
	if (hosts > 1 || (!hosts && !strcmp(r->proto, "HTTP/1.1"))) return 400;
	if (!r->host) r->host = "";
	const char *t = r->target;
	if (istarts(t, "http://") || istarts(t, "https://")) { // to a proxy, as browsers ask the central server
		const char *h = strstr(t, "//") + 2;
		size_t n = strcspn(h, "/?");
		r->host = pool_dupn(p, h, n);
		t = h[n] == '/' ? h + n : pool_fmt(p, "/%s", h + n);
	}
	for (const char *c = r->host; *c; c++) if ((uint8_t)*c <= ' ' || strchr("/\\@\"<>?#", *c)) return 400;
	if (*t != '/') return 400;
	const char *q = strchr(t, '?');
	r->query = q ? q + 1 : "";
	r->rawpath = q ? pool_dupn(p, t, (size_t)(q - t)) : t;
	char *path = pool_dup(p, r->rawpath);
	size_t n;
	if (!url_unescape(path, false, &n)) return 400;
	for (size_t i = 0; i < n; i++) if (!path[i]) path[i] = 1; // no file has it in its name
	r->path = path;
	return 0;
}

char *form_get(Pool *p, const char *form, const char *name) {
	for (const char *s = form; s && *s;) {
		size_t n = strcspn(s, "&");
		char *pair = pool_dupn(p, s, n), *v = strchr(pair, '=');
		if (v) *v++ = 0; else v = pair + strlen(pair);
		if (!strchr(pair, ';') && url_unescape(pair, true, NULL) && !strcmp(pair, name) && url_unescape(v, true, NULL)) return v;
		s += n;
		if (*s) s++;
	}
	return NULL;
}
