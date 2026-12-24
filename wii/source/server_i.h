// Between the server and the tunnel.
#pragma once
#include "http.h"
#include "plat.h"

// Streams behave like sockets: 0 at the end, NET_AGAIN, NET_ERR.
struct Stream {
	uint32_t id;
	char domain[100];
	uint32_t window;      // how much we may send
	uint32_t taken;       // read by us since the last window update
	Buf in; size_t in_at; // received
	bool acked, fin_in, fin_out, reset, named, abort;
	Conn *conn;
	uint64_t since;
	Stream *next;
};
int stream_get(Stream *st, void *p, int n);
int stream_put(Stream *st, const void *p, int n);
void stream_end(Stream *st);   // sends FIN
void stream_close(Stream *st); // st is gone afterwards

void tunnel_poll(NetPoll *p);        // fills in p, or sets s to -1
void tunnel_step(const NetPoll *p);  // reads and writes; accepts streams
void conn_orphan(Conn *c);           // its stream is gone
bool tunnel_busy(void);              // there is more to do at once
