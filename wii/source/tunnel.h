// hi-proxy: links to an account, claims domains and carries their visitors here.
#pragma once
#include "util.h"

#ifndef DEFAULT_SERVER
#define DEFAULT_SERVER "64.181.238.236:8477"
#endif

void proxy_init(void);
void proxy_start(void);         // starts its thread
void proxy_wake(void);          // settings changed
void proxy_status(Pool *p, char **text, Json **results, char **tlds); // results: domain -> "" when online
bool proxy_connected(void);
extern uint32_t proxy_connects;

// All of these talk to the central server and may take 20 seconds. They return
// NULL if it worked, or the reason.
const char *proxy_link_start(Pool *p);
void proxy_link_ask(void);    // starts linking soon, without waiting for the network
bool proxy_link_asked(void); // and whether that is still to come
void proxy_link_state(Pool *p, char **code, char **url, char **problem); // code is NULL if none is shown
void proxy_link_cancel(void);
const char *proxy_unlink(Pool *p);
const char *proxy_check(Pool *p, const char *domain, char **answer);
const char *proxy_add(Pool *p, int port, const char *domain);
const char *proxy_remove(Pool *p, const char *domain, bool release);
const char *proxy_pause(Pool *p, const char *domain, bool paused);
const char *proxy_server(Pool *p, const char *server);
const char *proxy_new_dash_name(Pool *p);
const char *proxy_sign_in(Pool *p, const char *form, Json **who); // for hi.login

// for the server
void tunnel_lost(const char *why);
const char *parse_name(Pool *p, const char *s, char **out); // hello.hi, or why not
