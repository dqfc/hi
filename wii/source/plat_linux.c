#ifndef GEKKO
// Linux, for testing.

#include "plat.h"
#include "log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

bool fold_names = false;
const char *card_root = "";

uint64_t plat_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static bool known;
time_t plat_time(void) { return time(NULL); }
void plat_set_time(time_t t) { (void)t; known = true; }
bool plat_time_known(void) { return known; }
int plat_clock_zone(void) { return 0; }
void plat_sleep(int ms) { usleep((useconds_t)ms * 1000); }

void mutex_init(Mutex *m) { pthread_mutex_init(m, NULL); }
void mutex_lock(Mutex *m) { pthread_mutex_lock(m); }
void mutex_unlock(Mutex *m) { pthread_mutex_unlock(m); }
void cond_init(Cond *c) { pthread_cond_init(c, NULL); }
void cond_wake(Cond *c) { pthread_cond_broadcast(c); }
void cond_wait(Cond *c, Mutex *m, int ms) {
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_sec += ms / 1000, t.tv_nsec += ms % 1000 * 1000000L;
	if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000;
	pthread_cond_timedwait(c, m, &t);
}
void thread_start(void *(*f)(void *), void *arg, size_t stack, int prio) {
	(void)prio;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setstacksize(&a, MAX(stack, 262144) * 2); // sanitizers need more
	pthread_t t;
	if (pthread_create(&t, &a, f, arg)) plat_die("no thread");
	pthread_detach(t);
}

static atomic_int open_count;
int net_open(void) { return open_count; }
static bool offline;
bool net_up(char *ip, size_t n) { offline = false; snprintf(ip, n, "127.0.0.1"); return true; }
void net_down(void) { offline = true; }
uint32_t net_ip(void) { return offline ? 0 : 0x7F000001; }

static int take(int s) {
	if (s < 0) return NET_ERR;
	if (open_count >= MAX_SOCKETS) return close(s), NET_ERR; // as on the Wii
	open_count++;
	fcntl(s, F_SETFL, O_NONBLOCK);
	fcntl(s, F_SETFD, FD_CLOEXEC);
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	return s;
}
static struct sockaddr_in at(uint32_t ip, int port) {
	return (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(ip)};
}
int net_tcp_listen(int port, bool loopback) {
	int s = take(socket(AF_INET, SOCK_STREAM, 0));
	if (s < 0) return s;
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = at(loopback ? 0x7F000001 : 0, port);
	if (bind(s, (void *)&a, sizeof a) || listen(s, 8)) return net_shut(s), NET_ERR;
	return s;
}
int net_tcp_accept(int l, uint32_t *ip) {
	struct sockaddr_in a = {0};
	socklen_t n = sizeof a;
	int s = accept(l, (void *)&a, &n);
	if (s < 0) return errno == EAGAIN ? NET_AGAIN : NET_ERR;
	*ip = ntohl(a.sin_addr.s_addr);
	return take(s);
}
int net_tcp_connect(uint32_t ip, int port, int ms) {
	int s = take(socket(AF_INET, SOCK_STREAM, 0));
	if (s < 0) return s;
	struct sockaddr_in a = at(ip, port);
	if (connect(s, (void *)&a, sizeof a) == 0) return s;
	struct pollfd p = {s, POLLOUT, 0};
	int e = 0;
	socklen_t n = sizeof e;
	if (errno != EINPROGRESS || poll(&p, 1, ms) != 1 || getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &n) || e) return net_shut(s), NET_ERR;
	return s;
}
int net_udp(void) { return take(socket(AF_INET, SOCK_DGRAM, 0)); }
int net_udp_send(int s, uint32_t ip, int port, const void *d, int n) {
	struct sockaddr_in a = at(ip, port);
	return (int)sendto(s, d, (size_t)n, 0, (void *)&a, sizeof a);
}
int net_get(int s, void *p, int n) {
	ssize_t r = recv(s, p, (size_t)n, 0);
	return r >= 0 ? (int)r : errno == EAGAIN || errno == EINTR ? NET_AGAIN : NET_ERR;
}
int net_put(int s, const void *p, int n) {
	ssize_t r = send(s, p, (size_t)n, MSG_NOSIGNAL);
	return r >= 0 ? (int)r : errno == EAGAIN || errno == EINTR ? NET_AGAIN : NET_ERR;
}
void net_end(int s) { shutdown(s, SHUT_WR); }
void net_shut(int s) { if (s >= 0) close(s), open_count--; }
int net_wait(NetPoll *p, int n, int ms) {
	struct pollfd f[64];
	for (int i = 0; i < n; i++) f[i] = (struct pollfd){p[i].s, (short)((p[i].in ? POLLIN : 0) | (p[i].out ? POLLOUT : 0)), 0};
	int r = poll(f, (nfds_t)n, ms);
	for (int i = 0; i < n; i++) {
		int e = r > 0 && p[i].s >= 0 ? f[i].revents : 0;
		p[i].rin = e & (POLLIN | POLLHUP | POLLERR), p[i].rout = e & (POLLOUT | POLLERR), p[i].bad = e & POLLNVAL;
	}
	return r;
}
uint32_t net_lookup(const char *host) {
	struct in_addr a;
	if (inet_aton(host, &a)) return ntohl(a.s_addr);
	struct addrinfo h = {.ai_family = AF_INET}, *r;
	if (getaddrinfo(host, NULL, &h, &r)) return 0;
	uint32_t ip = ntohl(((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr);
	freeaddrinfo(r);
	return ip;
}
int net_port_of(int s) {
	struct sockaddr_in a;
	socklen_t n = sizeof a;
	return getsockname(s, (void *)&a, &n) ? 0 : ntohs(a.sin_port);
}

void plat_random(void *p, size_t n) { if (getrandom(p, n, 0) != (ssize_t)n) abort(); }
void plat_die(const char *f, ...) {
	va_list a;
	va_start(a, f);
	vfprintf(stderr, f, a);
	va_end(a);
	fputc('\n', stderr);
	abort();
}
void plat_restart(const char *why) { fprintf(stderr, "restart: %s\n", why); exit(42); }
void plat_reboot(void) { exit(43); }
bool plat_card(void) { struct stat st; return stat(*card_root ? card_root : "/", &st) == 0; }
bool plat_space(uint64_t *f, uint64_t *t) {
	struct statvfs v;
	if (statvfs(card_root, &v)) return false;
	*f = (uint64_t)v.f_bavail * v.f_frsize, *t = (uint64_t)v.f_blocks * v.f_frsize;
	return true;
}
size_t plat_memory_free(void) { return 0; }
void *plat_arena(size_t *n) { static void *a; *n = 16 << 20; return a ? a : (a = xmalloc(*n)); }
#endif
