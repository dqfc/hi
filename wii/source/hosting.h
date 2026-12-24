// Inside of hi-host. The files here follow those of hi/internal/hosting:
// htaccess.c is htaccess.go, rewrite.c rewrite.go, access.c access.go,
// site.c files.go, pages.go and log.go, script.c script.go and template.go,
// signin.c signin.go and data.go.
#pragma once
#include "host.h"
#include "http.h"
#include "plat.h"

// ---- regular expressions, of JavaScript's kind ----
typedef struct Regex Regex;
Regex *re_new(Pool *p, const char *pattern, bool nocase, const char **why);
// re_match returns 1, 0, or -1 if it took too long. groups may be NULL.
int re_match(Pool *p, const Regex *r, const char *s, char ***groups, int *n);

typedef struct KV { char *k, *v; struct KV *next; } KV; // the first one counts
typedef struct { char *op, *name, *value; bool always; } HeaderOp;
typedef struct { bool modified; int64_t after; } Expiry;
typedef struct ExpiryKV { char *k; Expiry v; struct ExpiryKV *next; } ExpiryKV;
typedef struct { int status; char *prefix; Regex *re; char *to; } Redirect;
typedef struct { uint8_t a[16]; int bits; bool v4; } Net;
typedef enum { RQ_ALL, RQ_ANY, RQ_NONE, RQ_GRANTED, RQ_DENIED, RQ_VALID_USER, RQ_USER, RQ_IP } RequireKind;
typedef struct Require {
	RequireKind kind;
	bool not;
	struct Require *parts, *next;
	char **users; int nusers;
	Net *nets; int nnets;
} Require;
typedef struct { bool all; Net *nets; int n; } HostList;
typedef struct { bool allow_last; HostList allow, deny; } HostRules;

// Section is what a .htaccess file, or a <Files> part of one, sets. NULL and -1
// leave the value of the folder above.
typedef struct {
	int indexes, expires_on, satisfy_any;
	char **index; int nindex; bool has_index;
	char **ignore; int nignore;
	char *fallback;
	KV *error_docs, *types, *charsets, *encodings, *programs;
	char *default_charset, *force_type;
	HeaderOp *headers; int nheaders;
	Expiry *expires_default;
	ExpiryKV *expires_by;
	Redirect *redirects; int nredirects;
	char *auth_type, *auth_name, *auth_file;
	Require *require;
	HostRules *hosts;
} Section;
typedef struct { char *glob; Regex *re; Section s; } FileSection;

typedef struct {
	char *test;
	Regex *re;
	char *op, *operand;
	bool not, or;
} Cond_;
typedef struct {
	Cond_ *conds; int nconds;
	Regex *re;
	bool not;
	char *to;
	int status, skip;
	bool last, end, chain, again, raw, add_query, drop_query;
	char *content_type;
} Rule;
typedef struct { bool on; char *base; Rule *rules; int n; } Rewrite;

typedef struct {
	Pool pool;
	int refs;
	Section s;
	FileSection *files; int nfiles;
	Rewrite *rewrite;
	char **notes; int nnotes;
	char *err; // instead of everything else
	int64_t size; time_t changed;
} Htaccess;

typedef struct {
	Section s;
	FileSection *files; int nfiles;
	Rewrite *rewrite;
	const char *rewrite_dir;
	Htaccess *held[34]; int nheld; // until the request is over
} Settings;

// ctx is one request being answered.
typedef struct {
	Site *site;
	Request *rq;
	Response *rs;
	Pool *p;
	const char *path;  // decoded, always starting with one slash
	const char *query;
	bool again;        // an earlier round changed the address
	Section *section;  // for the headers of the answer
	const char *page, *page_type; // the page of an error
	bool unruly;       // the .htaccess files could not be read
	Settings all[13]; int nall;
} Ctx;

typedef struct SiteData SiteData;
typedef struct Cached { struct Cached *next; char *key; Htaccess *h; uint64_t used; } Cached;
struct Site {
	int refs;
	int port;
	char dir[256];
	bool stopped, scripts, lan;
	bool listen_failed;
	Mutex mu;        // for cache
	Cached *cache; int ncached;
	SiteData *data;
};

