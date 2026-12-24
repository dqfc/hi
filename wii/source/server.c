#include "server_i.h"
#include "config.h"
#include "host.h"
#include "log.h"
#include "tunnel.h"

#include <stdio.h>
#include <stdlib.h>

// ---- workers ----

enum { WORKERS = 6 };
typedef struct Job { void (*run)(void *); void *arg; struct Job *next; } Job;
static Mutex work_mu;
static Cond work_cond;
static Job *jobs, **jobs_end = &jobs;
static uint64_t job_since[WORKERS];
static int work_waiting; // finished or unfinished answers that the network thread waits for

static void *worker(void *arg) {
	int me = (int)(intptr_t)arg;
	for (;;) {
		mutex_lock(&work_mu);
		while (!jobs) cond_wait(&work_cond, &work_mu, 1000);
		Job *j = jobs;
		if (!(jobs = j->next)) jobs_end = &jobs;
		job_since[me] = plat_ms();
		mutex_unlock(&work_mu);
		j->run(j->arg);
		free(j);
		mutex_lock(&work_mu);
		job_since[me] = 0;
		mutex_unlock(&work_mu);
	}
	return NULL;
}
void work_init(void) {
	mutex_init(&work_mu);
	cond_init(&work_cond);
	for (int i = 0; i < WORKERS; i++) thread_start(worker, (void *)(intptr_t)i, 320 << 10, PRIO_WORK);
}
void work_push(void (*run)(void *), void *arg) {
	Job *j = xmalloc(sizeof *j);
	*j = (Job){run, arg, NULL};
	mutex_lock(&work_mu);
	*jobs_end = j, jobs_end = &j->next;
	cond_wake(&work_cond);
	mutex_unlock(&work_mu);
}
#ifdef HI_TEST
enum { STUCK_MS = 15 * 1000 };
#else
enum { STUCK_MS = 10 * 60 * 1000 };
#endif
bool work_stuck(void) {
	mutex_lock(&work_mu);
	bool stuck = false;
	uint64_t now = plat_ms();
	for (int i = 0; i < WORKERS; i++) if (job_since[i] && since(now, job_since[i]) > STUCK_MS) stuck = true;
	mutex_unlock(&work_mu);
	return stuck;
}

// ---- connections ----

enum { MAX_CONNS = 48, MAX_HEAD = 32 << 10, CHUNK = 16 << 10, BODIES_MAX = 6 << 20 };
enum { HEAD_MS = 10000, IDLE_MS = 20000, BODY_MS = 30000, STALL_MS = 60000, LINGER_MS = 2000 };
typedef enum { READ_HEAD, READ_BODY, WAIT_WORK, SENDING, LINGER } State;

struct Conn {
	int s;      // -1 for a stream
	Stream *st;
	State state;
	uint32_t ip;
	int port;   // the listener it came to, 0 for the dashboard
	Buf in, out;
	size_t out_at;
	Request *rq;
	Response rs;
	bool working, done; // done is set by the worker
	bool gone;          // the visitor left while a worker is busy
	bool keep, any;     // any: at least one request was served
	Plan plan;
	size_t body_max;
	int64_t body_left;  // -1 for chunked
	int64_t chunk_left; // -1 before a size line, -2 in the trailer
	int64_t body_seen;
	uint64_t since, moved;
	size_t head_scan;
	bool rin, rout;
};
static Conn *conns[MAX_CONNS];
static int nconns;
static size_t bodies; // memory in use by bodies being read or answered
uint64_t server_requests, server_bytes, server_heard;
int server_visitors(void) { return nconns; }

static int c_get(Conn *c, void *p, int n) { return c->st ? stream_get(c->st, p, n) : net_get(c->s, p, n); }
static int c_put(Conn *c, const void *p, int n) { return c->st ? stream_put(c->st, p, n) : net_put(c->s, p, n); }

