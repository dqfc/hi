// Package server is the hi central server: the router for every hi domain, the
// API used by proxy apps, and the built-in whois, forum and accounts sites.
package server

import (
	"crypto/rand"
	"crypto/subtle"
	"crypto/tls"
	"embed"
	"encoding/json"
	"errors"
	"fmt"
	"html/template"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"net/http/httputil"
	"regexp"
	"strings"
	"sync"
	"time"
	"unicode"

	"hi/internal/proto"
)

//go:embed tmpl/*.html
var tmplFS embed.FS

type Server struct {
	st    *Store
	ix    *Index
	im    *Images
	vid   *Videos
	reg   *registry
	lim   *limiter
	tmpl  *template.Template
	sites map[string]http.Handler
	api   http.Handler
	proxy *httputil.ReverseProxy

	mu    sync.Mutex
	links map[string]*linkReq // pending device links by code
	codes map[string]authCode // sign-in codes for other sites, by hash
}

type linkReq struct {
	device, poll string
	user         *User
	expires      time.Time
}

type authCode struct {
	user  int64
	site  string
	state string
	// For sites other than the built-in ones, see signin.go
	challenge string
	expires   time.Time
}

func New(st *Store, ix *Index, im *Images, vid *Videos) (*Server, error) {
	s := &Server{st: st, ix: ix, im: im, vid: vid, reg: newRegistry(), lim: newLimiter(), links: map[string]*linkReq{}, codes: map[string]authCode{}}
	var err error
	s.tmpl, err = template.New("").Funcs(template.FuncMap{
		"date": func(t int64) string { return time.Unix(t, 0).UTC().Format("2 Jan 2006 15:04") },
		"link": func(t string) template.HTML { return linkify(t, false) }, "post": func(t string) template.HTML { return linkify(t, true) }, "kb": kb, "button": button, "soft": func(t string) template.HTML { return template.HTML(soft(t)) }, "tlds": proto.TLDText,
		"dict": func(kv ...any) map[string]any {
			m := map[string]any{}
			for i := 0; i+1 < len(kv); i += 2 {
				m[kv[i].(string)] = kv[i+1]
			}
			return m
		},
	}).ParseFS(tmplFS, "tmpl/*.html")
	if err != nil {
		return nil, err
	}
	s.proxy = s.newSiteProxy()
	s.api = s.apiRoutes()
	s.sites = map[string]http.Handler{"whois.hi": s.whoisRoutes(), "forum.hi": s.forumRoutes(), "accounts.hi": s.accountRoutes(), "search.hi": s.searchRoutes(), "img.hi": s.imageRoutes(), videoSite: s.videoRoutes()}
	go s.crawl()
	go s.convertVideos()
	return s, nil
}

// HTTPServer builds the listener configuration. HTTP/2 stays off because
// tunnels and CONNECT need to take over the raw connection.
func (s *Server) HTTPServer(addr string, cert tls.Certificate) *http.Server {
	return &http.Server{
		Addr: addr, Handler: s,
		TLSConfig:         &tls.Config{Certificates: []tls.Certificate{cert}, MinVersion: tls.VersionTLS12, NextProtos: []string{"http/1.1"}},
		TLSNextProto:      map[string]func(*http.Server, *tls.Conn, http.Handler){},
		ReadHeaderTimeout: 15 * time.Second, IdleTimeout: 2 * time.Minute, MaxHeaderBytes: 64 << 10,
		ErrorLog: log.New(io.Discard, "", 0),
	}
}

func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	host := proto.CleanHost(r.Host)
	if !proto.IsHiHost(host) {
		if r.Method == http.MethodConnect || r.URL.IsAbs() {
			http.Error(w, "this proxy only carries hi domains", http.StatusForbidden)
			return
		}
		s.api.ServeHTTP(w, r)
		return
	}
	if r.Method == http.MethodConnect {
		s.connect(w, r, host)
		return
	}
	if h := s.sites[host]; h != nil {
		limit := int64(256 << 10)
		if host == "img.hi" && r.URL.Path == "/upload" {
			limit = 101 << 20 // the page itself checks further
		} else if host == videoSite && r.URL.Path == "/upload" {
			limit = maxVideoFile + 100<<20
		}
		r.Body = http.MaxBytesReader(w, r.Body, limit)
		h.ServeHTTP(w, r)
		return
	}
	if !s.homepage(w, r, host) {
		s.proxy.ServeHTTP(w, r)
	}
}

