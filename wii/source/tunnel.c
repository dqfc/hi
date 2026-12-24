#include "tunnel.h"
#include "config.h"
#include "log.h"
#include "server_i.h"
#include "tls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>

// ---- names ----

const char *parse_name(Pool *p, const char *in, char **out) {
	char *s = trim(lower(p, in));
	if (starts(s, "hi://")) s += 5;
	if (*s && s[strlen(s) - 1] == '/') s[strlen(s) - 1] = 0;
	char *dot = strchr(s, '.');
	if (!dot) return "write the whole name, for example hello.hi";
	if (dot != strrchr(s, '.')) return "subdomains are not supported";
	size_t n = (size_t)(dot - s), m = strlen(dot + 1);
	bool ok = n >= 1 && n <= 63 && m >= 1 && m <= 16 && s[0] != '-' && dot[-1] != '-' && dot[1] >= 'a' && dot[1] <= 'z';
	for (char *c = s; *c; c++) if (c != dot && !(*c >= 'a' && *c <= 'z') && !(*c >= '0' && *c <= '9') && !(*c == '-' && c < dot)) ok = false;
	if (!ok) return "use only letters, digits and inner hyphens, up to 63 characters";
	*out = s;
	return NULL;
}

// ---- calls to the central server ----

static const char UNLINKED[] = "this app is not linked to an account";

static const char *api(Pool *p, const char *method, const char *path, const char *form, Json **out) {
	char server[100], token[200];
	config_lock();
	strcpy(server, cfg.server), strcpy(token, cfg.token);
	config_unlock();
	const char *why;
	uint64_t until = plat_ms() + 20000;
	Tls *t = tls_dial(p, server, 20000, &why);
	if (!t) return pool_fmt(p, "cannot reach the central server: %s", why);
	bool get = !strcmp(method, "GET");
	Buf q = {0};
	buf_fmt(&q, "%s /_hi/%s%s%s HTTP/1.1\r\nHost: %s\r\nUser-Agent: hi-wii\r\nConnection: close\r\n", method, path, get ? "?" : "", get ? form : "", server);
	if (*token) buf_fmt(&q, "Authorization: Bearer %s\r\n", token);
	if (!get) buf_fmt(&q, "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n", (unsigned)strlen(form));
	buf_fmt(&q, "\r\n%s", get ? "" : form);
	Buf r = {0};
	size_t sent = 0;
	const char *problem = NULL;
	for (;;) {
		if (sent < q.n) {
			int n = tls_put(t, q.p + sent, (int)(q.n - sent));
			if (n > 0) { sent += (size_t)n; continue; }
			if (n != NET_AGAIN) { problem = "the connection broke"; break; }
		} else {
			buf_reserve(&r, 4096);
			int n = tls_get(t, r.p + r.n, 4096);
			if (n > 0) {
				r.p[r.n += (size_t)n] = 0;
				if (r.n > 128 << 10) { problem = "the answer is too long"; break; }
				continue;
			}
			if (n != NET_AGAIN) break; // the end
		}
		uint64_t now = plat_ms();
		if (now >= until) { problem = "it does not answer"; break; }
		NetPoll w = {.s = tls_socket(t), .in = true, .out = sent < q.n};
		net_wait(&w, 1, (int)MIN(until - now, 500));
	}
	tls_free(t);
	buf_free(&q);
	char *text = buf_pool(&r, p), *body = strstr(text, "\r\n\r\n");
	int status = 0;
	if (!problem && (sscanf(text, "HTTP/1.%*d %d", &status) != 1 || !body)) problem = "the answer is not HTTP";
	if (problem) return pool_fmt(p, "cannot reach the central server: %s", problem);
	*body = 0, body += 4;
	if (icontains(text, "transfer-encoding: chunked")) {
		char *o = body, *s = body;
		for (;;) {
			char *e;
			unsigned long n = strtoul(s, &e, 16);
			s = strchr(e, '\n');
			if (!n || !s || strlen(s + 1) < n) break;
			memmove(o, s + 1, n), o += n, s += 1 + n;
			if (*s == '\r') s++;
			if (*s == '\n') s++;
		}
		*o = 0;
	}
	if (status == 401) return UNLINKED;
	Json *j = json_parse(p, body, strlen(body));
	if (status != 200) {
		const char *e = json_str(j, "error");
		return *e ? e : pool_fmt(p, "the central server answered %d", status);
	}
	if (out && !(*out = j)) return "the central server answered in an unknown way";
	return NULL;
}

