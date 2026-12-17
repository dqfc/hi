//go:build linux

// The central server only runs on Linux.

package hosting

import (
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/http/cookiejar"
	"net/http/httptest"
	"net/url"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"hi/internal/proto"
	"hi/internal/server"
)

// browser is a visitor of the whole hi network: the central server and one site.
type browser struct {
	t     *testing.T
	jar   http.CookieJar
	hosts map[string]http.Handler
	at    *url.URL
}

// open follows redirects and returns the last page.
func (b *browser) open(method, address string, form url.Values) (int, string) {
	b.t.Helper()
	for range 10 {
		u, err := b.at.Parse(address)
		if err != nil {
			b.t.Fatal(err)
		}
		if u.Scheme = "http"; u.Path == "" {
			u.Path = "/"
		}
		h := b.hosts[u.Host]
		if h == nil {
			b.t.Fatal("no host ", u)
		}
		r := httptest.NewRequest(method, u.String(), strings.NewReader(form.Encode()))
		r.RequestURI = u.RequestURI()
		if method == "POST" {
			r.Header.Set("Content-Type", "application/x-www-form-urlencoded")
			r.Header.Set("Origin", "http://"+b.at.Host)
		}
		for _, c := range b.jar.Cookies(u) {
			r.AddCookie(c)
		}
		w := httptest.NewRecorder()
		h.ServeHTTP(w, r)
		b.jar.SetCookies(u, w.Result().Cookies())
		b.at = u
		to := w.Header().Get("Location")
		if to == "" {
			return w.Code, w.Body.String()
		}
		method, address, form = "GET", strings.Replace(to, "hi://", "http://", 1), nil
	}
	b.t.Fatal("too many redirects")
	return 0, ""
}

var hiddenField = regexp.MustCompile(`<input type="hidden" name="([^"]*)" value="([^"]*)">`)

// fields returns the hidden fields of the form with the given action.
func fields(page, action string) url.Values {
	v := url.Values{}
	_, page, _ = strings.Cut(page, `action="`+action+`"`)
	page, _, _ = strings.Cut(page, "</form>")
	for _, m := range hiddenField.FindAllStringSubmatch(page, -1) {
		v.Set(m[1], strings.NewReplacer("&#43;", "+", "&amp;", "&").Replace(m[2]))
	}
	return v
}

