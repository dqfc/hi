#include "tls.h"
#include "log.h"
#include "plat.h"
#include "ca_pem.h"

#include <stdio.h>
#include <stdlib.h>

#include "mbedtls/asn1.h"
#include "mbedtls/error.h"
#include "mbedtls/oid.h"
#include "mbedtls/ssl.h"

struct Tls {
	int s;
	uint32_t ip;
	bool permitted; // by the name constraints of the authority
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	mbedtls_x509_crt ca;
};

time_t tls_time(time_t *o) { time_t t = plat_time(); if (o) *o = t; return t; }
struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *t, struct tm *o) { return gmtime_r(t, o); }
mbedtls_ms_time_t mbedtls_ms_time(void) { return (mbedtls_ms_time_t)plat_ms(); }
static int rng(void *x, unsigned char *p, size_t n) { (void)x; plat_random(p, n); return 0; }
static int bio_put(void *x, const unsigned char *p, size_t n) {
	int r = net_put(((Tls *)x)->s, p, (int)MIN(n, 16384));
	return r == NET_AGAIN ? MBEDTLS_ERR_SSL_WANT_WRITE : r < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : r;
}
static int bio_get(void *x, unsigned char *p, size_t n) {
	int r = net_get(((Tls *)x)->s, p, (int)MIN(n, 16384));
	return r == NET_AGAIN ? MBEDTLS_ERR_SSL_WANT_READ : r < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : r;
}

