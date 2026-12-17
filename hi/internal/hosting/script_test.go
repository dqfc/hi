package hosting

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// scripted makes a site whose pages may run.
func scripted(t *testing.T, files map[string]string) (*site, *atomic.Bool) {
	t.Helper()
	dir := t.TempDir()
	for name, text := range files {
		write(t, filepath.Join(dir, name), text)
	}
	on := new(atomic.Bool)
	on.Store(true)
	return newSite(dir, 80, &Log{}, on, newSiteData(filepath.Join(t.TempDir(), "data", "x.json"), dir)), on
}

func visit(h http.Handler, method, address, body string, head ...string) *httptest.ResponseRecorder {
	r := httptest.NewRequest(method, address, strings.NewReader(body))
	r.RequestURI = r.URL.RequestURI()
	if method == "POST" {
		r.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	}
	for i := 0; i < len(head); i += 2 {
		r.Header.Set(head[i], head[i+1])
	}
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	return w
}

func last(s *site) string {
	l, _ := s.log.Since(0, "")
	return l[len(l)-1]
}

func TestPages(t *testing.T) {
	s, on := scripted(t, map[string]string{
		"index.jshtml":  "<%-- no --%><h1><%= query.name || 'nobody' %></h1>\n<% for (let i = 0; i < 3; i++) { %>[<%= i %>]<% } %>\n<%- '<b>' %><%# no %><%% x",
		"index.html":    "static",
		"else.jshtml":   "<% if (query.a) { %>\nyes\n<% } %>\n\n<% else { %>\nno\n<% } %>",
		"line.jshtml":   "a\nb\n<%\nlet x = 1;\nnope.x;\n%>",
		"expr.jshtml":   "a\n<%=\n\n  nope %>",
		"syntax.jshtml": "a\n<% let x = ; %>",
		"open.jshtml":   "a\n\n<% x",
		"inc.jshtml":    "<% include('p/a.jshtml', {n: 5}); include('/raw.txt') %>end",
		"p/a.jshtml":    "A<%= data.n %><% include('b.jshtml') %>", "p/b.jshtml": "\n\nB<% if (query.bad) nope() %>", "raw.txt": "<raw>",
		"p/.htaccess": "Require all denied",
		"self.jshtml": "<% include('self.jshtml') %>", "up.jshtml": "<% include('../../etc/passwd') %>", "env.jshtml": "<% include('.env') %>", ".env": "secret",
		"loop.jshtml": "<% while (true) {} %>", "big.jshtml": "<% const a = []; while (true) a.push('x'.repeat(1e6) + a.length) %>",
		"huge.jshtml": "<% 'x'.repeat(1e10) %>", "regex.jshtml": "<% /^(?=a)(a+)+$/.test('a'.repeat(50) + '!') %>done",
		"resp.jshtml":   "<% response.setHeader('X-A', 'b\\r\\nX-Evil: 1'); response.cookie('c', 'ä;b', {days: 1}); response.status = 404 %>own page",
		"redir.jshtml":  "x<% try { response.redirect('/y?a=1') } catch (e) { } %>never<% log('never') %>",
		"cookie.jshtml": "<%= cookies.c %>",
		"form.jshtml":   "<%= request.method %> <%= form.a %> <%= request.values('a').join() %> <%= form.constructor %><%= form.__proto__ %>",
		"body.jshtml":   "<%= JSON.parse(request.body).x %>",
		"json.jshtml":   "<script>x = <%- json({a: '</script>&'}) %></script>",
		"node.jshtml":   "<%= typeof require + typeof process + typeof $store + typeof $load %>",
		"pw.jshtml":     "<% const h = hashPassword('x') %><%= checkPassword('x', h) %><%= checkPassword('y', h) %>",
		"new.jshtml":    "<% const f = (a) => a?.b ?? 'none'; class A { #x = 1; get() { return this.#x } } %><%= f(null) %><%= new A().get() %>",
		"plain.txt":     "plain", "old.jshtml.bak": "<% secret %>",
	})
	for _, c := range []struct {
		path, want string
		status     int
		log        string
	}{
		{"/", "<h1>nobody</h1>\n[0][1][2]<b><% x", 200, ""},
		{"/?name=%3Cscript%3E%22", "<h1>&lt;script&gt;&#34;</h1>", 200, ""},
		{"/else.jshtml", "no\n", 200, ""}, {"/else.jshtml?a=1", "yes\n", 200, ""},
		{"/line.jshtml", "500 Internal", 500, "nope is not defined (line.jshtml line 5)"},
		{"/expr.jshtml", "500 Internal", 500, "expr.jshtml line 4"},
		{"/syntax.jshtml", "500 Internal", 500, "syntax.jshtml line 2: SyntaxError: Unexpected token"},
		{"/open.jshtml", "500 Internal", 500, "open.jshtml line 3: %> is missing"},
		{"/inc.jshtml", "A5\n\nB<raw>end", 200, ""}, {"/inc.jshtml?bad=1", "500", 500, "p/b.jshtml line 3"},
		{"/p/a.jshtml", "403", 403, ""},
		{"/self.jshtml", "500", 500, "without end"}, {"/up.jshtml", "500", 500, "no such file"}, {"/env.jshtml", "500", 500, "dot"},
		{"/loop.jshtml", "500", 500, "more than 5 seconds (loop.jshtml line 1)"}, {"/big.jshtml", "500", 500, "big.jshtml line 1"},
		{"/huge.jshtml", "500", 500, "too long"}, {"/regex.jshtml", "", 0, ""},
		{"/redir.jshtml", "303", 303, ""}, {"/resp.jshtml", "own page", 404, ""},
		{"/json.jshtml", `{"a":"\u003c/script\u003e\u0026"}</script>`, 200, ""},
		{"/node.jshtml", "undefinedundefinedundefinedundefined", 200, ""},
		{"/pw.jshtml", "truefalse", 200, ""}, {"/new.jshtml", "none1", 200, ""}, {"/old.jshtml.bak", "403", 403, ""},
	} {
		start := time.Now()
		w := visit(s, "GET", "http://127.0.0.1"+c.path, "")
		if c.status != 0 && w.Code != c.status || !strings.Contains(w.Body.String(), c.want) || !strings.Contains(last(s), c.log) {
			t.Errorf("%s: %d %q\n%s", c.path, w.Code, w.Body, last(s))
		}
		if time.Since(start) > 8*time.Second {
			t.Errorf("%s took %v", c.path, time.Since(start))
		}
		if c.status == 500 && strings.Contains(w.Body.String(), "nope") {
			t.Errorf("%s shows its error to visitors", c.path)
		}
	}
	runtime.GC()
	w := visit(s, "GET", "http://x.hi/resp.jshtml", "")
	if w.Header().Get("X-Evil") != "" || w.Header().Get("Cache-Control") != "no-store" {
		t.Error(w.Header())
	}
	c := w.Result().Cookies()[0]
	if !c.HttpOnly || c.MaxAge != 86400 {
		t.Error(c)
	}
	if w := visit(s, "GET", "http://x.hi/cookie.jshtml", "", "Cookie", c.Name+"="+c.Value); w.Body.String() != "ä;b" {
		t.Error(w.Body)
	}
	if w := visit(s, "POST", "http://x.hi/form.jshtml?a=3", "a=1&a=2&__proto__=p"); w.Body.String() != "POST 1 1,2,3 p" {
		t.Errorf("%q", w.Body)
	}
	if w := visit(s, "POST", "http://x.hi/body.jshtml", `{"x": 7}`, "Content-Type", "application/json"); w.Body.String() != "7" {
		t.Error(w.Body)
	}
	for _, c := range []struct {
		path, body, head, value string
		status                  int
	}{
		{"/form.jshtml", "", "Origin", "hi://x.hi", 200}, {"/form.jshtml", "", "Origin", "hi://evil.hi", 403},
		{"/form.jshtml", "", "Referer", "hi://evil.hi/x.hi", 403}, {"/form.jshtml", "a=" + strings.Repeat("x", 2<<20), "A", "b", 413},
		{"/plain.txt", "", "A", "b", 405}, {"/p/", "", "A", "b", 403},
	} {
		if w := visit(s, "POST", "http://x.hi"+c.path, c.body, c.head, c.value); w.Code != c.status {
			t.Error(c.path, c.value, w.Code)
		}
	}
	// <Limit POST> protects only forms.
	write(t, filepath.Join(s.dir, ".htaccess"), "<Limit POST>\nDeny from all\n</Limit>")
	if a, b := visit(s, "POST", "http://x.hi/form.jshtml", "").Code, visit(s, "GET", "http://x.hi/form.jshtml", "").Code; a != 403 || b != 200 {
		t.Error(a, b)
	}
	on.Store(false)
	if w := visit(s, "GET", "http://x.hi/form.jshtml", ""); w.Code != 403 || strings.Contains(w.Body.String(), "<%") {
		t.Error(w.Code, w.Body)
	}
	if w := visit(s, "GET", "http://x.hi/", ""); w.Body.String() != "static" {
		t.Error(w.Body)
	}
}