func TestDemoWithAccounts(t *testing.T) {
	tmp := t.TempDir()
	st, err := server.OpenStore(filepath.Join(tmp, "hi.db"), 50<<20)
	if err != nil {
		t.Fatal(err)
	}
	ix, _ := server.OpenIndex(filepath.Join(tmp, "s.db"), 1<<20)
	im, _ := server.OpenImages(filepath.Join(tmp, "img"), 1<<20)
	vid, err := server.OpenVideos(filepath.Join(tmp, "vid"), tmp, 1<<20)
	if err != nil {
		t.Fatal(err)
	}
	central, err := server.New(st, ix, im, vid)
	if err != nil {
		t.Fatal(err)
	}
	owner, err := st.Register("owner", "password1")
	if err != nil {
		t.Fatal(err)
	}
	for _, d := range []string{"book.hi", "evil.hi"} {
		if err := st.Claim(d, owner); err != nil {
			t.Fatal(err)
		}
	}
	real := askServer
	defer func() { askServer = real }()
	api := httptest.NewTLSServer(central)
	defer api.Close()
	ask := func(form url.Values) (who proto.SignedIn, err error) {
		c := &http.Client{Transport: &http.Transport{TLSClientConfig: &tls.Config{InsecureSkipVerify: true}}}
		res, err := c.PostForm(api.URL+proto.APIPrefix+"signin", form)
		if err != nil {
			return who, err
		}
		defer res.Body.Close()
		if res.StatusCode != 200 {
			b, _ := io.ReadAll(res.Body)
			return who, errors.New(string(b))
		}
		return who, json.NewDecoder(res.Body).Decode(&who)
	}
	var used url.Values
	askServer = func(form url.Values) (proto.SignedIn, error) { used = form; return ask(form) }

	s, _ := scripted(t, nil)
	s.dir, _ = filepath.Abs("../../../packaging/demo")
	hosts := map[string]http.Handler{"accounts.hi": central, "book.hi": s}
	person := func() *browser {
		jar, _ := cookiejar.New(nil)
		at, _ := url.Parse("http://book.hi/")
		return &browser{t, jar, hosts, at}
	}

	// Log in from the demo, creating an account on the way.
	b := person()
	code, page := b.open("GET", "/", nil)
	if code != 200 || !strings.Contains(page, "Log in with your hi account") || strings.Contains(page, "<%") {
		t.Fatal(code, page, last(s))
	}
	f := fields(page, "/")
	f.Set("action", "login")
	code, page = b.open("POST", "/", f)
	if b.at.Host != "accounts.hi" || b.at.Path != "/login" {
		t.Fatal(b.at, code, page)
	}
	_, page = b.open("GET", "/register?next="+url.QueryEscape(b.at.Query().Get("next")), nil)
	f = fields(page, "/register")
	f.Set("next", unescape(f.Get("next")))
	f.Set("username", "Visitor")
	f.Set("password", "password2")
	f.Set("again", "password2")
	_, page = b.open("POST", "/register", f)
	if b.at.Path != "/signin" || !strings.Contains(page, "book.hi") || !strings.Contains(page, "owner") {
		t.Fatal(b.at, page)
	}
	agree := fields(page, "/signin")
	code, page = b.open("POST", "/signin", agree)
	if code != 200 || b.at.String() != "http://book.hi/" || !strings.Contains(page, "logged in as <b>Visitor</b>") {
		t.Fatal(b.at, code, page, last(s))
	}
	// A code is good only once.
	if _, err := ask(used); err == nil {
		t.Error("a code worked twice")
	}

	// Sign the guestbook, with HTML that must stay text.
	f = fields(page, "/")
	f.Set("action", "sign")
	f.Set("text", "<script>alert(1)</script>")
	if code, page = b.open("POST", "/", f); code != 200 || !strings.Contains(page, "&lt;script&gt;alert(1)") || !strings.Contains(page, "<h2>1 message</h2>") {
		t.Fatal(code, page, last(s))
	}
	id := regexp.MustCompile(`name="id" value="([0-9a-f]+)"`).FindStringSubmatch(page)[1]

	// Others see it but cannot delete it, and cannot post with a stolen token.
	o := person()
	_, page = o.open("GET", "/", nil)
	if strings.Contains(page, `value="delete"`) || !strings.Contains(page, "Visitor") {
		t.Error(page)
	}
	if _, page = o.open("POST", "/", url.Values{"token": {f.Get("token")}, "action": {"delete"}, "id": {id}}); !strings.Contains(page, "too old") || !strings.Contains(page, "1 message") {
		t.Error(page)
	}
	u, _ := url.Parse("http://book.hi/")
	for _, c := range b.jar.Cookies(u) { // a changed cookie is worth nothing
		if c.Name == userCookie {
			c.Value = "A" + c.Value[1:]
			o.jar.SetCookies(u, []*http.Cookie{c})
		}
	}
	if _, page = o.open("GET", "/", nil); strings.Contains(page, "logged in as") {
		t.Error("a forged cookie was accepted")
	}

	// Another person's login link does nothing here, nor does a made-up one.
	if code, _ := o.open("GET", signInPath+"?code="+used.Get("code")+"&state="+strings.Repeat("a", 64), nil); code != 400 {
		t.Error(code)
	}

	// The central server only sends people back to the domain that asked.
	good := url.Values{"client_id": {"book.hi"}, "redirect_uri": {"hi://book.hi/x?y=1"}, "state": {strings.Repeat("s", 20)}, "code_challenge": {strings.Repeat("c", 43)}}
	if code, page := b.open("GET", "http://accounts.hi/signin?"+good.Encode(), nil); code != 200 || !strings.Contains(page, "Log in to this site") {
		t.Error(code, page)
	}
	for k, vs := range map[string][]string{
		"client_id":      {"", "evil.hi", "forum.hi", "nobody.hi"},
		"redirect_uri":   {"", "hi://evil.hi/", "hi://book.hi@evil.hi/", "hi://evil.hi\\@book.hi/", "https://book.hi/", "//book.hi/", "javascript:book.hi", "hi://book.hi:81/", "hi://book.hi/#x"},
		"state":          {"short"},
		"code_challenge": {"", "plain"},
	} {
		for _, v := range vs {
			bad := url.Values{}
			for k, v := range good {
				bad[k] = v
			}
			bad.Set(k, v)
			if code, _ := b.open("GET", "http://accounts.hi/signin?"+bad.Encode(), nil); code != 400 {
				t.Error(k, v, code)
			}
			for k, v := range agree {
				if k == "csrf" {
					bad[k] = v
				}
			}
			if code, _ := b.open("POST", "http://accounts.hi/signin", bad); code != 400 {
				t.Error("POST", k, v, code, b.at)
			}
		}
	}

	// A code for one site is refused when another one, or no verifier, presents it.
	for _, change := range []url.Values{{"client_id": {"evil.hi"}}, {"code_verifier": {"wrong"}}} {
		askServer = func(form url.Values) (proto.SignedIn, error) {
			for k, v := range change {
				form[k] = v
			}
			return ask(form)
		}
		b := person()
		b.jar = loggedIn(b.jar, b2cookies(hosts, t, "Visitor", "password2"))
		_, page := b.open("GET", "/", nil)
		f := fields(page, "/")
		f.Set("action", "login")
		_, page = b.open("POST", "/", f)
		if code, page := b.open("POST", "/signin", fields(page, "/signin")); code != 502 || !strings.Contains(page, "not logged in") {
			t.Error(change, code, page)
		}
	}

	// Cancelling and logging out
	if code, page := b.open("GET", "http://book.hi/", nil); code != 200 || !strings.Contains(page, "logged in as") {
		t.Error(code, page)
	} else {
		f = fields(page, "/")
		f.Set("action", "logout")
		if _, page = b.open("POST", "/", f); strings.Contains(page, "logged in as") {
			t.Error("still logged in")
		}
	}
	// On the port itself there is no domain to log in for.
	if w := visit(s, "GET", "http://127.0.0.1:8080/", ""); !strings.Contains(w.Body.String(), "Add port 8080 in hi proxy") {
		t.Error(w.Body)
	}
	if w := visit(s, "GET", "http://book.hi/parts/top.jshtml", ""); w.Code != 403 {
		t.Error(w.Code)
	}
	if l, _ := s.log.Since(0, "Visitor signed the guestbook"); len(l) != 1 {
		t.Error(fmt.Sprint(l))
	}
	if l, _ := s.log.Since(0, "code="); strings.Contains(strings.Join(l, ""), used.Get("code_verifier")) {
		t.Error("the log holds a secret")
	}
}

func unescape(s string) string { return strings.NewReplacer("&amp;", "&", "&#43;", "+").Replace(s) }

// b2cookies logs in on accounts.hi and returns its cookies.
func b2cookies(hosts map[string]http.Handler, t *testing.T, name, password string) []*http.Cookie {
	jar, _ := cookiejar.New(nil)
	at, _ := url.Parse("http://accounts.hi/")
	b := &browser{t, jar, hosts, at}
	_, page := b.open("GET", "/login", nil)
	f := fields(page, "/login")
	f.Set("username", name)
	f.Set("password", password)
	b.open("POST", "/login", f)
	return jar.Cookies(at)
}

func loggedIn(jar http.CookieJar, c []*http.Cookie) http.CookieJar {
	u, _ := url.Parse("http://accounts.hi/")
	jar.SetCookies(u, c)
	return jar
}
