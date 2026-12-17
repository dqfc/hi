package hosting

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync/atomic"
	"testing"

	"golang.org/x/crypto/bcrypt"
)

type ask struct {
	path   string
	status int
	want   string // Location of a redirect, or text in the page
	head   string // "Name: value" of the request, or "user:password"
}

// try serves files and compares the answers. Names ending in .htaccess are rules.
func try(t *testing.T, files map[string]string, asks ...ask) *Log {
	t.Helper()
	dir, log := t.TempDir(), &Log{}
	for name, text := range files {
		write(t, filepath.Join(dir, name), strings.ReplaceAll(text, "DIR", filepath.ToSlash(dir)))
	}
	h := newSite(dir, 80, log, new(atomic.Bool), nil)
	for _, a := range asks {
		r := httptest.NewRequest("GET", "http://hello.hi"+a.path, nil)
		r.RemoteAddr = "127.0.0.1:5"
		if k, v, ok := strings.Cut(a.head, ": "); ok {
			if r.Header.Set(k, v); k == "Host" {
				r.Host = v
			}
		} else if u, p, ok := strings.Cut(a.head, ":"); ok {
			r.SetBasicAuth(u, p)
		}
		w := httptest.NewRecorder()
		h.ServeHTTP(w, r)
		got := w.Body.String()
		if a.status >= 300 && a.status < 400 {
			got = w.Header().Get("Location")
			if got != a.want {
				got = "\x00" + got
			}
		}
		if w.Code != a.status || !strings.Contains(got, a.want) || got != "" && got[0] == 0 {
			lines, _ := log.Since(0, "")
			t.Errorf("%s %s: %d %q, want %d %q\n%s", a.path, a.head, w.Code, got, a.status, a.want, lines[len(lines)-1])
		}
	}
	return log
}

func TestRewrite(t *testing.T) {
	try(t, map[string]string{
		".htaccess": `# a single-page app
<IfModule mod_rewrite.c>
RewriteEngine On
RewriteBase /
RewriteRule ^index\.html$ - [L]
RewriteRule ^old/(.+)$ /new/$1 [R=301,L]
RewriteRule ^gone$ - [G]
RewriteRule ^private - [F]
RewriteRule ^out/(.*)$ https://example.com/$1?a=b [R,L,QSA]
RewriteRule ^nolook(?!ahead)(.*)$ /files/a.txt [L]
RewriteCond %{HTTP_USER_AGENT} "bad bot" [NC,OR]
RewriteCond %{QUERY_STRING} ^spam=
RewriteRule ^ - [F]
RewriteCond %{REQUEST_FILENAME} -f
RewriteRule ^ - [L]
RewriteCond %{REQUEST_FILENAME} !-d
RewriteCond %{REQUEST_FILENAME}.html -f
RewriteRule ^(.*)$ $1.html [L]
RewriteCond %{REQUEST_FILENAME} !-f
RewriteCond %{REQUEST_FILENAME} !-d
RewriteRule . /index.html [L]
</IfModule>
<IfModule mod_php.c>
nonsense
</IfModule>
`,
		"index.html": "app", "about.html": "about", "files/a.txt": "text", "sub/.htaccess": "RewriteEngine off", "sub/x.txt": "x",
	},
		ask{path: "/", status: 200, want: "app"},
		ask{path: "/deep/link", status: 200, want: "app"},
		ask{path: "/about", status: 200, want: "about"},
		ask{path: "/files/a.txt", status: 200, want: "text"},
		ask{path: "/old/a%20b?q=1", status: 301, want: "/new/a%20b?q=1"},
		ask{path: "/old/%5cevil.com", status: 301, want: "/new/%5Cevil.com"},
		ask{path: "/out/x?c=d", status: 302, want: "https://example.com/x?a=b&c=d"},
		ask{path: "/gone", status: 410},
		ask{path: "/private/x", status: 403},
		ask{path: "/private%2fx", status: 403},
		ask{path: "/./sub/../private/x", status: 403},
		ask{path: "/nolookout", status: 200, want: "text"},
		ask{path: "/nolookahead", status: 200, want: "app"},
		ask{path: "/", status: 403, head: "User-Agent: a BAD BOT"},
		ask{path: "/?spam=1", status: 403},
		ask{path: "/sub/none", status: 404},
		ask{path: "/sub/x.txt", status: 200, want: "x"},
	)
	// Loops, https and hosts
	try(t, map[string]string{
		".htaccess": `RewriteEngine on
RewriteRule ^loop(.*)$ loop$1x
RewriteCond %{HTTPS} off
RewriteRule ^ https://%{HTTP_HOST}%{REQUEST_URI} [R=301,L]
RewriteCond %{HTTP_HOST} ^www\.(.+)$ [NC]
RewriteRule ^ hi://%1%{REQUEST_URI} [R=301,L]
RewriteCond %{ENV:REDIRECT_STATUS} ^$
RewriteRule ^a$ b
RewriteRule ^(.*)/$ /$1 [R,L]
RewriteRule ^secret$ /.env`,
		"b": "B", ".env": "hidden", "page": "p",
	},
		ask{path: "/loop", status: 500},
		ask{path: "/a", status: 200, want: "B"},
		ask{path: "/a", status: 301, want: "https://127.0.0.1/a", head: "Host: 127.0.0.1"},
		ask{path: "/page", status: 301, want: "hi://hello.hi/page", head: "Host: www.hello.hi"},
		ask{path: "//evil.com/", status: 302, want: "/evil.com"},
		ask{path: "/%5cevil.com/", status: 302, want: "/%5Cevil.com"},
		ask{path: "/secret", status: 404},
	)
	// A slow pattern must not hang.
	try(t, map[string]string{".htaccess": "RewriteEngine on\nRewriteRule ^(a+)+$ x"}, ask{path: "/" + strings.Repeat("a", 60) + "!", status: 500})
}

