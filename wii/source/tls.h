// TLS to the central server, trusting its authority alone.
#pragma once
#include "util.h"
typedef struct Tls Tls;
Tls *tls_dial(Pool *p, const char *server, int ms, const char **why); // blocks
int tls_get(Tls *t, void *p, int n); // as net_get
int tls_put(Tls *t, const void *p, int n); // after NET_AGAIN, call again with the same data
bool tls_buffered(Tls *t);
int tls_socket(Tls *t);
void tls_free(Tls *t);