// ---- the tunnel: yamux, as github.com/hashicorp/yamux speaks it ----
//
// Everything in this part belongs to the network thread, except `offer`, with which
// the proxy thread hands over a connection.

enum { DATA, WINDOW, PING, GOAWAY };
enum { SYN = 1, ACK = 2, FIN = 4, RST = 8 };
enum { START_WINDOW = 256 << 10, BACKLOG = 64 << 10, MAX_STREAMS = 48, FRAME = 16384 - 12 };

static Mutex mu;
static Cond cond;
static Tls *offer;
static bool drop_tunnel;  // asks the network thread to end the session
static bool up;           // a session is running or offered
static char ended[160];   // why the last one ended
static char status[200] = "starting";
static Pool result_pool;
static Json *results;     // of the last TunnelReply
static char tlds[200] = ".hi, .wd or .qqq";
uint32_t proxy_connects;

static struct {
	Tls *tls;
	Buf rx, tx;
	size_t tx_at, tx_try;
	Stream *streams;
	int count;
	uint64_t heard, moved, pinged, asked, answered;
	uint32_t ping_id, set_gen;
	bool waiting;    // for a TunnelReply
	bool more;
	Buf reply;
} T;

static void set_status(const char *text) { mutex_lock(&mu); snprintf(status, sizeof status, "%s", text); mutex_unlock(&mu); }

