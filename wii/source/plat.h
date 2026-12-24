// What differs between the Wii and Linux. Linux is only used for testing.
#pragma once
#include "util.h"
#include <stdio.h>

// ---- time ----
uint64_t plat_ms(void);             // since start, never jumps
// since is how long ago something was. It may be a little newer than now, which was
// read earlier, and must not look very old then.
static inline uint64_t since(uint64_t now, uint64_t then) { return now > then ? now - then : 0; }
time_t plat_time(void);             // UTC, corrected by plat_set_time
void plat_set_time(time_t utc);
bool plat_time_known(void);         // whether plat_set_time was called
int plat_clock_zone(void);          // by how many minutes the clock on the wall is ahead of UTC, once that is known
void plat_sleep(int ms);

// ---- threads ----
#ifdef GEKKO
#include <gctypes.h>
#include <ogc/mutex.h>
#include <ogc/cond.h>
typedef mutex_t Mutex;
typedef cond_t Cond;
#else
#include <pthread.h>
typedef pthread_mutex_t Mutex;
typedef pthread_cond_t Cond;
#endif
void mutex_init(Mutex *m);
void mutex_lock(Mutex *m);
void mutex_unlock(Mutex *m);
void cond_init(Cond *c);
void cond_wait(Cond *c, Mutex *m, int ms); // may return early
void cond_wake(Cond *c);                   // everyone
enum { PRIO_WORK = 40, PRIO_NET = 60, PRIO_WATCH = 90 };
void thread_start(void *(*f)(void *), void *arg, size_t stack, int prio);

// ---- network ----
// IOS, the Wii's system, has 24 sockets for the whole program. All of ours are
// counted, and new visitors are refused while the last ones are kept for the
// tunnel and for calls to the central server.
enum { NET_AGAIN = -1, NET_ERR = -2 };
enum { MAX_SOCKETS = 24, VISITOR_SOCKETS = 19 };
typedef struct { int s; bool in, out; bool rin, rout, bad; } NetPoll; // s < 0 is skipped

bool net_up(char *ip, size_t n); // blocks while connecting; fills in our address
void net_down(void);
uint32_t net_ip(void);           // ours, 0 while offline
int net_open(void);              // number of sockets in use
int net_tcp_listen(int port, bool loopback);
int net_tcp_accept(int l, uint32_t *ip);              // NET_AGAIN if nobody waits
int net_tcp_connect(uint32_t ip, int port, int ms);   // blocks up to ms
int net_udp(void);
int net_udp_send(int s, uint32_t ip, int port, const void *d, int n);
int net_get(int s, void *p, int n);       // 0 at the end, or NET_AGAIN, NET_ERR
int net_put(int s, const void *p, int n);
void net_end(int s);                      // sends FIN but keeps reading
void net_shut(int s);                     // closes
int net_wait(NetPoll *p, int n, int ms);
uint32_t net_lookup(const char *host);    // blocks; 0 if unknown
int net_port_of(int s);                   // the local port

// ---- system ----
void plat_random(void *p, size_t n);
void plat_die(const char *f, ...) PRINTF(1, 2) __attribute__((noreturn)); // logs and restarts
void plat_restart(const char *why) __attribute__((noreturn));
void plat_reboot(void) __attribute__((noreturn));
bool plat_card(void);                   // whether the card is there; tries to mount it
bool plat_space(uint64_t *free, uint64_t *total);
size_t plat_memory_free(void);
void *plat_arena(size_t *n);            // the memory that JavaScript pages use
extern bool fold_names;                 // whether file names ignore case, as on FAT
extern const char *card_root;           // "sd:", without a slash at the end