func TestAlias(t *testing.T) {
	try(t, map[string]string{
		".htaccess": `Redirect 301 /blog https://blog.hi/b
RedirectMatch 302 ^/u/(.*)$ /users/$1
Redirect gone /dead
ErrorDocument 404 /oops.html
ErrorDocument 403 "Keep <b>out</b>"
ErrorDocument 410 /missing.html
DirectoryIndex start.htm index.html
Options -Indexes
Redirect /start.htm /
`,
		"start.htm": "start", "oops.html": "lost page", "pics/a.png": "x", "spa/.htaccess": "FallbackResource /oops.html", "list/.htaccess": "Options +Indexes\nIndexIgnore *.bak", "list/a.txt": "", "list/b.bak": "",
		"wp-config.php": "password", "err/.htaccess": "ErrorDocument 404 https://example.com/",
	},
		ask{path: "/", status: 200, want: "start"},
		ask{path: "/blog/x%3Fy?q=1", status: 301, want: "https://blog.hi/b/x%3Fy?q=1"},
		ask{path: "/blogger", status: 404, want: "lost page"},
		ask{path: "/u/%5cevil.com", status: 302, want: "/users/%5Cevil.com"},
		ask{path: "/dead/x", status: 410, want: "410 Gone"},
		ask{path: "/pics/", status: 403, want: "Keep <b>out</b>"},
		ask{path: "/pics", status: 301, want: "/pics/"},
		ask{path: "/spa/any/thing", status: 200, want: "lost page"},
		ask{path: "/list/", status: 200, want: "a.txt"},
		ask{path: "/wp-config.php", status: 403},
		ask{path: "/err/none", status: 302, want: "https://example.com/"},
		ask{path: "/.htaccess", status: 404, want: "lost page"},
	)
}