static void frame(int type, int flags, uint32_t id, uint32_t len) {
	uint8_t h[12] = {0, (uint8_t)type, (uint8_t)(flags >> 8), (uint8_t)flags, (uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id,
		(uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len};
	buf_add(&T.tx, h, 12);
}
static void forget(Stream *st) {
	for (Stream **s = &T.streams; *s; s = &(*s)->next) if (*s == st) { *s = st->next; break; }
	T.count--;
	if (st->conn) conn_orphan(st->conn);
	buf_free(&st->in);
	free(st);
}

void tunnel_lost(const char *why) {
	mutex_lock(&mu);
	Tls *unused = offer;
	offer = NULL;
	mutex_unlock(&mu);
	tls_free(unused);
	if (!T.tls && !unused) return;
	while (T.streams) forget(T.streams);
	tls_free(T.tls);
	buf_free(&T.rx), buf_free(&T.tx), buf_free(&T.reply);
	memset(&T, 0, sizeof T);
	mutex_lock(&mu);
	up = false;
	snprintf(ended, sizeof ended, "%s", why);
	cond_wake(&cond);
	mutex_unlock(&mu);
}

int stream_get(Stream *st, void *p, int n) {
	size_t have = st->in.n - st->in_at;
	if (!have) return st->reset ? NET_ERR : st->fin_in ? 0 : NET_AGAIN;
	n = (int)MIN((size_t)n, have);
	memcpy(p, st->in.p + st->in_at, (size_t)n);
	st->in_at += (size_t)n;
	if (st->in_at == st->in.n) st->in.n = st->in_at = 0;
	st->taken += (uint32_t)n;
	if (st->taken >= 64 << 10 && !st->fin_in && !st->reset) frame(WINDOW, 0, st->id, st->taken), st->taken = 0;
	return n;
}
int stream_put(Stream *st, const void *p, int n) {
	if (st->reset || st->fin_out) return NET_ERR;
	size_t waiting = T.tx.n - T.tx_at;
	n = (int)MIN(MIN((uint32_t)n, st->window), (uint32_t)FRAME);
	if (n <= 0 || waiting >= BACKLOG) return NET_AGAIN;
	frame(DATA, 0, st->id, (uint32_t)n);
	buf_add(&T.tx, p, (size_t)n);
	st->window -= (uint32_t)n;
	return n;
}
void stream_end(Stream *st) {
	if (!st->fin_out && !st->reset) frame(WINDOW, FIN, st->id, 0), st->fin_out = true;
}
void stream_close(Stream *st) {
	if (st->abort && !st->reset && !st->fin_out) frame(WINDOW, RST, st->id, 0);
	else stream_end(st);
	forget(st);
}

static void send_set(uint64_t now) {
	T.set_gen = config_gen();
	Buf b = {0};
	buf_str(&b, "{\"domains\":[");
	bool any = false;
	config_lock();
	for (int i = 0; i < cfg.nforwards; i++) if (!cfg.forwards[i].paused) {
		if (any) buf_ch(&b, ',');
		json_quote(&b, cfg.forwards[i].domain), any = true;
	}
	if (cfg.dash_public && *cfg.dash_owner) {
		if (any) buf_ch(&b, ',');
		json_quote(&b, cfg.dash_domain);
	}
	config_unlock();
	buf_str(&b, "]}\n");
	frame(DATA, 0, 1, (uint32_t)b.n);
	buf_add(&T.tx, b.p, b.n);
	buf_free(&b);
	T.asked = now, T.waiting = true;
}
static void take_reply(uint64_t now) {
	char *end;
	while (T.reply.n && (end = memchr(T.reply.p, '\n', T.reply.n))) {
		size_t n = (size_t)(end - T.reply.p) + 1;
		mutex_lock(&mu);
		pool_free(&result_pool);
		char *copy = pool_dupn(&result_pool, T.reply.p, n);
		Json *j = json_parse(&result_pool, copy, n);
		results = json_get(j, "results");
		Json *l = json_get(j, "tlds");
		if (l && l->child) {
			Buf b = {0};
			for (Json *t = l->child; t; t = t->next) buf_fmt(&b, "%s.%s", t == l->child ? "" : t->next ? ", " : " or ", t->str);
			snprintf(tlds, sizeof tlds, "%s", b.p);
			buf_free(&b);
		}
		mutex_unlock(&mu);
		buf_drop(&T.reply, n);
		if (!T.answered) {
			log_event("the tunnel to the hi network is up");
			set_status("connected");
		}
		T.waiting = false, T.answered = now;
	}
}

static Stream *find(uint32_t id) {
	for (Stream *s = T.streams; s; s = s->next) if (s->id == id) return s;
	return NULL;
}
static const char *take_frame(int type, int flags, uint32_t id, const char *data, uint32_t len, uint64_t now) {
	if (type == PING) {
		if (flags & SYN) frame(PING, ACK, 0, len);
		return NULL;
	}
	if (type == GOAWAY) return "the central server is closing";
	if (id == 1) { // the control stream, which this side opened
		if (type == DATA) buf_add(&T.reply, data, len), frame(WINDOW, 0, 1, len);
		if (T.reply.n > 256 << 10) return "the central server sent too much";
		return flags & (FIN | RST) ? "the central server ended the session" : NULL;
	}
	Stream *st = find(id);
	if (flags & SYN) {
		if (st || !id || id & 1) return "the central server broke the protocol";
		if (T.count >= MAX_STREAMS) { frame(WINDOW, RST, id, 0); return NULL; }
		st = xcalloc(sizeof *st);
		*st = (Stream){.id = id, .window = START_WINDOW, .since = now, .next = T.streams};
		T.streams = st, T.count++;
		frame(WINDOW, ACK, id, 0);
	}
	if (!st) return NULL; // closed here already
	if (type == WINDOW) st->window += len;
	else if (len) {
		if (st->in.n - st->in_at + len > START_WINDOW + (64 << 10)) return "the central server sent too much";
		if (st->in_at > 64 << 10) buf_drop(&st->in, st->in_at), st->in_at = 0;
		buf_add(&st->in, data, len);
	}
	if (flags & FIN) st->fin_in = true;
	if (flags & RST) st->reset = st->fin_in = true;
	return NULL;
}

static const char *read_tunnel(uint64_t now) {
	T.more = false;
	for (int i = 0; i < 8; i++) {
		buf_reserve(&T.rx, 16384);
		int n = tls_get(T.tls, T.rx.p + T.rx.n, 16384);
		if (n == NET_AGAIN) break;
		if (n <= 0) return "connection lost";
		T.rx.n += (size_t)n, T.heard = server_heard = now;
		if (i == 7) T.more = true;
		size_t at = 0;
		while (T.rx.n - at >= 12) {
			const uint8_t *h = (const uint8_t *)T.rx.p + at;
			uint32_t id = (uint32_t)h[4] << 24 | (uint32_t)h[5] << 16 | (uint32_t)h[6] << 8 | h[7];
			uint32_t len = (uint32_t)h[8] << 24 | (uint32_t)h[9] << 16 | (uint32_t)h[10] << 8 | h[11];
			if (h[0] || h[1] > GOAWAY) return "the central server broke the protocol";
			uint32_t body = h[1] == DATA ? len : 0;
			if (body > START_WINDOW + (64 << 10)) return "the central server sent too much";
			if (T.rx.n - at - 12 < body) break;
			const char *bad = take_frame(h[1], h[2] << 8 | h[3], id, T.rx.p + at + 12, len, now);
			if (bad) return bad;
			at += 12 + body;
		}
		buf_drop(&T.rx, at);
	}
	return NULL;
}
static const char *write_tunnel(uint64_t now) {
	while (T.tx_at < T.tx.n) {
		if (!T.tx_try) T.tx_try = MIN(T.tx.n - T.tx_at, (size_t)16384);
		int n = tls_put(T.tls, T.tx.p + T.tx_at, (int)T.tx_try);
		if (n == NET_AGAIN) return since(now, T.moved) > 40000 ? "the connection is stuck" : NULL;
		if (n < 0) return "connection lost";
		T.tx_at += (size_t)n, T.moved = now;
		T.tx_try = 0;
	}
	T.tx.n = T.tx_at = 0, T.moved = now;
	if (T.tx.cap > 4 * BACKLOG) buf_free(&T.tx);
	return NULL;
}

// welcome reads the first line of new streams, which names the domain.
static void welcome(uint64_t now) {
	for (Stream *s = T.streams, *next; s; s = next) {
		next = s->next;
		if (s->conn) continue;
		if (!s->named) {
			char *from = s->in.n ? s->in.p + s->in_at : NULL;
			size_t have = s->in.n - s->in_at;
			char *end = from ? memchr(from, '\n', have) : NULL;
			if (end) {
				snprintf(s->domain, sizeof s->domain, "%.*s", (int)(end - from), from);
				s->in_at += (size_t)(end - from) + 1, s->taken += (uint32_t)(end - from) + 1;
				s->named = true;
			}
		}
		if (s->reset || (s->named && s->fin_in)) { stream_close(s); continue; }
		if (s->named && server_add_stream(s)) continue;
		if (since(now, s->since) > 15000) s->abort = true, stream_close(s); // sent nothing, or there was no room
	}
}

void tunnel_poll(NetPoll *p) {
	if (!T.tls) {
		mutex_lock(&mu);
		Tls *t = offer;
		offer = NULL;
		mutex_unlock(&mu);
		if (t) {
			uint64_t now = plat_ms();
			T.tls = t, T.heard = T.moved = T.pinged = now;
			frame(WINDOW, SYN, 1, 0);
			send_set(now);
			proxy_connects++;
		}
	}
	*p = (NetPoll){.s = T.tls ? tls_socket(T.tls) : -1, .in = true, .out = T.tx.n > T.tx_at};
}
bool tunnel_busy(void) { return T.tls && (T.more || tls_buffered(T.tls)); }

void tunnel_step(const NetPoll *p) {
	if (!T.tls) return;
	uint64_t now = plat_ms();
	const char *bad = NULL;
	if (__atomic_exchange_n(&drop_tunnel, false, __ATOMIC_ACQ_REL)) { tunnel_lost("settings changed"); return; }
	if (p->rin || p->bad || T.more || tls_buffered(T.tls)) bad = read_tunnel(now);
	take_reply(now);
	if (!bad) {
		if (since(now, T.pinged) > 30000) T.pinged = now, frame(PING, SYN, 0, ++T.ping_id);
		if (since(now, T.heard) > 75000) bad = "the central server fell silent";
		else if (T.waiting && since(now, T.asked) > 25000) bad = "the central server does not answer";
		else if (!T.waiting && (T.set_gen != config_gen() || since(now, T.asked) > 60000)) send_set(now);
	}
	if (!bad) welcome(now);
	if (!bad) bad = write_tunnel(now);
	if (bad) {
		log_event("the tunnel is down: %s", bad);
		tunnel_lost(bad);
	}
}

// ---- the thread that keeps it up ----

static char link_code[40], link_poll[200], link_url[120], link_problem[200];
static uint64_t link_until;
static bool wake;

void proxy_wake(void) { mutex_lock(&mu); wake = true; cond_wake(&cond); mutex_unlock(&mu); }
static void pause_for(int ms) {
	uint64_t until = plat_ms() + (uint64_t)ms;
	mutex_lock(&mu);
	while (!wake && plat_ms() < until) cond_wait(&cond, &mu, (int)MIN(until - plat_ms(), 1000));
	wake = false;
	mutex_unlock(&mu);
}
static void forget_token(const char *token) {
	config_lock();
	bool same = !strcmp(cfg.token, token);
	if (same) *cfg.token = *cfg.username = 0;
	config_unlock();
	if (same) config_save(SAVE_PROXY), log_event("the hi account no longer knows this Wii; link it again");
}

static void poll_link(void) {
	Pool p = {0};
	char q[200];
	mutex_lock(&mu);
	strcpy(q, link_poll);
	bool late = plat_ms() > link_until;
	mutex_unlock(&mu);
	Json *j = NULL;
	const char *bad = late ? "late" : api(&p, "POST", "link/poll", pool_fmt(&p, "poll=%s", query_escape(&p, q)), &j);
	const char *st = bad ? "" : json_str(j, "status");
	if (late || !strcmp(st, "expired")) {
		mutex_lock(&mu);
		if (!strcmp(q, link_poll)) *link_code = *link_poll = 0, snprintf(link_problem, sizeof link_problem, "The code expired; start again.");
		mutex_unlock(&mu);
	} else if (!strcmp(st, "linked")) {
		config_lock();
		snprintf(cfg.token, sizeof cfg.token, "%s", json_str(j, "token"));
		snprintf(cfg.username, sizeof cfg.username, "%s", json_str(j, "username"));
		config_unlock();
		mutex_lock(&mu);
		*link_code = *link_poll = *link_problem = 0;
		mutex_unlock(&mu);
		config_save(SAVE_PROXY);
		log_event("linked to the hi account %s", json_str(j, "username"));
	} // otherwise pending, or a network blip; the code itself expires
	pool_free(&p);
}

// claim_dashboard gives the dashboard its random .hi name, once per account.
static void claim_dashboard(void) {
	static uint64_t again;
	Pool p = {0};
	config_lock();
	bool need = cfg.dash_public && *cfg.token && *cfg.username && strcmp(cfg.dash_owner, cfg.username);
	char *name = pool_dup(&p, cfg.dash_domain), *user = pool_dup(&p, cfg.username);
	config_unlock();
	if (need && plat_ms() >= again) {
		const char *bad = NULL;
		for (int i = 0; i < 5; i++) {
			bad = api(&p, "POST", "claim", pool_fmt(&p, "domain=%s", query_escape(&p, name)), NULL);
			if (!bad || !strstr(bad, "is not available")) break;
			char fresh[9]; // somebody has it
			random_name(fresh, 8);
			name = pool_fmt(&p, "%s.hi", fresh);
		}
		if (bad) {
			again = plat_ms() + 10 * 60 * 1000;
			log_event("the dashboard has no hi name yet: %s", bad);
		} else {
			config_lock();
			snprintf(cfg.dash_domain, sizeof cfg.dash_domain, "%s", name);
			snprintf(cfg.dash_owner, sizeof cfg.dash_owner, "%s", user);
			config_unlock();
			config_save(SAVE_WII);
			log_event("the dashboard is at hi://%s", name);
		}
	}
	pool_free(&p);
}

// The button on the Wii only asks; the call to the central server is made here.
static bool link_asked;
void proxy_link_ask(void) { __atomic_store_n(&link_asked, true, __ATOMIC_RELEASE); proxy_wake(); }
bool proxy_link_asked(void) { return __atomic_load_n(&link_asked, __ATOMIC_ACQUIRE); }
static void link_if_asked(void) {
	if (!proxy_link_asked()) return;
	Pool p = {0};
	const char *bad = proxy_link_start(&p);
	if (bad) {
		mutex_lock(&mu);
		snprintf(link_problem, sizeof link_problem, "%s", bad);
		mutex_unlock(&mu);
		log_event("linking did not start: %s", bad);
	}
	pool_free(&p);
	__atomic_store_n(&link_asked, false, __ATOMIC_RELEASE);
}

static void *proxy_thread(void *arg) {
	(void)arg;
	int wait = 1000;
	for (;;) {
		char server[100], token[200];
		config_lock();
		bool on = cfg.proxy_on;
		strcpy(server, cfg.server), strcpy(token, cfg.token);
		config_unlock();
		if (!*lan_address) { set_status("waiting for the network"); pause_for(1000); continue; }
		if (!on) { set_status("stopped"); pause_for(5000); continue; }
		if (!*token) {
			set_status("not linked");
			link_if_asked();
			mutex_lock(&mu);
			bool linking = *link_poll;
			mutex_unlock(&mu);
			if (linking) poll_link();
			pause_for(linking ? 2000 : 5000);
			continue;
		}
		claim_dashboard();
		set_status("connecting");
		uint64_t start = plat_ms();
		Pool p = {0};
		const char *why = NULL;
		Tls *t = tls_dial(&p, server, 25000, &why);
		if (t) {
			char *q = pool_fmt(&p, "GET /_hi/tunnel HTTP/1.1\r\nHost: %s\r\nConnection: Upgrade\r\nUpgrade: hi-tunnel\r\nAuthorization: Bearer %s\r\n\r\n", server, token);
			char head[4096];
			size_t n = 0, sent = 0, len = strlen(q);
			uint64_t until = plat_ms() + 20000;
			while (!why) {
				// A byte at a time, so that nothing after the head is taken.
				int r = sent < len ? tls_put(t, q + sent, (int)(len - sent)) : tls_get(t, head + n, 1);
				if (r == NET_AGAIN) {
					NetPoll w = {.s = tls_socket(t), .in = true, .out = sent < len};
					net_wait(&w, 1, 500);
					if (plat_ms() > until) why = "it does not answer";
				} else if (r <= 0) why = "connection lost";
				else if (sent < len) sent += (size_t)r;
				else if (head[++n] = 0, n >= 4 && !memcmp(head + n - 4, "\r\n\r\n", 4)) break;
				else if (n >= sizeof head - 1) why = "the answer is too long";
			}
			int code = 0;
			if (!why && (sscanf(head, "HTTP/1.%*d %d", &code) != 1 || code != 101)) {
				why = pool_fmt(&p, "the central server answered %d", code);
				if (code == 401) forget_token(token);
			}
			if (why) tls_free(t);
			else {
				uint32_t g = config_gen();
				mutex_lock(&mu);
				offer = t, up = true;
				__atomic_store_n(&drop_tunnel, false, __ATOMIC_RELEASE);
				while (up) {
					cond_wait(&cond, &mu, 1000);
					if (g != config_gen()) { // a new account or server, or switched off
						g = config_gen();
						mutex_unlock(&mu);
						config_lock();
						bool same = cfg.proxy_on && !strcmp(cfg.server, server) && !strcmp(cfg.token, token);
						bool claim = cfg.dash_public && strcmp(cfg.dash_owner, cfg.username);
						config_unlock();
						if (!same) __atomic_store_n(&drop_tunnel, true, __ATOMIC_RELEASE);
						else if (claim) claim_dashboard();
						mutex_lock(&mu);
					}
				}
				why = pool_dup(&p, ended);
				wake = false;
				mutex_unlock(&mu);
			}
		}
		if (plat_ms() - start > 60000) wait = 1000;
		char text[200];
		snprintf(text, sizeof text, "disconnected, retrying (%s)", why ? why : "");
		set_status(text);
		if (wait == 8000) log_event("the hi network cannot be reached: %s", why ? why : "");
		pool_free(&p);
		pause_for(wait);
		wait = MIN(wait * 2, 30000);
	}
	return NULL;
}
void proxy_init(void) { mutex_init(&mu), cond_init(&cond); }
void proxy_start(void) {
	thread_start(proxy_thread, NULL, 128 << 10, PRIO_WORK);
}

// ---- what the dashboard does with it ----

bool proxy_connected(void) { mutex_lock(&mu); bool r = !strcmp(status, "connected"); mutex_unlock(&mu); return r; }
void proxy_status(Pool *p, char **text, Json **res, char **t) {
	mutex_lock(&mu);
	*text = pool_dup(p, status);
	*t = pool_dup(p, tlds);
	Json **last = res;
	*res = NULL;
	for (Json *j = results && up ? results->child : NULL; j; j = j->next) {
		Json *c = pool_alloc(p, sizeof *c);
		*c = (Json){.type = J_STR, .key = pool_dup(p, j->key), .str = pool_dup(p, j->str)};
		*last = c, last = &c->next;
	}
	mutex_unlock(&mu);
}

const char *proxy_link_start(Pool *p) {
	config_lock();
	char *form = pool_fmt(p, "device=%s", query_escape(p, pool_fmt(p, "%s (wii)", cfg.device)));
	config_unlock();
	Json *j;
	const char *bad = api(p, "POST", "link/start", form, &j);
	if (bad) return bad;
	mutex_lock(&mu);
	snprintf(link_code, sizeof link_code, "%s", json_str(j, "code"));
	snprintf(link_poll, sizeof link_poll, "%s", json_str(j, "poll"));
	snprintf(link_url, sizeof link_url, "%s", json_str(j, "url"));
	*link_problem = 0, link_until = plat_ms() + 11 * 60 * 1000;
	mutex_unlock(&mu);
	proxy_wake();
	return NULL;
}
void proxy_link_state(Pool *p, char **code, char **url, char **problem) {
	mutex_lock(&mu);
	*code = *link_code ? pool_dup(p, link_code) : NULL;
	*url = pool_dup(p, link_url), *problem = pool_dup(p, link_problem);
	mutex_unlock(&mu);
}
void proxy_link_cancel(void) { mutex_lock(&mu); *link_code = *link_poll = *link_problem = 0; mutex_unlock(&mu); }
static bool linked(void) { config_lock(); bool r = *cfg.token; config_unlock(); return r; }

const char *proxy_unlink(Pool *p) {
	if (linked()) {
		const char *bad = api(p, "POST", "unlink", "", NULL);
		if (bad && bad != UNLINKED) return bad;
	}
	config_lock();
	*cfg.token = *cfg.username = 0;
	config_unlock();
	log_event("unlinked from the hi account");
	return config_save(SAVE_PROXY) ? NULL : "this cannot be written to the card";
}
const char *proxy_check(Pool *p, const char *domain, char **answer) {
	char *name;
	const char *bad = parse_name(p, domain, &name);
	if (bad) return bad;
	Json *j;
	if ((bad = api(p, "GET", "check", pool_fmt(p, "domain=%s", query_escape(p, name)), &j))) return bad;
	*answer = json_bool(j, "yours", false) ? pool_fmt(p, "%s is already yours.", name)
		: json_bool(j, "available", false) ? pool_fmt(p, "%s is available.", name)
		: pool_fmt(p, "%s is not available: %s.", name, json_str(j, "reason"));
	return NULL;
}
static int find_forward(const char *name) { for (int i = 0; i < cfg.nforwards; i++) if (!strcmp(cfg.forwards[i].domain, name)) return i; return -1; }

const char *proxy_add(Pool *p, int port, const char *domain) {
	if (port < 1 || port > 65535) return "the port must be between 1 and 65535";
	char *name;
	const char *bad = parse_name(p, domain, &name);
	if (bad) return bad;
	if (!linked()) return UNLINKED;
	config_lock();
	int at = find_forward(name);
	if (at >= 0) bad = pool_fmt(p, "%s already forwards to port %d; remove it first", name, cfg.forwards[at].port);
	else if (!strcmp(name, cfg.dash_domain)) bad = "this is the name of the dashboard";
	else if (cfg.nforwards == MAX_FORWARDS) bad = "there is no room for more domains";
	config_unlock();
	if (bad || (bad = api(p, "POST", "claim", pool_fmt(p, "domain=%s", query_escape(p, name)), NULL))) return bad;
	config_lock();
	if (cfg.nforwards < MAX_FORWARDS && find_forward(name) < 0) {
		Forward *f = &cfg.forwards[cfg.nforwards++];
		*f = (Forward){.port = port};
		snprintf(f->domain, sizeof f->domain, "%s", name);
	}
	config_unlock();
	return config_save(SAVE_PROXY) ? NULL : "this cannot be written to the card";
}
const char *proxy_remove(Pool *p, const char *domain, bool release) {
	if (release) {
		const char *bad = api(p, "POST", "release", pool_fmt(p, "domain=%s", query_escape(p, domain)), NULL);
		if (bad) return bad;
	}
	config_lock();
	int i = find_forward(domain);
	if (i >= 0) memmove(&cfg.forwards[i], &cfg.forwards[i + 1], sizeof *cfg.forwards * (size_t)(--cfg.nforwards - i));
	config_unlock();
	if (i < 0) return pool_fmt(p, "%s is not being forwarded", domain);
	return config_save(SAVE_PROXY) ? NULL : "this cannot be written to the card";
}
const char *proxy_pause(Pool *p, const char *domain, bool paused) {
	config_lock();
	int i = find_forward(domain);
	if (i >= 0) cfg.forwards[i].paused = paused;
	config_unlock();
	if (i < 0) return pool_fmt(p, "%s is not being forwarded", domain);
	return config_save(SAVE_PROXY) ? NULL : "this cannot be written to the card";
}
const char *proxy_server(Pool *p, const char *s) {
	const char *c = strrchr(s, ':');
	long port;
	if (!c || c == s || strlen(s) > 90 || !parse_int(c + 1, 1, 65535, &port) || strpbrk(s, " /\r\n\"")) return "write the server as HOST:PORT";
	(void)p;
	config_lock();
	// The token belongs to the old server, so it must not be sent to this one.
	if (strcmp(cfg.server, s)) *cfg.token = *cfg.username = *cfg.dash_owner = 0;
	snprintf(cfg.server, sizeof cfg.server, "%s", s);
	config_unlock();
	return config_save(SAVE_PROXY | SAVE_WII) ? NULL : "this cannot be written to the card";
}
const char *proxy_new_dash_name(Pool *p) {
	char fresh[9];
	random_name(fresh, 8);
	config_lock();
	char *old = pool_dup(p, cfg.dash_domain);
	bool claimed = *cfg.dash_owner && !strcmp(cfg.dash_owner, cfg.username);
	snprintf(cfg.dash_domain, sizeof cfg.dash_domain, "%s.hi", fresh);
	*cfg.dash_owner = 0;
	config_unlock();
	if (!config_save(SAVE_WII)) return "this cannot be written to the card";
	if (claimed) api(p, "POST", "release", pool_fmt(p, "domain=%s", query_escape(p, old)), NULL);
	return NULL;
}
const char *proxy_sign_in(Pool *p, const char *form, Json **who) {
	const char *bad = api(p, "POST", "signin", form, who);
	if (!bad && (!*json_str(*who, "id") || !*json_str(*who, "username"))) bad = "the central server did not name an account";
	return bad;
}
