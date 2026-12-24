// HTTP/1.1 for visitors, over TCP and over streams of the hi tunnel alike.
//
// One thread owns all sockets and never waits for anything else. What may take
// time, which is making the answer, runs on worker threads.
#pragma once
#include "fs.h"
#include "util.h"

typedef struct Header { const char *name, *value; struct Header *next; } Header;
typedef struct Site Site;

typedef struct {
	Pool pool; // lives as long as the request
	const char *method, *target, *proto, *host;
	const char *path;           // decoded
	const char *rawpath, *query; // as sent, query without ?
	Header *headers;
	uint32_t ip;     // 0 for visitors from the hi network
	bool tunnel;     // came from the hi network
	Site *site;      // NULL for the dashboard
	char *body; size_t body_len;
	int body_error;  // 413 or 400 if the body could not be read
	File *upload; bool upload_failed; int64_t upload_size; // for PLAN_UPLOAD
	const char *upload_tmp, *upload_to;
	uint64_t start; time_t when;
} Request;

typedef struct {
	int status;
	Header *headers;
	Buf body;
	File *file; int64_t off, len; // instead of body
	bool head;           // no body is sent
	const char *reason;  // why it failed, for the log
	const char *user;
	bool quiet;          // not logged
	int64_t sent;
} Response;

const char *rq_get(const Request *r, const char *name);        // "" if missing; repeated ones are joined
const char *rs_get(const Response *r, const char *name);       // "" if missing
void rs_set(Request *q, Response *r, const char *name, const char *value);
void rs_add(Request *q, Response *r, const char *name, const char *value);
void rs_del(Response *r, const char *name);
const char *status_text(int status);
void http_date(char out[40], time_t t);
time_t http_parse_date(const char *s); // -1 if malformed

// parse_request reads the head of a request, without the empty line at its end.
// It returns 0, or the status to refuse it with.
int parse_request(Request *r, char *head);

// query_get returns a value of a query or form, decoded, or NULL.
char *form_get(Pool *p, const char *form, const char *name);

// What to do with the body of a request, asked once its head is there.
typedef enum { PLAN_IGNORE, PLAN_READ, PLAN_UPLOAD } Plan;
Plan plan_for(Request *r, size_t *max);
void answer(Request *r, Response *s);         // on a worker
void answered(Request *r, Response *s);       // after sending; writes the log

// ---- the server ----
typedef struct Conn Conn;
typedef struct Stream Stream;
void server_init(void);
void server_run(void);              // the network thread; never returns
void server_changed(void);          // ports or settings changed
uint64_t server_beat(void);         // when the network thread last went round
bool server_add_stream(Stream *st); // called by the tunnel; false if too busy
int server_visitors(void);
void server_restart_network(const char *why);
extern uint64_t server_requests, server_bytes, server_heard; // heard: when anything last arrived
extern char lan_address[20];        // "" while offline

// ---- workers ----
void work_init(void);
void work_push(void (*run)(void *), void *arg);
bool work_stuck(void); // a job has been running for far too long