// connect handles CONNECT, which browsers use for WebSockets through a proxy.
// The inner connection is served as plain HTTP pinned to the requested host.
func (s *Server) connect(w http.ResponseWriter, r *http.Request, host string) {
	if _, port, _ := net.SplitHostPort(r.Host); port != "80" {
		http.Error(w, "only port 80 can be reached", http.StatusForbidden)
		return
	}
	conn, buf, err := w.(http.Hijacker).Hijack()
	if err != nil {
		return
	}
	conn.SetDeadline(time.Time{})
	if _, err := io.WriteString(conn, "HTTP/1.1 200 Connection established\r\n\r\n"); err != nil {
		conn.Close()
		return
	}
	inner := &http.Server{
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if proto.CleanHost(r.Host) != host || r.Method == http.MethodConnect {
				http.Error(w, "host mismatch", http.StatusMisdirectedRequest)
				return
			}
			s.ServeHTTP(w, r)
		}),
		ReadHeaderTimeout: 15 * time.Second, IdleTimeout: time.Minute, MaxHeaderBytes: 64 << 10,
		ErrorLog: log.New(io.Discard, "", 0),
	}
	inner.Serve(&oneConn{c: proto.BufConn{Conn: conn, R: buf.Reader}})
}

// oneConn is a listener that yields a single connection.
type oneConn struct {
	c    net.Conn
	done bool
}

func (l *oneConn) Accept() (net.Conn, error) {
	if l.done {
		return nil, io.EOF
	}
	l.done = true
	return l.c, nil
}
func (l *oneConn) Close() error   { return nil }
func (l *oneConn) Addr() net.Addr { return l.c.LocalAddr() }

// ---- shared page helpers ----

type page struct {
	Site, Title, CSRF string
	User              *User
	Notice, Problem   string
	Global, Forum     []Announcement
	Unread            int64  // private messages
	Refresh           bool   // reload the page every few seconds
	Images            string // where pictures may come from, see anyCSP
	D                 any
}

// Where the pictures on a page may come from: homepages use any address, the
// built-in sites only img.hi and hosehbo.hi. Videos always come from hosehbo.hi.
const (
	anyCSP    = "hi: http: https:"
	videoCSP  = "hi://" + videoSite + " http://" + videoSite
	hostedCSP = "hi://img.hi http://img.hi " + videoCSP
)

func withImages(from string) string {
	return "default-src 'none'; style-src 'unsafe-inline'; img-src " + from + "; media-src " + videoCSP + "; frame-ancestors 'none'"
}

func secure(w http.ResponseWriter) {
	h := w.Header()
	h.Set("Content-Type", "text/html; charset=utf-8")
	// The built-in sites use no scripts, images or frames at all.
	h.Set("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'")
	h.Set("X-Frame-Options", "DENY")
	h.Set("X-Content-Type-Options", "nosniff")
	h.Set("Referrer-Policy", "no-referrer")
	h.Set("Cache-Control", "no-store")
}

func (s *Server) render(w http.ResponseWriter, r *http.Request, status int, name string, p page) {
	p.Site = proto.CleanHost(r.Host)
	p.CSRF = csrf(w, r)
	if p.User == nil {
		p.User = s.user(r)
	}
	s.announce(&p)
	if p.Site == "forum.hi" && p.User != nil {
		p.Unread = s.st.Unread(p.User.ID)
	}
	secure(w)
	if p.Images != "" {
		w.Header().Set("Content-Security-Policy", withImages(p.Images))
	}
	w.WriteHeader(status)
	if err := s.tmpl.ExecuteTemplate(w, name, p); err != nil {
		log.Printf("template %s: %v", name, err)
	}
}

func (s *Server) message(w http.ResponseWriter, status int, site, title, text string) {
	p := page{Site: site, Title: title, D: text}
	if builtin[site] {
		s.announce(&p)
	}
	secure(w)
	w.WriteHeader(status)
	s.tmpl.ExecuteTemplate(w, "message", p)
}

// announce adds the announcements that belong on the page's site.
func (s *Server) announce(p *page) {
	var err error
	if p.Global, err = s.st.Announcements(scopeGlobal); err == nil && p.Site == "forum.hi" {
		p.Forum, err = s.st.Announcements(scopeForum)
	}
	if err != nil {
		log.Printf("announcements: %v", err)
	}
}

