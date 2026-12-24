// The list of sites, and who answers which address: hosting.go of hi-host.
#include "hosting.h"
#include "config.h"
#include "log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static Site *sites[MAX_SITES];
static int nsites;
static Mutex mu; // taken after the lock of the settings, if both are needed

void host_init(void) { mutex_init(&mu), script_init(); }

static Site *new_site(const char *dir, int port) {
	Site *s = xcalloc(sizeof *s);
	s->refs = 1, s->port = port, s->lan = true;
	snprintf(s->dir, sizeof s->dir, "%s", dir);
	mutex_init(&s->mu);
	s->data = data_for(dir);
	return s;
}
void site_unref(Site *s) {
	if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) return;
	for (Cached *c = s->cache, *next; c; c = next) next = c->next, htaccess_free(c->h), free(c->key), free(c);
#ifdef GEKKO
	LWP_MutexDestroy(s->mu);
#endif
	free(s);
}
int site_port(const Site *s) { return s->port; }
static int find(int port) {
	for (int i = 0; i < nsites; i++) if (sites[i]->port == port) return i;
	return -1;
}

bool route(const char *domain, int port, Site **out) {
	*out = NULL;
	config_lock();
	bool ok = true, on = cfg.host_on;
	int web = cfg.web_port;
	if (domain) {
		ok = false;
		if (cfg.dash_public && ieq(domain, cfg.dash_domain)) { config_unlock(); return true; }
		for (int i = 0; i < cfg.nforwards && !ok; i++) if (ieq(cfg.forwards[i].domain, domain) && !cfg.forwards[i].paused) port = cfg.forwards[i].port, ok = true;
	}
	config_unlock();
	if (!ok) return false;
	if (port == web) return true;
	if (!on) return false;
	mutex_lock(&mu);
	int i = find(port);
	if (i >= 0 && !sites[i]->stopped && (domain || sites[i]->lan)) {
		*out = sites[i];
		__atomic_add_fetch(&sites[i]->refs, 1, __ATOMIC_ACQ_REL);
	}
	mutex_unlock(&mu);
	return *out;
}

int lan_ports(int *out, int max) {
	config_lock();
	int n = 0;
	bool on = cfg.host_on;
	out[n++] = cfg.web_port;
	config_unlock();
	mutex_lock(&mu);
	for (int i = 0; on && i < nsites && n < max; i++) if (!sites[i]->stopped && sites[i]->lan) out[n++] = sites[i]->port;
	mutex_unlock(&mu);
	return n;
}
void port_state(int port, bool ok) {
	mutex_lock(&mu);
	int i = find(port);
	if (i >= 0) sites[i]->listen_failed = !ok;
	mutex_unlock(&mu);
}

int host_list(SiteInfo *out, int max) {
	mutex_lock(&mu);
	int n = MIN(nsites, max);
	for (int i = 0; i < n; i++) {
		Site *s = sites[i];
		out[i] = (SiteInfo){.port = s->port, .stopped = s->stopped, .scripts = s->scripts, .lan = s->lan, .listen_failed = s->listen_failed};
		memcpy(out[i].dir, s->dir, sizeof s->dir);
	}
	mutex_unlock(&mu);
	return n;
}
const char *host_state(Pool *p, const SiteInfo *s, bool *running) {
	FsInfo st;
	config_lock();
	bool on = cfg.host_on;
	config_unlock();
	*running = on && !s->stopped;
	if (!*running) return "Stopped";
	if (!fs_stat(s->dir, &st)) return "Running, but the folder is missing";
	if (s->lan && s->listen_failed) return pool_fmt(p, "Running, but port %d cannot be opened in your home network", s->port);
	return s->scripts ? "Running, with scripts" : "Running";
}