static Conn *conn_new(int s, Stream *st, uint32_t ip, int port) {
	if (nconns == MAX_CONNS) return NULL;
	Conn *c = xcalloc(sizeof *c);
	c->s = s, c->st = st, c->ip = ip, c->port = port;
	c->since = c->moved = plat_ms();
	c->rin = true;
	return conns[nconns++] = c;
}
bool server_add_stream(Stream *st) {
	Conn *c = conn_new(-1, st, 0, 0);
	if (c) st->conn = c;
	return c;
}

void conn_orphan(Conn *c) { c->st = NULL, c->gone = true; }

static void end_request(Conn *c) {
	Request *r = c->rq;
	if (!r) return;
	if (c->rs.file) fs_close(c->rs.file);
	if (r->upload) { // it was broken off
		fs_close(r->upload);
		fs_remove(r->upload_tmp);
	}
	buf_free(&c->rs.body);
	bodies -= r->body_len;
	free(r->body);
	if (r->site) site_unref(r->site);
	pool_free(&r->pool);
	free(r);
	c->rq = NULL;
	c->rs = (Response){0};
}
static void conn_free(int i) {
	Conn *c = conns[i];
	bool unfinished = c->rq; // the visitor must not take a part for the whole
	end_request(c);
	if (c->st) c->st->abort = unfinished, c->st->conn = NULL, stream_close(c->st);
	else net_shut(c->s);
	buf_free(&c->in), buf_free(&c->out);
	free(c);
	conns[i] = conns[--nconns];
}

static void begin_send(Conn *c) {
	Request *r = c->rq;
	Response *s = &c->rs;
	bool none = s->status == 304 || s->status == 204 || s->status < 200;
	if (!none && !*rs_get(s, "Content-Length")) {
		char t[24];
		snprintf(t, sizeof t, "%lld", (long long)(s->file ? s->len : (int64_t)s->body.n));
		rs_set(r, s, "Content-Length", t);
	}
	char date[40];
	http_date(date, plat_time());
	bool old = !strcmp(r->proto, "HTTP/1.0");
	buf_fmt(&c->out, "HTTP/1.%d %03d %s\r\nDate: %s\r\n", old ? 0 : 1, s->status, *status_text(s->status) ? status_text(s->status) : "status", date);
	for (Header *h = s->headers; h; h = h->next) buf_fmt(&c->out, "%s: %s\r\n", h->name, h->value);
	if (!c->keep) buf_str(&c->out, "Connection: close\r\n");
	else if (old) buf_str(&c->out, "Connection: keep-alive\r\n");
	buf_str(&c->out, "\r\n");
	if (none || s->head) {
		buf_free(&s->body);
		if (s->file) fs_close(s->file), s->file = NULL;
	}
	c->state = SENDING;
	c->moved = plat_ms();
}

// refuse answers a request that is not worth a worker, and closes.
static void refuse(Conn *c, int status, const char *text) {
	Response *s = &c->rs;
	if (!c->rq->proto) c->rq->proto = "HTTP/1.1";
	c->keep = false;
	s->status = status, s->quiet = true;
	s->head = c->rq->method && !strcmp(c->rq->method, "HEAD");
	rs_set(c->rq, s, "Content-Type", "text/plain; charset=utf-8");
	if (text) buf_str(&s->body, text);
	else buf_fmt(&s->body, "%d %s", status, status_text(status));
	begin_send(c);
}

static void work(void *arg) {
	Conn *c = arg;
	answer(c->rq, &c->rs);
	__atomic_store_n(&c->done, true, __ATOMIC_RELEASE);
}
static void begin_work(Conn *c) {
	c->state = WAIT_WORK;
	c->working = true, c->done = false;
	work_waiting++;
	work_push(work, c);
}