// button renders a form holding a single submit button. Each action gets its own
// form because old browsers mishandle the value of a <button>.
func button(csrf, action, label string, fields ...any) template.HTML {
	e := template.HTMLEscapeString
	var b strings.Builder
	b.WriteString(`<form class="one" method="post" action="` + e(action) + `"><input type="hidden" name="csrf" value="` + e(csrf) + `">`)
	for i := 0; i+1 < len(fields); i += 2 {
		b.WriteString(`<input type="hidden" name="` + e(fmt.Sprint(fields[i])) + `" value="` + e(fmt.Sprint(fields[i+1])) + `">`)
	}
	b.WriteString(`<input type="submit" class="btn" value="` + e(label) + `"></form>`)
	return template.HTML(b.String())
}

// fail shows user errors as they are and hides the details of everything else.
func (s *Server) fail(w http.ResponseWriter, r *http.Request, err error) {
	var u errUser
	if errors.As(err, &u) {
		s.message(w, 400, proto.CleanHost(r.Host), "That did not work", string(u))
		return
	}
	log.Printf("%s %s%s: %v", r.Method, r.Host, r.URL.Path, err)
	s.message(w, 500, proto.CleanHost(r.Host), "Server error", "Something went wrong on the central server.")
}

func (s *Server) notFound(w http.ResponseWriter, r *http.Request) {
	s.message(w, 404, proto.CleanHost(r.Host), "Not found", "There is no such page.")
}

func setCookie(w http.ResponseWriter, name, val string, age int) {
	http.SetCookie(w, &http.Cookie{Name: name, Value: val, Path: "/", MaxAge: age, HttpOnly: true, SameSite: http.SameSiteLaxMode})
}

func (s *Server) user(r *http.Request) *User {
	c, err := r.Cookie("session")
	if err != nil {
		return nil
	}
	u, err := s.st.SessionUser(c.Value, proto.CleanHost(r.Host))
	if err != nil {
		log.Printf("session: %v", err)
	}
	return u
}

func (s *Server) signIn(w http.ResponseWriter, r *http.Request, u *User) error {
	t, err := s.st.NewSession(u.ID, proto.CleanHost(r.Host))
	if err == nil {
		setCookie(w, "session", t, sessionLife)
	}
	return err
}

func (s *Server) signOut(w http.ResponseWriter, r *http.Request) {
	if c, err := r.Cookie("session"); err == nil {
		s.st.EndSession(c.Value)
	}
	setCookie(w, "session", "", -1)
}

// csrf returns the form token, which mirrors a host-only random cookie.
func csrf(w http.ResponseWriter, r *http.Request) string {
	if c, err := r.Cookie("csrf"); err == nil && len(c.Value) == 64 {
		return c.Value
	}
	t := randomToken()
	setCookie(w, "csrf", t, sessionLife)
	return t
}

func csrfOK(r *http.Request) bool {
	c, err := r.Cookie("csrf")
	return err == nil && len(c.Value) == 64 && subtle.ConstantTimeCompare([]byte(c.Value), []byte(r.PostFormValue("csrf"))) == 1
}

// form wraps a POST handler with the token check and error reporting.
func (s *Server) form(f func(http.ResponseWriter, *http.Request) error) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if !csrfOK(r) {
			s.message(w, 403, proto.CleanHost(r.Host), "Form expired", "Go back, reload the page and try again. Cookies must be enabled.")
			return
		}
		if err := f(w, r); err != nil {
			s.fail(w, r, err)
		}
	}
}

func (s *Server) get(f func(http.ResponseWriter, *http.Request) error) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if err := f(w, r); err != nil {
			s.fail(w, r, err)
		}
	}
}

// redirect writes hi:// targets as http://. Hi Browser shows both as hi://, and the
// web views in the mobile apps can only follow the latter.
func redirect(w http.ResponseWriter, to string) {
	if rest, ok := strings.CutPrefix(to, "hi://"); ok {
		to = "http://" + rest
	}
	w.Header().Set("Location", to)
	w.WriteHeader(http.StatusSeeOther)
}

var urlRE = regexp.MustCompile(`\b(?:hi|https?)://[^\s<>"']+[^\s<>"'.,;:!?)]`)