static const char *saved(void) {
	server_changed();
	return config_save(SAVE_HOST) ? NULL : "This works now, but the list of sites cannot be written to the card.";
}
const char *host_add(Pool *p, const char *dir, int port) {
	if (!*dir) return "Choose a folder first.";
	char *d = path_clean(p, *card_root && starts(dir, card_root) ? dir + strlen(card_root) : dir);
	d = pool_fmt(p, "%s%s", card_root, strcmp(d, "/") ? d : "");
	FsInfo st;
	if (strlen(d) >= sizeof sites[0]->dir) return "The path of the folder is too long.";
	if (!utf8_ok(d, strlen(d)) || fs_private(d)) return "This folder holds the settings and cannot be a site.";
	if (!fs_stat(*d ? d : "/", &st) || !st.dir) return pool_fmt(p, "There is no folder %s.", d);
	if (port < 1 || port > 65535) return "The port must be between 1 and 65535.";
	config_lock();
	bool taken = port == cfg.web_port || port == cfg.ftp_port;
	config_unlock();
	if (taken) return pool_fmt(p, "Port %d belongs to the dashboard or to FTP.", port);
	mutex_lock(&mu);
	const char *err = NULL;
	int i = find(port);
	if (i >= 0) err = pool_fmt(p, "Port %d already serves %s.", port, sites[i]->dir);
	else if (nsites == MAX_SITES) err = pool_fmt(p, "There can be %d sites at most.", MAX_SITES);
	else sites[nsites++] = new_site(d, port);
	mutex_unlock(&mu);
	return err ? err : saved();
}
const char *host_remove(Pool *p, int port) {
	(void)p;
	mutex_lock(&mu);
	int i = find(port);
	Site *s = i >= 0 ? sites[i] : NULL;
	if (s) memmove(sites + i, sites + i + 1, sizeof *sites * (size_t)(--nsites - i));
	mutex_unlock(&mu);
	if (!s) return NULL;
	site_unref(s);
	return saved();
}
typedef enum { RUNNING, SCRIPTS, LAN } What;
static const char *change(int port, What what, bool on) {
	mutex_lock(&mu);
	int i = find(port);
	if (i >= 0) {
		if (what == RUNNING) sites[i]->stopped = !on;
		else if (what == SCRIPTS) sites[i]->scripts = on;
		else sites[i]->lan = on;
	}
	mutex_unlock(&mu);
	return i < 0 ? "There is no such site." : saved();
}
const char *host_running(Pool *p, int port, bool on) { (void)p; return change(port, RUNNING, on); }
const char *host_scripts(Pool *p, int port, bool on) { (void)p; return change(port, SCRIPTS, on); }
const char *host_lan(Pool *p, int port, bool on) { (void)p; return change(port, LAN, on); }

static void first_site(void) {
	static const char PAGE[] = "<!DOCTYPE html>\n<html>\n<head><meta charset=\"utf-8\"><title>Hello from a Wii</title></head>\n"
		"<body style=\"font: 18px sans-serif; max-width: 34em; margin: 3em auto; padding: 0 1em\">\n<h1>Hello from a Wii</h1>\n"
		"<p>This page is <code>hi/www/index.html</code> on the card of the Wii. Change it over FTP or in the files of the dashboard.</p>\n</body>\n</html>\n";
	Pool p = {0};
	FsInfo st;
	char *dir = pool_fmt(&p, "%s/www", base_dir());
	if (!fs_stat(dir, &st) && fs_mkdirs(&p, dir)) fs_save(pool_fmt(&p, "%s/index.html", dir), PAGE, sizeof PAGE - 1);
	if (fs_stat(dir, &st)) sites[nsites++] = new_site(dir, 8080);
	pool_free(&p);
}
// host_load gets NULL the first time.
void host_load(Json *j) {
	if (!j) { first_site(); return; }
	Json *l = json_get(j, "sites");
	for (l = l ? l->child : NULL; l && nsites < MAX_SITES; l = l->next) {
		int port = (int)json_num(l, "port", 0);
		if (!*json_str(l, "dir") || strlen(json_str(l, "dir")) >= sizeof sites[0]->dir || port < 1 || port > 65535 || find(port) >= 0) continue;
		Site *s = sites[nsites++] = new_site(json_str(l, "dir"), port);
		s->stopped = json_bool(l, "stopped", false), s->scripts = json_bool(l, "scripts", false), s->lan = json_bool(l, "lan", true);
	}
}
void host_render(Buf *b) {
	mutex_lock(&mu);
	buf_str(b, "{\n  \"sites\": [");
	for (int i = 0; i < nsites; i++) {
		Site *s = sites[i];
		buf_str(b, i ? ",\n    {\"dir\": " : "\n    {\"dir\": ");
		json_quote(b, s->dir);
		buf_fmt(b, ", \"port\": %d%s%s%s}", s->port, s->stopped ? ", \"stopped\": true" : "", s->scripts ? ", \"scripts\": true" : "", s->lan ? "" : ", \"lan\": false");
	}
	buf_str(b, nsites ? "\n  ]\n}\n" : "]\n}\n");
	mutex_unlock(&mu);
}