static void body_done(Conn *c) {
	Request *r = c->rq;
	if (r->upload && !fs_close(r->upload)) r->upload_failed = true;
	r->upload = NULL;
	begin_work(c);
}
static void body_take(Conn *c, const char *p, size_t n) {
	Request *r = c->rq;
	c->body_seen += (int64_t)n;
	if (c->plan == PLAN_READ && !r->body_error) {
		if (r->body_len + n > c->body_max || bodies + n > BODIES_MAX) { r->body_error = 413; return; }
		r->body = xrealloc(r->body, r->body_len + n + 1);
		memcpy(r->body + r->body_len, p, n);
		r->body[r->body_len += n] = 0;
		bodies += n;
	} else if (c->plan == PLAN_UPLOAD && r->upload) {
		if (!fs_write(r->upload, p, n)) {
			fs_close(r->upload), r->upload = NULL, r->upload_failed = true;
		} else r->upload_size += (int64_t)n;
	}
}
// read_body consumes c->in. It returns false once the body is complete or broken.
static bool read_body(Conn *c) {
	Request *r = c->rq;
	size_t at = 0;
	bool more = true;
	while (more) {
		size_t have = c->in.n - at;
		if (c->body_left >= 0) {
			size_t n = (size_t)MIN((int64_t)have, c->body_left);
			body_take(c, c->in.p + at, n);
			at += n, c->body_left -= (int64_t)n;
			more = c->body_left > 0;
			break;
		}
		if (c->chunk_left > 0) {
			if (!have) break;
			size_t n = (size_t)MIN((int64_t)have, c->chunk_left);
			body_take(c, c->in.p + at, n);
			at += n;
			if (!(c->chunk_left -= (int64_t)n)) c->chunk_left = -3; // the line end after it
			continue;
		}
		char *line = c->in.p + at, *end = have ? memchr(line, '\n', have) : NULL;
		if (!end) {
			if (have > 4096) r->body_error = 400, more = false;
			break;
		}
		at += (size_t)(end - line) + 1;
		if (end > line && end[-1] == '\r') end--;
		*end = 0;
		if (c->chunk_left == -3) {
			if (end != line) r->body_error = 400, more = false;
			c->chunk_left = -1;
		} else if (c->chunk_left == -2) {
			if (end == line) more = false; // the end of the trailer
		} else {
			char *stop;
			line[strcspn(line, ";")] = 0;
			trim(line);
			unsigned long long v = strtoull(line, &stop, 16);
			if (stop == line || *stop || strlen(line) > 8 || *line == '-' || *line == '+') r->body_error = 400, more = false;
			else c->chunk_left = v ? (int64_t)v : -2;
		}
	}
	buf_drop(&c->in, at);
	if (r->body_error) c->keep = false, more = more && r->body_error == 413 && c->body_seen < (int64_t)(4 << 20);
	return more;
}

static void begin_request(Conn *c, size_t head) {
	Request *r = c->rq = xcalloc(sizeof *r);
	char *text = pool_dupn(&r->pool, c->in.p, head);
	buf_drop(&c->in, head + 4);
	r->ip = c->ip, r->tunnel = c->st != NULL;
	r->start = plat_ms(), r->when = plat_time();
	int bad = memchr(text, 0, head) ? 400 : parse_request(r, text);
	if (bad) { refuse(c, bad, NULL); return; }
	server_requests++;
	const char *con = rq_get(r, "Connection");
	c->keep = !c->st && !icontains(con, "close") && (!strcmp(r->proto, "HTTP/1.1") || icontains(con, "keep-alive"));

	c->body_left = 0, c->chunk_left = -1, c->body_seen = 0;
	int lengths = 0;
	const char *te = rq_get(r, "Transfer-Encoding"), *cl = "";
	for (Header *h = r->headers; h; h = h->next) if (ieq(h->name, "Content-Length")) {
		if (lengths++ && strcmp(cl, h->value)) { refuse(c, 400, NULL); return; }
		cl = h->value;
	}
	if (*te && lengths) { refuse(c, 400, NULL); return; }
	if (*te && !ieq(te, "chunked")) { refuse(c, 501, NULL); return; }
	if (*te) c->body_left = -1;
	if (lengths) {
		if (!*cl || strlen(cl) > 15 || cl[strspn(cl, "0123456789")]) { refuse(c, 400, NULL); return; }
		c->body_left = atoll(cl);
	}

	const char *domain = c->st ? c->st->domain : NULL;
	if (!route(domain, c->port, &r->site)) {
		if (c->st) refuse(c, 502, pool_fmt(&r->pool, "Nothing is listening on the port behind %s.\n", domain));
		else refuse(c, 503, "This site was stopped.\n");
		return;
	}
	c->body_max = 0;
	c->plan = plan_for(r, &c->body_max);
	if (c->plan == PLAN_IGNORE && c->body_left) c->keep = false, c->body_left = 0; // answered without reading it
	if (!c->body_left) { body_done(c); return; }
	if (icontains(rq_get(r, "Expect"), "100-continue")) buf_str(&c->out, "HTTP/1.1 100 Continue\r\n\r\n");
	c->state = READ_BODY;
}

