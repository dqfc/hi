#include "fs.h"
#include "config.h"
#include "log.h"
#include "plat.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

// FAT keeps the time of the clock on the wall.
#ifdef GEKKO
#define FAT_ZONE (zone_minutes * 60)
#else
#define FAT_ZONE 0
#endif

char base_path[256];
static char private_path[280];
const char *base_dir(void) { return base_path; }
const char *private_dir(void) { return private_path; }

struct File { int fd; bool write; char *path; File *next; };
static File *files;
static int count;
static Mutex mu;
static Cond changed;

void fs_init(void) {
	mutex_init(&mu);
	cond_init(&changed);
	snprintf(private_path, sizeof private_path, "%s/private", base_path);
}
int fs_open_count(void) { return count; }
bool fs_writing(void) {
	mutex_lock(&mu);
	bool w = false;
	for (File *f = files; f; f = f->next) w |= f->write;
	mutex_unlock(&mu);
	return w;
}

// FAT ignores case, also of letters outside of ASCII, and two of those are the
// same as an ASCII one: a dotted or dotless i, the long s and the Kelvin sign.
static uint32_t fold(uint32_t r) {
	if (r >= 'A' && r <= 'Z') return r + 32;
	if (r == 0x130 || r == 0x131) return 'i';
	if (r == 0x17F) return 's';
	if (r == 0x212A) return 'k';
	return r;
}
static bool same_n(const char *a, size_t an, const char *b, size_t bn) {
	if (!fold_names) return an == bn && !memcmp(a, b, an);
	uint32_t x, y;
	while (an && bn) {
		int i = utf8_next(a, an, &x), j = utf8_next(b, bn, &y);
		if (fold(x) != fold(y)) return false;
		a += i, an -= (size_t)i, b += j, bn -= (size_t)j;
	}
	return an == bn;
}
bool same_name(const char *a, const char *b) { return same_n(a, strlen(a), b, strlen(b)); }

bool good_name(const char *s) {
	size_t n = strlen(s);
	if (!n || n > 200 || !strcmp(s, ".") || !strcmp(s, "..") || strchr(s, '/')) return false;
	if (!fold_names) return true;
	if (strpbrk(s, "\\:*?\"<>|") || s[n - 1] == '.' || s[n - 1] == ' ' || !utf8_ok(s, n)) return false;
	for (size_t i = 0; i < n; i++) if ((uint8_t)s[i] < 32 || s[i] == 127) return false;
	return true;
}

// in_use says whether a path, or something below it, is open.
static bool in_use(const char *path, bool writers_only) {
	size_t n = strlen(path);
	for (File *f = files; f; f = f->next) {
		if (writers_only && !f->write) continue;
		size_t m = strlen(f->path);
		if (m >= n && (m == n || f->path[n] == '/') && same_n(f->path, n, path, n)) return true;
	}
	return false;
}
// wait_free is called with mu held.
static bool wait_free(const char *path, bool writers_only) {
	uint64_t until = plat_ms() + 4000;
	while (in_use(path, writers_only)) {
		if (plat_ms() >= until) return errno = EBUSY, false;
		cond_wait(&changed, &mu, 200);
	}
	return true;
}

bool fs_stat(const char *path, FsInfo *o) {
	struct stat st;
	if (stat(path, &st)) return false;
	*o = (FsInfo){S_ISDIR(st.st_mode), S_ISREG(st.st_mode), S_ISDIR(st.st_mode) ? 0 : (int64_t)st.st_size, st.st_mtime - FAT_ZONE};
	return true;
}

File *fs_open(const char *path, int how) {
	bool w = how != FS_READ;
	mutex_lock(&mu);
	File *f = NULL;
	if (wait_free(path, !w)) {
		int flags = how == FS_READ ? O_RDONLY : how == FS_WRITE ? O_WRONLY | O_CREAT | O_TRUNC : how == FS_UPDATE ? O_WRONLY : O_WRONLY | O_CREAT | O_APPEND;
		int fd = open(path, flags, 0666);
		if (fd >= 0) {
			f = xmalloc(sizeof *f);
			*f = (File){fd, w, xstrdup(path), files};
			files = f, count++;
		}
	}
	mutex_unlock(&mu);
	return f;
}
int fs_read(File *f, void *p, int n) { return (int)read(f->fd, p, (size_t)n); }
bool fs_write(File *f, const void *p, size_t n) {
	const char *c = p;
	while (n) {
		ssize_t r = write(f->fd, c, MIN(n, 65536));
		if (r <= 0) return false;
		c += r, n -= (size_t)r;
	}
	return true;
}
bool fs_seek(File *f, int64_t at) { return lseek(f->fd, (off_t)at, SEEK_SET) == (off_t)at; }
bool fs_close(File *f) {
	mutex_lock(&mu);
	bool ok = close(f->fd) == 0;
	for (File **p = &files; *p; p = &(*p)->next) if (*p == f) { *p = f->next; break; }
	count--;
	cond_wake(&changed);
	mutex_unlock(&mu);
	free(f->path), free(f);
	return ok;
}