// The authority may only vouch for the addresses in its name constraints, a critical
// extension that Mbed TLS does not know. Its iPAddress entries are checked here.
//   NameConstraints ::= SEQUENCE { permittedSubtrees [0] SEQUENCE OF SEQUENCE { base GeneralName } }
static int constraint(void *x, mbedtls_x509_crt const *crt, mbedtls_x509_buf const *oid, int critical, const unsigned char *p, const unsigned char *end) {
	(void)crt;
	Tls *t = x;
	static const uint8_t NC[] = {0x55, 0x1d, 0x1e};
	if (oid->len != 3 || memcmp(oid->p, NC, 3)) return critical ? MBEDTLS_ERR_X509_UNKNOWN_OID : 0;
	unsigned char *q = (unsigned char *)p;
	size_t n;
	if (mbedtls_asn1_get_tag(&q, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) return MBEDTLS_ERR_X509_INVALID_EXTENSIONS;
	if (mbedtls_asn1_get_tag(&q, end, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0)) return MBEDTLS_ERR_X509_INVALID_EXTENSIONS;
	const unsigned char *stop = q + n;
	if (stop != end) return MBEDTLS_ERR_X509_INVALID_EXTENSIONS; // excluded subtrees are not expected
	while (q < stop) {
		if (mbedtls_asn1_get_tag(&q, stop, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) return MBEDTLS_ERR_X509_INVALID_EXTENSIONS;
		const unsigned char *next = q + n;
		if (n == 10 && q[0] == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | 7) && q[1] == 8) {
			uint32_t ip = (uint32_t)q[2] << 24 | (uint32_t)q[3] << 16 | (uint32_t)q[4] << 8 | q[5];
			uint32_t mask = (uint32_t)q[6] << 24 | (uint32_t)q[7] << 16 | (uint32_t)q[8] << 8 | q[9];
			if ((t->ip & mask) == ip) t->permitted = true;
		}
		q = (unsigned char *)next;
	}
	return 0;
}

static int verify(void *x, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
	(void)x, (void)crt, (void)depth;
	// A Wii without a set clock must not be locked out. The authority is ours alone
	// and its certificates last for years, so only then are dates left aside.
	if (!plat_time_known()) *flags &= ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
	return 0;
}

static const char *explain(Pool *p, int e) {
	char t[120];
	mbedtls_strerror(e, t, sizeof t);
	return pool_fmt(p, "%s", t);
}

Tls *tls_dial(Pool *p, const char *server, int ms, const char **why) {
	uint64_t until = plat_ms() + (uint64_t)ms;
	const char *colon = strrchr(server, ':');
	long port;
	if (!colon || !parse_int(colon + 1, 1, 65535, &port)) return *why = "the address of the central server is not HOST:PORT", NULL;
	char *host = pool_dupn(p, server, (size_t)(colon - server));
	uint32_t ip = net_lookup(host);
	if (!ip) return *why = pool_fmt(p, "the name %s cannot be found", host), NULL;
	int s = net_tcp_connect(ip, (int)port, MIN(ms, 15000));
	if (s < 0) return *why = "it cannot be reached", NULL;
	Tls *t = xcalloc(sizeof *t);
	t->s = s, t->ip = ip;
	mbedtls_ssl_init(&t->ssl);
	mbedtls_ssl_config_init(&t->conf);
	mbedtls_x509_crt_init(&t->ca);
	static const int suites[] = { // ChaCha20 is much faster than AES on the Wii; servers go by the first one
		MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
		MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, 0};
	int e = mbedtls_x509_crt_parse_der_with_ext_cb(&t->ca, CA_DER, sizeof CA_DER, 1, constraint, t);
	if (!e) e = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
	mbedtls_ssl_conf_rng(&t->conf, rng, NULL);
	mbedtls_ssl_conf_ca_chain(&t->conf, &t->ca, NULL);
	mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
	mbedtls_ssl_conf_verify(&t->conf, verify, NULL);
	mbedtls_ssl_conf_ciphersuites(&t->conf, suites);
	if (!e) e = mbedtls_ssl_setup(&t->ssl, &t->conf);
	if (!e) e = mbedtls_ssl_set_hostname(&t->ssl, host);
	mbedtls_ssl_set_bio(&t->ssl, t, bio_put, bio_get, NULL);
	if (!e && !t->permitted) {
		*why = pool_fmt(p, "the hi authority may not vouch for %s", host);
		tls_free(t);
		return NULL;
	}
	while (!e && (e = mbedtls_ssl_handshake(&t->ssl))) {
		if (e != MBEDTLS_ERR_SSL_WANT_READ && e != MBEDTLS_ERR_SSL_WANT_WRITE) break;
		NetPoll q = {.s = s, .in = e == MBEDTLS_ERR_SSL_WANT_READ, .out = e == MBEDTLS_ERR_SSL_WANT_WRITE};
		uint64_t now = plat_ms();
		if (now >= until) { *why = "it does not answer"; tls_free(t); return NULL; }
		net_wait(&q, 1, (int)MIN(until - now, 500));
		e = 0;
	}
	if (e) {
		uint32_t f = mbedtls_ssl_get_verify_result(&t->ssl);
		*why = e == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ? pool_fmt(p, "its certificate is not trusted (%x)", (unsigned)f) : explain(p, e);
		tls_free(t);
		return NULL;
	}
	return t;
}
int tls_get(Tls *t, void *p, int n) {
	int r = mbedtls_ssl_read(&t->ssl, p, (size_t)n);
	if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return NET_AGAIN;
	if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == MBEDTLS_ERR_SSL_CONN_EOF) return 0;
	return r < 0 ? NET_ERR : r;
}
int tls_put(Tls *t, const void *p, int n) {
	int r = mbedtls_ssl_write(&t->ssl, p, (size_t)n);
	return r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE ? NET_AGAIN : r < 0 ? NET_ERR : r;
}
bool tls_buffered(Tls *t) { return mbedtls_ssl_check_pending(&t->ssl); }
int tls_socket(Tls *t) { return t->s; }
void tls_free(Tls *t) {
	if (!t) return;
	mbedtls_ssl_close_notify(&t->ssl);
	mbedtls_ssl_free(&t->ssl);
	mbedtls_ssl_config_free(&t->conf);
	mbedtls_x509_crt_free(&t->ca);
	net_shut(t->s);
	free(t);
}