// flush sends what is in c->out. It returns false if the visitor is gone.
static bool flush(Conn *c) {
	while (c->out_at < c->out.n) {
		int n = c_put(c, c->out.p + c->out_at, (int)MIN(c->out.n - c->out_at, (size_t)CHUNK));
		if (n == NET_AGAIN) return true;
		if (n <= 0) return false;
		c->out_at += (size_t)n, server_bytes += (uint64_t)n;
		c->moved = plat_ms();
	}
	c->out.n = c->out_at = 0;
	return true;
}
static bool pending(Conn *c) { return c->out_at < c->out.n; }

// step moves a connection on. It returns false when it is over.
static bool step(Conn *c, uint64_t now) {
	if (c->working) {
		if (!__atomic_load_n(&c->done, __ATOMIC_ACQUIRE)) {
			if (c->st && (c->st->fin_in || c->st->reset)) c->gone = true;
			return true;
		}
		c->working = false, work_waiting--;
		if (c->gone) return false;
		begin_send(c);
	}
	if (c->gone) return false;
	bool eof = false;
	if (c->state == READ_HEAD || c->state == READ_BODY || c->state == LINGER) {
		for (int i = 0; c->rin && i < 4; i++) {
			if (c->state == READ_BODY && c->in.n > CHUNK) break;
			buf_reserve(&c->in, CHUNK);
			int n = c_get(c, c->in.p + c->in.n, CHUNK);
			if (n == NET_AGAIN) break;
			if (n <= 0) {
				if (c->state == READ_HEAD && n == 0 && c->in.n) { eof = true; break; } // perhaps it is complete
				return false; // there is nothing left to answer
			}
			server_heard = c->moved = now;
			if (c->state == LINGER) continue;
			c->in.n += (size_t)n, c->in.p[c->in.n] = 0;
			if (n < CHUNK) break;
		}
		if (c->state == LINGER) return since(now, c->since) < LINGER_MS;
	}
	if (c->state == READ_HEAD) {
		while (c->in.n >= 2 && !memcmp(c->in.p, "\r\n", 2)) buf_drop(&c->in, 2), c->head_scan = 0;
		char *end = c->in.n > 3 ? memmem(c->in.p + c->head_scan, c->in.n - c->head_scan, "\r\n\r\n", 4) : NULL;
		if (end && (size_t)(end - c->in.p) <= MAX_HEAD) {
			size_t head = (size_t)(end - c->in.p);
			c->head_scan = 0;
			begin_request(c, head);
		} else {
			if (eof) return false;
			c->head_scan = c->in.n > 3 ? c->in.n - 3 : 0;
			if (c->in.n > MAX_HEAD) {
				c->rq = xcalloc(sizeof *c->rq);
				refuse(c, 431, NULL);
			} else if (since(now, c->since) > (uint64_t)(c->any && !c->in.n ? IDLE_MS : HEAD_MS)) return false;
		}
	}
	if (c->state == READ_BODY) {
		if (!flush(c)) return false; // 100 Continue
		if (!read_body(c)) body_done(c);
		else if (since(now, c->moved) > (c->plan == PLAN_UPLOAD ? STALL_MS : BODY_MS)) return false;
		else if (c->plan == PLAN_READ && since(now, c->rq->start) > 2 * BODY_MS) return false;
	}
	if (c->state == SENDING) {
		Response *s = &c->rs;
		if (c->st && (c->st->fin_in || c->st->reset)) return answered(c->rq, s), false; // the central server is done with it
		for (int i = 0; i < 4; i++) {
			if (!flush(c)) return answered(c->rq, s), false;
			if (pending(c)) break;
			if (s->file && s->len > 0) {
				buf_reserve(&c->out, CHUNK);
				int n = fs_read(s->file, c->out.p, (int)MIN(s->len, (int64_t)CHUNK));
				if (n <= 0) { // the card is gone or the file got shorter
					s->reason = "the file could not be read to its end";
					return answered(c->rq, s), false;
				}
				c->out.n = (size_t)n, s->len -= n, s->sent += n;
			} else if (s->body.n) {
				buf_free(&c->out);
				c->out = s->body, s->sent = (int64_t)s->body.n;
				s->body = (Buf){0};
			} else {
				answered(c->rq, s);
				end_request(c);
				c->any = true, c->since = c->moved = now;
				if (c->out.cap > 2 * CHUNK) buf_free(&c->out);
				if (c->keep) {
					c->state = READ_HEAD;
					break;
				}
				if (c->st) return false; // stream_close sends the FIN
				net_end(c->s);
				c->state = LINGER;
				break;
			}
		}
		if (c->state == SENDING && since(now, c->moved) > STALL_MS) return answered(c->rq, s), false;
	}
	return true;
}