bool fs_remove(const char *path) {
	mutex_lock(&mu);
	struct stat st;
	bool ok = wait_free(path, false) && stat(path, &st) == 0 && (S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path)) == 0;
	mutex_unlock(&mu);
	return ok;
}
bool fs_remove_all(const char *path, int depth) {
	FsInfo st;
	if (depth > 24 || !fs_stat(path, &st)) return false;
	while (st.dir) {
		Pool p = {0};
		FsEntry *e;
		int n = fs_list(&p, path, &e);
		bool ok = n >= 0;
		for (int i = 0; ok && i < n; i++) ok = fs_remove_all(pool_fmt(&p, "%s/%s", path, e[i].name), depth + 1);
		pool_free(&p);
		if (!ok) return false;
		if (n < FS_LIST) break;
	}
	return fs_remove(path);
}
bool fs_rename(const char *a, const char *b) {
	mutex_lock(&mu);
	struct stat x, y;
	bool ok = wait_free(a, false) && wait_free(b, false);
	if (ok && stat(b, &y) == 0 && !(stat(a, &x) == 0 && same_name(a, b))) errno = EEXIST, ok = false; // only the case may change
	ok = ok && rename(a, b) == 0;
	mutex_unlock(&mu);
	return ok;
}
bool fs_replace(const char *a, const char *b) {
	mutex_lock(&mu);
	struct stat st;
	bool ok = wait_free(a, false) && wait_free(b, false) && stat(a, &st) == 0;
	if (ok && stat(b, &st) == 0) {
		if (S_ISDIR(st.st_mode)) errno = EISDIR, ok = false;
		else ok = unlink(b) == 0;
	}
	ok = ok && rename(a, b) == 0;
	mutex_unlock(&mu);
	return ok;
}
bool fs_mkdir(const char *path) { return mkdir(path, 0777) == 0; }
bool fs_mkdirs(Pool *p, const char *path) {
	char *s = pool_dup(p, path);
	FsInfo st;
	if (fs_stat(path, &st)) return st.dir;
	for (char *c = strchr(s + strlen(card_root) + 1, '/'); c; c = strchr(c + 1, '/')) {
		*c = 0;
		if (!fs_stat(s, &st)) fs_mkdir(s);
		*c = '/';
	}
	return fs_mkdir(s);
}

// libfat writes ~ as U+203E, a line at the top.
static char *real_name(Pool *p, const char *n) {
	char *r = pool_dup(p, n), *o = r;
	for (const char *s = r; *s;) {
		if (fold_names && !strncmp(s, "\xE2\x80\xBE", 3)) *o++ = '~', s += 3;
		else *o++ = *s++;
	}
	*o = 0;
	return r;
}