func TestStore(t *testing.T) {
	s, _ := scripted(t, map[string]string{
		"add.jshtml":  "<% store.set('n', store.get('n', 0) + 1) %><%= store.get('n') %>",
		"fail.jshtml": "<% store.set('n', 1000); store.set('z', 1); nope() %>",
		"show.jshtml": "<%= store.keys().join() %>:<%= store.get('n') %>:<%= store.get('none') %>",
		"del.jshtml":  "<% store.set('__proto__', {a: 1}); store.delete('n') %><%= store.keys().join() %>",
		"full.jshtml": "<% for (let i = 0; i < 3; i++) store.set('k' + i, 'x'.repeat(8e6)) %>",
	})
	var wg sync.WaitGroup
	for range 40 {
		wg.Go(func() {
			if w := visit(s, "GET", "http://x.hi/add.jshtml", ""); w.Code != 200 {
				t.Error(w.Code)
			}
		})
	}
	wg.Wait()
	for _, p := range []string{"fail", "full"} {
		if w := visit(s, "GET", "http://x.hi/"+p+".jshtml", ""); w.Code != 500 {
			t.Error(p, w.Code)
		}
	}
	s = newSite(s.dir, 81, s.log, s.scripts, newSiteData(s.data.path, s.dir)) // as after a restart
	if w := visit(s, "GET", "http://x.hi/show.jshtml", ""); w.Body.String() != "n:40:" {
		t.Error(w.Body)
	}
	if w := visit(s, "GET", "http://x.hi/del.jshtml", ""); w.Body.String() != "__proto__" {
		t.Error(w.Body)
	}
	if st, err := os.Stat(s.data.path); err != nil || runtime.GOOS != "windows" && st.Mode().Perm() != 0o600 {
		t.Error(st, err)
	}
	os.WriteFile(s.data.path, []byte("{broken"), 0o600)
	s = newSite(s.dir, 81, s.log, s.scripts, newSiteData(s.data.path, s.dir))
	if w := visit(s, "GET", "http://x.hi/add.jshtml", ""); w.Code != 500 {
		t.Error("broken data was replaced")
	}
}