// ---- listeners and the loop ----

typedef struct { int s, port; bool wanted; uint64_t retry; } Listener;
#ifdef HI_TEST
enum { MAX_LISTEN = 17 };
#else
enum { MAX_LISTEN = 9 };
#endif
static Listener listeners[MAX_LISTEN];
static bool changed = true;
static uint64_t beat;
static const char *restart_network;
char lan_address[20];

void server_init(void) { beat = plat_ms(); }
void server_changed(void) { __atomic_store_n(&changed, true, __ATOMIC_RELEASE); }
uint64_t server_beat(void) { return __atomic_load_n(&beat, __ATOMIC_ACQUIRE); }
void server_restart_network(const char *why) { __atomic_store_n(&restart_network, why, __ATOMIC_RELEASE); }

static void sync_listeners(void) {
	int ports[MAX_LISTEN], n = lan_ports(ports, MAX_LISTEN);
	for (int i = 0; i < MAX_LISTEN; i++) {
		Listener *l = &listeners[i];
		if (!l->port) continue;
		bool keep = false;
		for (int k = 0; k < n; k++) keep |= ports[k] == l->port;
		if (!keep) net_shut(l->s), *l = (Listener){.s = -1};
	}
	for (int k = 0; k < n; k++) {
		int free_at = -1;
		bool have = false;
		for (int i = 0; i < MAX_LISTEN; i++) {
			if (listeners[i].port == ports[k]) have = true;
			else if (!listeners[i].port && free_at < 0) free_at = i;
		}
		if (!have && free_at >= 0) listeners[free_at] = (Listener){-1, ports[k], true, 0};
	}
}
static void open_listeners(uint64_t now) {
	for (int i = 0; i < MAX_LISTEN; i++) {
		Listener *l = &listeners[i];
		if (!l->port || l->s >= 0 || now < l->retry) continue;
		l->s = net_tcp_listen(l->port, false);
		port_state(l->port, l->s >= 0);
		if (l->s < 0) l->s = -1, l->retry = now + 10000;
	}
}

static void drop_all(void) {
	for (int i = nconns; i--;) {
		Conn *c = conns[i];
		if (c->st) continue; // the tunnel ends those itself
		if (c->working) c->gone = true, net_shut(c->s), c->s = -1;
		else conn_free(i);
	}
	for (int i = 0; i < MAX_LISTEN; i++) if (listeners[i].port && listeners[i].s >= 0) net_shut(listeners[i].s), listeners[i].s = -1, listeners[i].retry = 0;
}