int fs_list(Pool *p, const char *path, FsEntry **out) {
	DIR *d = opendir(path);
	if (!d) return -1;
	int n = 0, cap = 0;
	FsEntry *e = NULL;
	for (struct dirent *x; n < FS_LIST && (x = readdir(d));) {
		if (!strcmp(x->d_name, ".") || !strcmp(x->d_name, "..")) continue;
		if (n == cap) {
			FsEntry *m = pool_alloc(p, sizeof *m * (size_t)(cap = cap ? cap * 2 : 32));
			if (n) memcpy(m, e, sizeof *m * (size_t)n);
			e = m;
		}
		e[n++] = (FsEntry){.name = real_name(p, x->d_name)};
	}
	closedir(d);
	// Asked for afterwards, since libfat is slower when both are mixed.
	Buf b = {0};
	int k = 0;
	for (int i = 0; i < n; i++) {
		b.n = 0;
		buf_fmt(&b, "%s/%s", path, e[i].name);
		if (fs_stat(b.p, &e[i].info)) e[k++] = e[i];
	}
	buf_free(&b);
	*out = e;
	return k;
}
bool fs_lists(const char *dir, const char *name, bool exact) {
	DIR *d = opendir(dir);
	if (!d) return false;
	Pool p = {0};
	bool found = false;
	for (struct dirent *x; !found && (x = readdir(d));) {
		char *n = real_name(&p, x->d_name);
		found = exact ? !strcmp(n, name) : same_name(n, name);
	}
	closedir(d);
	pool_free(&p);
	return found;
}
// inside says whether path is, or is below, dir.
static bool inside(const char *dir, const char *path) {
	for (const char *a = path, *b = dir;;) { // part by part, since the folded lengths may differ
		a += strspn(a, "/"), b += strspn(b, "/");
		if (!*b) return true;
		size_t i = strcspn(a, "/"), k = strcspn(b, "/");
		if (!i || !same_n(a, i, b, k)) return false;
		a += i, b += k;
	}
}
bool fs_private(const char *path) { return inside(private_path, path); }
char *fs_user_path(Pool *p, const char *path, bool change, const char **why) {
	config_lock();
	const char *root = cfg.whole_card ? card_root : base_path;
	config_unlock();
	char *clean = path_clean(p, path);
	for (char *s = pool_dup(p, clean + 1), *next; s && *s; s = next) {
		if ((next = strchr(s, '/'))) *next++ = 0;
		if (!good_name(s)) return *why = "This name cannot be used on the card.", NULL;
	}
	char *full = strcmp(clean, "/") ? pool_fmt(p, "%s%s", root, clean) : pool_dup(p, *root ? root : "/");
	if (fs_private(full)) return *why = "This folder holds the settings and is not shown.", NULL;
	if (change && (!strcmp(clean, "/") || inside(full, private_path))) return *why = "The settings are inside of this folder, so it has to stay.", NULL;
	return full;
}
char *fs_temp_name(Pool *p, const char *dir) {
	static unsigned count;
	static uint32_t start;
	mutex_lock(&mu);
	if (!start) plat_random(&start, sizeof start), start |= 1;
	unsigned n = ++count;
	mutex_unlock(&mu);
	return pool_fmt(p, "%s/%08x-%u.upload", dir, (unsigned)start, n);
}
bool fs_alias(const char *s) {
	uint32_t r;
	for (size_t n = strlen(s); n;) {
		int i = utf8_next(s, n, &r);
		if (r >= 0x80 && fold(r) != r) return true;
		s += i, n -= (size_t)i;
	}
	return false;
}
#ifdef GEKKO
#include <sys/iosupport.h>
// libfat can set times but does not offer it, so this calls the part below it: its
// file system is 12 bytes into the data of the device. (libogc 3.2.1, libfat with FatFs)
extern int f_utime(void *fs, const char *path, const void *info);
bool fs_set_mtime(const char *path, time_t t) {
	const devoptab_t *d = GetDeviceOpTab(path);
	const char *colon = strchr(path, ':');
	if (!d || !d->deviceData || !colon) return false;
	struct tm m;
	t += FAT_ZONE;
	gmtime_r(&t, &m);
	if (m.tm_year < 80 || m.tm_year > 80 + 127) return false;
	struct { uint64_t size; uint16_t date, time; uint8_t more[300]; } info = {0};
	info.date = (uint16_t)((m.tm_year - 80) << 9 | (m.tm_mon + 1) << 5 | m.tm_mday);
	info.time = (uint16_t)(m.tm_hour << 11 | m.tm_min << 5 | m.tm_sec / 2);
	return f_utime((char *)d->deviceData + 12, colon + 1, &info) == 0;
}
#else
bool fs_set_mtime(const char *path, time_t t) {
	struct timeval u[2] = {{.tv_sec = t}, {.tv_sec = t}};
	return utimes(path, u) == 0;
}
#endif

char *fs_read_all(Pool *p, const char *path, size_t max, size_t *n) {
	FsInfo st;
	if (!fs_stat(path, &st)) return NULL;
	if (!st.regular || (uint64_t)st.size > max) return errno = EFBIG, NULL;
	File *f = fs_open(path, FS_READ);
	if (!f) return NULL;
	char *r = pool_alloc(p, (size_t)st.size + 1);
	size_t k = 0;
	for (int got; k < (size_t)st.size; k += (size_t)got) {
		got = fs_read(f, r + k, (int)MIN((size_t)st.size - k, 65536));
		if (got < 0) { fs_close(f); return errno = EIO, NULL; }
		if (!got) break;
	}
	fs_close(f);
	r[k] = 0;
	if (n) *n = k;
	return r;
}
bool fs_save(const char *path, const void *d, size_t n) {
	Pool p = {0};
	char *tmp = pool_fmt(&p, "%s.new", path);
	File *f = fs_open(tmp, FS_WRITE);
	bool ok = f && fs_write(f, d, n);
	if (f && !fs_close(f)) ok = false;
	ok = ok && fs_replace(tmp, path);
	pool_free(&p);
	return ok;
}
char *fs_load(Pool *p, const char *path, size_t max, size_t *n) {
	FsInfo st;
	char *tmp = pool_fmt(p, "%s.new", path);
	// The old file is only deleted once the new one is complete.
	if (!fs_stat(path, &st) && errno == ENOENT && fs_stat(tmp, &st)) fs_replace(tmp, path);
	return fs_read_all(p, path, max, n);
}