// soft escapes text and adds places where a very long word may wrap, so that it
// cannot stretch the page. Old browsers understand <wbr> but no CSS for this.
func soft(text string) string {
	var b strings.Builder
	start, run := 0, 0
	for i, r := range text {
		if unicode.IsSpace(r) {
			run = 0
			continue
		}
		if run++; run > 24 {
			b.WriteString(template.HTMLEscapeString(text[start:i]) + "<wbr>")
			start, run = i, 1
		}
	}
	b.WriteString(template.HTMLEscapeString(text[start:]))
	return b.String()
}

// linkify escapes text, turns addresses into links and keeps line breaks. With
// embed, addresses of pictures on img.hi and videos on hosehbo.hi become those.
func linkify(text string, embed bool) template.HTML {
	var b strings.Builder
	last := 0
	for _, m := range urlRE.FindAllStringIndex(text, -1) {
		b.WriteString(soft(text[last:m[0]]))
		last = m[1]
		if src, about, ok := hostedImage(text[m[0]:m[1]]); ok && embed {
			b.WriteString(string(imageTag(src, about)))
			continue
		}
		if v, ok := hostedVideo(text[m[0]:m[1]]); ok && embed {
			b.WriteString(string(v))
			continue
		}
		u := template.HTMLEscapeString(text[m[0]:m[1]])
		b.WriteString(`<a rel="nofollow noreferrer" href="` + u + `">` + soft(text[m[0]:m[1]]) + `</a>`)
	}
	b.WriteString(soft(text[last:]))
	return template.HTML(strings.ReplaceAll(b.String(), "\n", "<br>\n"))
}

// ---- rate limiting ----

type limiter struct {
	mu   sync.Mutex
	hits map[string][]time.Time
}

func newLimiter() *limiter {
	l := &limiter{hits: map[string][]time.Time{}}
	go func() {
		for range time.Tick(10 * time.Minute) {
			l.mu.Lock()
			for k, h := range l.hits {
				if time.Since(h[len(h)-1]) > time.Hour {
					delete(l.hits, k)
				}
			}
			l.mu.Unlock()
		}
	}()
	return l
}

// allow permits max events per window for a key.
func (l *limiter) allow(key string, max int, window time.Duration) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	h := l.hits[key]
	for len(h) > 0 && time.Since(h[0]) > window {
		h = h[1:]
	}
	if len(h) >= max {
		l.hits[key] = h
		return false
	}
	l.hits[key] = append(h, time.Now())
	return true
}

var errSlow = errUser("Too many attempts. Wait a few minutes and try again.")

func ip(r *http.Request) string {
	h, _, _ := net.SplitHostPort(r.RemoteAddr)
	return h
}

// ---- API for proxy apps ----

func jsonOut(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	json.NewEncoder(w).Encode(v)
}

func jsonError(w http.ResponseWriter, status int, msg string) {
	jsonOut(w, status, proto.Error{Error: msg})
}