void server_run(void) {
	for (int i = 0; i < MAX_LISTEN; i++) listeners[i].s = -1;
	for (;;) {
		uint64_t now = plat_ms();
		__atomic_store_n(&beat, now, __ATOMIC_RELEASE);

		const char *why = __atomic_exchange_n(&restart_network, NULL, __ATOMIC_ACQ_REL);
		if (why || !*lan_address) {
			if (why) log_event("restarting the network: %s", why);
			drop_all();
			*lan_address = 0;
			tunnel_lost("the network restarts");
			ftp_pause(true); // closes its sockets, too
			net_down();
			char ip[20];
			// Without a router this can take long, which must not alarm the watchdog.
			for (int wait = 2000;; wait = MIN(wait * 2, 30000)) {
				__atomic_store_n(&beat, plat_ms() + 10 * 60 * 1000, __ATOMIC_RELEASE);
				if (net_up(ip, sizeof ip)) break;
				plat_sleep(wait);
			}
			snprintf(lan_address, sizeof lan_address, "%s", ip);
			log_event("online as %s", ip);
			ftp_pause(false);
			server_heard = now = plat_ms();
		}
		if (__atomic_exchange_n(&changed, false, __ATOMIC_ACQ_REL)) sync_listeners();
		open_listeners(now);

		NetPoll p[MAX_LISTEN + 1 + MAX_CONNS];
		int n = 0;
		bool busy = tunnel_busy();
		for (int i = 0; i < MAX_LISTEN; i++) p[n++] = (NetPoll){.s = listeners[i].port ? listeners[i].s : -1, .in = true};
		p[n].s = -1;
		tunnel_poll(&p[n++]);
		int had = nconns;
		for (int i = 0; i < had; i++) {
			Conn *c = conns[i];
			bool reading = c->state == READ_HEAD || c->state == READ_BODY || c->state == LINGER;
			p[n] = (NetPoll){.s = c->st || c->working ? -1 : c->s, .in = reading, .out = c->state == SENDING || pending(c)};
			n++;
		}
		net_wait(p, n, busy ? 0 : work_waiting ? 2 : 100);

		now = plat_ms();
		tunnel_step(&p[MAX_LISTEN]);
		for (int i = 0; i < had; i++) {
			NetPoll *q = &p[MAX_LISTEN + 1 + i];
			Conn *c = conns[i];
			c->rin = c->st || q->rin || q->bad;
		}
		for (int i = nconns; i--;) {
			Conn *c = conns[i];
			if (!step(c, now)) {
				if (c->working) c->gone = true;
				else conn_free(i);
			}
		}
		if (nconns > 1) { // so that everyone gets to be first at the tunnel
			Conn *c = conns[0];
			memmove(conns, conns + 1, sizeof *conns * (size_t)(nconns - 1));
			conns[nconns - 1] = c;
		}
		for (int i = 0; i < MAX_LISTEN; i++) {
			if (p[i].bad && listeners[i].s >= 0) { net_shut(listeners[i].s), listeners[i].s = -1; continue; }
			for (int k = 0; p[i].rin && k < 4; k++) {
				uint32_t ip = 0;
				int s = net_tcp_accept(listeners[i].s, &ip);
				if (s == NET_AGAIN) break;
				if (s < 0) { // broken for good, or no socket is left; both pass
					if (net_open() < VISITOR_SOCKETS) net_shut(listeners[i].s), listeners[i].s = -1, listeners[i].retry = now + 1000;
					break;
				}
				server_heard = now;
				if (net_open() > VISITOR_SOCKETS || !conn_new(s, NULL, ip, listeners[i].port)) {
					// Make room by ending one that only waits for its next request.
					int idle = -1;
					for (int j = 0; j < nconns; j++) if (conns[j]->s >= 0 && conns[j]->state == READ_HEAD && conns[j]->any && !conns[j]->in.n) idle = j;
					if (idle >= 0) conn_free(idle);
					if (idle < 0 || !conn_new(s, NULL, ip, listeners[i].port)) net_shut(s);
				}
			}
		}
	}
}
