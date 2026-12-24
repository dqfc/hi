// hi-host: serves folders of the card as websites, each on its own port.
#pragma once
#include "http.h"

void host_init(void);
bool route(const char *domain, int port, Site **site); // who answers; *site is NULL for the dashboard
void site_unref(Site *s);
int site_port(const Site *s);
int lan_ports(int *out, int max);   // the dashboard's comes first
void port_state(int port, bool ok);
void ftp_pause(bool pause);         // ftp.c

typedef struct { int port; char dir[256]; bool stopped, scripts, lan, listen_failed; } SiteInfo;
int host_list(SiteInfo *out, int max);
const char *host_state(Pool *p, const SiteInfo *s, bool *running);
// These return NULL if it worked, or the reason.
const char *host_add(Pool *p, const char *dir, int port);
const char *host_remove(Pool *p, int port);
const char *host_running(Pool *p, int port, bool on);
const char *host_scripts(Pool *p, int port, bool on);
const char *host_lan(Pool *p, int port, bool on);

Plan site_plan(Request *r, size_t *max);
void site_answer(Request *r, Response *s);
void log_request(Request *r, Response *s, int port);

// dash.c
void dash_init(void);
const char *login_check(uint32_t ip, const char *password); // NULL if it is right; ip 0 for the hi network