func TestAccess(t *testing.T) {
	log := try(t, map[string]string{
		"auth/.htaccess": "AuthType Basic\nAuthName \"My \\\"area\\\"\"\nAuthUserFile DIR/.htpasswd\nRequire valid-user\nErrorDocument 404 /open.txt",
		".htpasswd": "ann:$apr1$abcdefgh$7vi2OJEA0dSLUnPBYWiFP1\nbob:$apr1$xy$6N2BYMlAhicNpmWyC0F/2.\n" +
			"cid:{SHA}W6ph5Mm5Pz8GgiULbPgzG37mj9g=\neve:plain\n",
		"auth/a.txt":            "in",
		"auth/public/.htaccess": "Require all granted", "auth/public/p.txt": "public",
		"auth/ann/.htaccess": "Require user ann", "auth/ann/x": "for ann",
		"auth/img/.htaccess": "Satisfy Any\nAllow from all", "auth/img/i": "image",
		"old/.htaccess": "Order deny,allow\nDeny from all\nAllow from 127.0.0.1 10.0", "old/x": "old",
		"new/.htaccess": "Require local", "new/x": "new",
		"mix/.htaccess": "<RequireAll>\nRequire all granted\nRequire not ip 127.0.0.1\n</RequireAll>", "mix/x": "mix",
		"files/.htaccess": "<FilesMatch \"\\.(bak|sql)$\">\n  <IfModule mod_authz_core.c>\n Require all denied\n </IfModule>\n <IfModule !mod_authz_core.c>\n Order allow,deny\n Deny from all\n </IfModule>\n</FilesMatch>\n<Files index.html>\nDeny from all\n</Files>",
		"files/a.sql":     "dump", "files/b.txt": "b", "files/deep/c.bak": "c", "files/i/index.html": "i",
		"lim/.htaccess": "<Limit POST>\nDeny from all\n</Limit>", "lim/x": "lim",
		"bad/.htaccess": "Options -Indexes\nRequireSecret yes", "bad/x": "x", "bad/in/y": "y",
		"dig/.htaccess": "AuthType Digest\nRequire valid-user", "dig/x": "x",
		"nofile/.htaccess": "AuthType Basic\nAuthUserFile DIR/nothing\nRequire valid-user", "nofile/x": "x",
		"none/.htaccess": "<RequireNone>\nRequire ip 1.2.3.4\n</RequireNone>", "none/x": "x",
		"open.txt": "open",
	},
		ask{path: "/auth/a.txt", status: 401, want: "401 Unauthorized"},
		ask{path: "/auth/", status: 401},
		ask{path: "/auth/none", status: 401},
		ask{path: "/auth/a.txt", status: 200, want: "in", head: "ann:geheim pass"},
		ask{path: "/auth/a.txt", status: 200, want: "in", head: "ann:geheim pass"},
		ask{path: "/auth/a.txt", status: 401, head: "ann:wrong"},
		ask{path: "/auth/a.txt", status: 200, want: "in", head: "bob:a-very-long-password-over-16-bytes"},
		ask{path: "/auth/a.txt", status: 200, want: "in", head: "cid:password"},
		ask{path: "/auth/a.txt", status: 500, head: "eve:plain"},
		ask{path: "/auth/a.txt", status: 401, head: "zoe:x"},
		ask{path: "/auth/none", status: 404, want: "open", head: "ann:geheim pass"},
		ask{path: "/auth/public/p.txt", status: 200, want: "public"},
		ask{path: "/auth/ann/x", status: 401, head: "cid:password"},
		ask{path: "/auth/ann/x", status: 200, want: "for ann", head: "ann:geheim pass"},
		ask{path: "/auth/img/i", status: 200, want: "image"},
		// Visitors of a domain arrive from 127.0.0.1 too, and must not pass for it.
		ask{path: "/old/x", status: 403},
		ask{path: "/old/x", status: 200, want: "old", head: "Host: 127.0.0.1:80"},
		ask{path: "/new/x", status: 403},
		ask{path: "/new/x", status: 200, want: "new", head: "Host: localhost"},
		ask{path: "/mix/x", status: 200, want: "mix"},
		ask{path: "/mix/x", status: 403, head: "Host: [::1]:80"},
		ask{path: "/files/a.sql", status: 403},
		ask{path: "/files/%61.sql", status: 403},
		ask{path: "/files/a.sql/", status: 404},
		ask{path: "/files/deep/c.bak", status: 403},
		ask{path: "/files/b.txt", status: 200, want: "b"},
		ask{path: "/files/i/", status: 403},
		ask{path: "/lim/x", status: 200, want: "lim"},
		ask{path: "/bad/x", status: 500},
		ask{path: "/bad/in/y", status: 500},
		ask{path: "/dig/x", status: 500},
		ask{path: "/nofile/x", status: 500, head: "a:b"},
		ask{path: "/none/x", status: 403},
	)
	if l, _ := log.Since(0, "line 2: hi-host does not know RequireSecret"); len(l) != 2 {
		t.Error(l)
	}
	if l, _ := log.Since(0, `hi-visitor - ann [`); len(l) != 4 {
		t.Error(l)
	}
	if l, _ := log.Since(0, "geheim"); len(l) != 0 {
		t.Error("a password is in the log")
	}
}

func TestBcrypt(t *testing.T) {
	b, err := bcrypt.GenerateFromPassword([]byte("pass"), 4)
	if err != nil {
		t.Fatal(err)
	}
	hash := strings.Replace(string(b), "$2a$", "$2y$", 1) // as htpasswd -B writes it
	if ok, err := rightPassword(hash, "pass"); !ok || err != nil {
		t.Error(ok, err)
	}
	if ok, _ := rightPassword(hash, "other"); ok {
		t.Error("a wrong password was accepted")
	}
}