// htaccess.c
Htaccess *htaccess_parse(const char *text, bool post);
void htaccess_free(Htaccess *h);
const char *settings_for(Ctx *c, const char *path, bool post, Settings **out); // NULL or an error
Section *settings_file(Ctx *c, Settings *s, const char *name);
bool redirect_target(Ctx *c, const Redirect *r, char **to, const char **err);
const char *kv(const KV *l, const char *k); // NULL if missing
char *file_ext(Pool *p, const char *name);  // ".txt", in lower case; "" if none
bool glob_match(const char *pattern, const char *name);
bool glob_valid(const char *pattern);
char *join_words(Pool *p, char **a, int n);

// rewrite.c
typedef struct { Htaccess *h; Section *cur; bool post; Cond_ *conds; int nconds; const char *err; } Parser;
#define GROW(pool, list, n) grow(pool, (void **)&(list), &(n), sizeof *(list))
void *grow(Pool *p, void **list, int *n, size_t size); // one more element
void rewrite_directive(Parser *p, const char *d, char **args, int n);
typedef struct { int status; char *location; const char *content_type; bool changed, end; } Outcome;
bool rewrite_run(Ctx *c, Rewrite *w, const char *dir, Outcome *out, const char **err);
char *clean_path(Pool *p, const char *s); // keeps a slash at the end
char *expand_groups(Pool *p, const char *s, char sign, char **g, int n);
bool absolute(const char *s, size_t *scheme); // https://...

// access.c
void access_directive(Parser *p, const char *d, char **args, int n);
typedef struct { int status; const char *user, *why; } Access;
Access access_check(Ctx *c, const Section *s);
char *bcrypt_make(Pool *p, const char *password, int cost);
bool bcrypt_ok(const char *password, const char *hash);

// site.c
const char *host_of(const Request *r, Pool *p); // the name in the address, without port
bool from_hi(const Request *r, Pool *p);
uint32_t client_ip(const Request *r, Pool *p);  // 0 if unknown
const char *client_text(const Request *r, Pool *p);
char *quote(Pool *p, const char *s);
char *clean_text(Pool *p, const char *s);       // for the log
// site_open opens a file of the site, given its path without a slash in front. It
// returns 0, or the status of the error with the reason in rs->reason. *f is NULL
// for folders.
int site_open(Ctx *c, const char *name, File **f, FsInfo *st);
bool bad_name(const char *part);
bool is_program(const char *name);
void reply(Ctx *c, int status);                 // sets the headers and, for errors, the page
#define SCRIPT_EXT ".jshtml"
extern const char *mime_type(const char *ext); // NULL if unknown

// script.c
void fail(Ctx *c, int status, const char *why); // site.c
void script_run(Ctx *c, const char *name, File *f, FsInfo *st);
void script_init(void);

// signin.c
#define SIGN_IN_PATH "/.hi/signin"
#define USER_COOKIE "hi_user"
#define SIGN_IN_COOKIE "hi_signin"
enum { MAX_DATA = 1 << 20 };
SiteData *data_for(const char *dir);
const char *data_key(SiteData *d, Pool *p, char **key);
typedef struct { char *id, *name, *state, *verifier, *to; } Signed;
bool get_signed(Pool *p, const char *key, const Request *r, const char *kind, Signed *out);
char *set_cookie(Pool *p, const char *name, const char *value, long age); // the value of Set-Cookie
const char *start_sign_in(Ctx *c, const char *key, const char *to, char **cookie, char **location);
void finish_sign_in(Ctx *c);
bool local_path(const char *to);
char *site_token(Pool *p, const char *key, const Request *r, const char *visitor);
char *cookie_get(Pool *p, const Request *r, const char *name);
// The saved data. Pages that use it take turns; changes count at the end or not at all.
typedef struct Change Change;
const char *change_begin(SiteData *d, Pool *p, Change **out);
const char *change_get(Change *c, const char *key); // JSON, or NULL
void change_set(Change *c, const char *key, const char *json); // NULL deletes
int change_keys(Change *c, char ***out);
const char *change_end(Change *c, bool keep);