func (s *Server) apiRoutes() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("GET /{$}", func(w http.ResponseWriter, r *http.Request) {
		s.message(w, 200, "hi", "hi central server", "This is the hub of the hi network. Open hi://accounts.hi in the browser to begin.")
	})
	m.HandleFunc("GET /_hi/tlds", func(w http.ResponseWriter, r *http.Request) {
		jsonOut(w, 200, proto.TLDList{TLDs: proto.TLDs()})
	})
	m.HandleFunc("POST /_hi/link/start", s.linkStart)
	m.HandleFunc("POST /_hi/link/poll", s.linkPoll)
	m.HandleFunc("POST /_hi/signin", s.signInFinish)
	auth := func(f func(http.ResponseWriter, *http.Request, *User, int64)) http.HandlerFunc {
		return func(w http.ResponseWriter, r *http.Request) {
			tok, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
			if !ok {
				jsonError(w, 401, "this app is not linked to an account")
				return
			}
			u, dev, err := s.st.DeviceUser(tok)
			if err != nil {
				jsonError(w, 500, "server error")
				return
			}
			if u == nil {
				jsonError(w, 401, "this app is no longer linked to an account")
				return
			}
			f(w, r, u, dev)
		}
	}
	m.HandleFunc("GET /_hi/tunnel", auth(s.serveTunnel))
	m.HandleFunc("GET /_hi/me", auth(func(w http.ResponseWriter, r *http.Request, u *User, _ int64) {
		ds, err := s.st.Domains(`WHERE owner_id=? ORDER BY name`, u.ID)
		if err != nil {
			jsonError(w, 500, "server error")
			return
		}
		me := proto.Me{Username: u.Username, Domains: []string{}}
		for _, d := range ds {
			me.Domains = append(me.Domains, d.Name)
		}
		jsonOut(w, 200, me)
	}))
	m.HandleFunc("GET /_hi/check", auth(func(w http.ResponseWriter, r *http.Request, u *User, _ int64) {
		name, err := proto.ParseDomain(r.FormValue("domain"))
		if err != nil {
			jsonError(w, 400, err.Error())
			return
		}
		c, err := s.st.Check(name, u)
		if err != nil {
			jsonError(w, 500, "server error")
			return
		}
		jsonOut(w, 200, c)
	}))
	change := func(f func(string, *User) error) http.HandlerFunc {
		return auth(func(w http.ResponseWriter, r *http.Request, u *User, _ int64) {
			name, err := proto.ParseDomain(r.FormValue("domain"))
			if err == nil {
				err = f(name, u)
			}
			if err != nil {
				jsonError(w, 400, err.Error())
				return
			}
			jsonOut(w, 200, struct{}{})
		})
	}
	m.HandleFunc("POST /_hi/claim", change(s.st.Claim))
	m.HandleFunc("POST /_hi/release", change(func(n string, u *User) error { return s.st.Release(n, u.ID) }))
	m.HandleFunc("POST /_hi/unlink", auth(func(w http.ResponseWriter, r *http.Request, u *User, dev int64) {
		s.unlink(u.ID, dev)
		jsonOut(w, 200, struct{}{})
	}))
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		r.Body = http.MaxBytesReader(w, r.Body, 64<<10)
		m.ServeHTTP(w, r)
	})
}

func (s *Server) unlink(uid, dev int64) error {
	if _, err := s.st.db.Exec(`DELETE FROM devices WHERE id=? AND user_id=?`, dev, uid); err != nil {
		return err
	}
	s.reg.closeWhere(func(t *tunnel) bool { return t.device == dev && t.user == uid })
	return nil
}

// Link codes avoid characters that are easily confused.
const codeChars = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"

func linkCode() string {
	b := make([]byte, 0, 9)
	for i := 0; i < 8; i++ {
		if i == 4 {
			b = append(b, '-')
		}
		n, err := rand.Int(rand.Reader, big.NewInt(int64(len(codeChars))))
		if err != nil {
			panic(err)
		}
		b = append(b, codeChars[n.Int64()])
	}
	return string(b)
}

func (s *Server) prune() {
	for k, l := range s.links {
		if time.Now().After(l.expires) {
			delete(s.links, k)
		}
	}
	for k, c := range s.codes {
		if time.Now().After(c.expires) {
			delete(s.codes, k)
		}
	}
}

func (s *Server) linkStart(w http.ResponseWriter, r *http.Request) {
	if !s.lim.allow("link "+ip(r), 20, 10*time.Minute) {
		jsonError(w, 429, string(errSlow))
		return
	}
	name := strings.TrimSpace(r.FormValue("device"))
	if name == "" {
		name = "proxy app"
	}
	if len(name) > 60 {
		name = name[:60]
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.prune()
	code := linkCode()
	for s.links[code] != nil {
		code = linkCode()
	}
	l := &linkReq{device: strings.ToValidUTF8(name, ""), poll: randomToken(), expires: time.Now().Add(10 * time.Minute)}
	s.links[code] = l
	jsonOut(w, 200, proto.LinkStart{Code: code, Poll: l.poll, URL: "hi://accounts.hi/link"})
}

func (s *Server) linkPoll(w http.ResponseWriter, r *http.Request) {
	poll := r.FormValue("poll")
	s.mu.Lock()
	defer s.mu.Unlock()
	s.prune()
	for code, l := range s.links {
		if subtle.ConstantTimeCompare([]byte(l.poll), []byte(poll)) != 1 {
			continue
		}
		if l.user == nil {
			jsonOut(w, 200, proto.LinkPoll{Status: "pending"})
			return
		}
		tok, err := s.st.NewDevice(l.user.ID, l.device)
		if err != nil {
			jsonError(w, 500, "server error")
			return
		}
		delete(s.links, code)
		jsonOut(w, 200, proto.LinkPoll{Status: "linked", Token: tok, Username: l.user.Username})
		return
	}
	jsonOut(w, 200, proto.LinkPoll{Status: "expired"})
}