func TestHeaders(t *testing.T) {
	dir := t.TempDir()
	write(t, filepath.Join(dir, ".htaccess"), `Header set X-A "one two"
Header always set X-Always yes
Header append X-A three
Header unset Last-Modified
Header set Content-Length 5
AddType application/x-thing .thing
AddEncoding gzip .gz
AddDefaultCharset utf-8
ExpiresActive On
ExpiresByType text/css "access plus 1 week"
SetEnv A b
<Files "*.css">
Header set X-Css yes
</Files>
`)
	for _, f := range []string{"a.thing", "b.css", "c.js.gz"} {
		write(t, filepath.Join(dir, f), "some text")
	}
	log := &Log{}
	h := newSite(dir, 80, log, new(atomic.Bool), nil)
	get := func(path string) http.Header {
		w := httptest.NewRecorder()
		h.ServeHTTP(w, httptest.NewRequest("GET", path, nil))
		return w.Header()
	}
	for _, c := range [][3]string{
		{"/a.thing", "Content-Type", "application/x-thing"}, {"/a.thing", "X-A", "one two, three"}, {"/a.thing", "X-Css", ""},
		{"/a.thing", "Last-Modified", ""}, {"/a.thing", "Content-Length", "9"}, {"/a.thing", "Cache-Control", "no-cache"},
		{"/b.css", "Cache-Control", "max-age=604800"}, {"/b.css", "X-Css", "yes"},
		{"/c.js.gz", "Content-Encoding", "gzip"}, {"/c.js.gz", "Content-Type", "text/javascript; charset=utf-8"},
		{"/none", "X-Always", "yes"}, {"/none", "X-A", ""},
	} {
		if got := get(c[0]).Get(c[1]); got != c[2] {
			t.Errorf("%s %s: %q, want %q", c[0], c[1], got, c[2])
		}
	}
	if l, _ := log.Since(0, "note:"); len(l) != 1 || !strings.Contains(l[0], "SetEnv") {
		t.Error(l)
	}
	// Changes count at once.
	write(t, filepath.Join(dir, ".htaccess"), "Deny from all")
	w := httptest.NewRecorder()
	if h.ServeHTTP(w, httptest.NewRequest("GET", "/b.css", nil)); w.Code != 403 {
		t.Error(w.Code)
	}
}

func TestParse(t *testing.T) {
	for _, bad := range []string{"<Files x>", "</Files>", "<If \"true\">\n</If>", "RewriteRule ( x", "RewriteRule ^ x [P]", "RewriteCond a b",
		"RewriteCond %{NOPE} x\nRewriteRule a b", "Header set \"x", "Require", "Require expr x", "Deny from example.com", "AllowFrom x", "<Directory />\n</Directory>", "SetHandler server-status"} {
		if _, err := parseHtaccess(bad, false); err == nil {
			t.Errorf("%q was accepted", bad)
		}
	}
	for _, good := range []string{"", "\ufeffOptions All -Indexes\r\n", "Header set A \\\n b", "<IfVersion >= 2.4>\nRequire all granted\n</IfVersion>\n<IfVersion < 2.4>\nnope\n</IfVersion>",
		"<IfModule mod_nope.c>\n<Files x>\nnope\n</Files>\n</IfModule>", "ExpiresDefault A3600", "php_value memory_limit 1G"} {
		if _, err := parseHtaccess(good, false); err != nil {
			t.Errorf("%q: %v", good, err)
		}
	}
}

func TestWindowsNames(t *testing.T) {
	if runtime.GOOS != "windows" {
		t.Skip()
	}
	try(t, map[string]string{".git/config": "secret", "a~1.txt": "real", "secret.txt": "s", "sub/.git/config": "secret",
		".htaccess": "<Files secret.txt>\nDeny from all\n</Files>"},
		ask{path: "/a~1.txt", status: 200, want: "real"},
		ask{path: "/A~1.TXT", status: 200, want: "real"},
		ask{path: "/GIT~1/config", status: 404},
		ask{path: "/sub%5c.git%5cconfig", status: 404},
		ask{path: "/SECRET.TXT", status: 403},
		ask{path: "/secret.txt::$DATA", status: 404},
		ask{path: "/secret.txt.", status: 404},
	)
	// The short names that this system really gives
	dir := t.TempDir()
	write(t, filepath.Join(dir, ".hidden folder", "x.txt"), "secret")
	write(t, filepath.Join(dir, "long secret name.txt"), "secret")
	write(t, filepath.Join(dir, ".htaccess"), "<Files \"long secret name.txt\">\nDeny from all\n</Files>")
	for _, n := range []string{"HIDDEN~1", "LONGSE~1.TXT"} {
		_, err := os.Stat(filepath.Join(dir, n))
		t.Log(n, "exists:", err == nil)
	}
}
