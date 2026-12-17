package proxyapp

import (
	"context"
	"crypto/subtle"
	_ "embed"
	"html/template"
	"net"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"sync"

	"hi/internal/proto"
)

//go:embed ui.html
var uiHTML string

var uiTmpl = template.Must(template.New("ui").Parse(uiHTML))

// UI is the control page, served on the loopback interface only.
type UI struct {
	store  *ConfigStore
	engine *Engine

	mu      sync.Mutex
	link    *proto.LinkStart
	linkErr string
	cancel  context.CancelFunc
}

func NewUI(s *ConfigStore, e *Engine) *UI { return &UI{store: s, engine: e} }

type uiRow struct {
	Forward
	State string
}

func (u *UI) page(w http.ResponseWriter, notice, problem string) {
	c, _ := u.store.Watch()
	status, results := u.engine.status.get()
	var rows []uiRow
	for _, f := range c.Forwards {
		st := status
		if f.Paused {
			st = "paused"
		} else if why, ok := results[f.Domain]; ok {
			if st = why; why == "" {
				st = "online"
			}
		}
		rows = append(rows, uiRow{f, st})
	}
	u.mu.Lock()
	link, linkErr := u.link, u.linkErr
	u.mu.Unlock()
	if problem == "" {
		problem = linkErr
	}
	h := w.Header()
	h.Set("Content-Type", "text/html; charset=utf-8")
	h.Set("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'")
	h.Set("X-Frame-Options", "DENY")
	h.Set("Referrer-Policy", "no-referrer")
	h.Set("Cache-Control", "no-store")
	uiTmpl.Execute(w, map[string]any{"C": c, "Status": status, "Rows": rows, "Link": link, "Notice": notice, "Problem": problem, "TLDs": proto.TLDText()})
}

func (u *UI) startLink() error {
	l, err := StartLink(u.store)
	if err != nil {
		return err
	}
	ctx, cancel := context.WithCancel(context.Background())
	u.mu.Lock()
	if u.cancel != nil {
		u.cancel()
	}
	u.link, u.linkErr, u.cancel = &l, "", cancel
	u.mu.Unlock()
	go func() {
		err := FinishLink(ctx, u.store, l)
		u.mu.Lock()
		defer u.mu.Unlock()
		if u.link == &l {
			u.link = nil
			if err != nil {
				u.linkErr = err.Error()
			}
		}
	}()
	return nil
}

func (u *UI) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	// Only accept loopback names, so a website cannot reach this page by
	// pointing its own domain at 127.0.0.1.
	if h, _, _ := net.SplitHostPort(r.Host); h != "127.0.0.1" && h != "localhost" {
		http.Error(w, "forbidden", http.StatusForbidden)
		return
	}
	c, _ := u.store.Watch()
	same := func(v string) bool { return subtle.ConstantTimeCompare([]byte(v), []byte(c.UIKey)) == 1 }
	if r.Method == "GET" && same(r.URL.Query().Get("key")) {
		http.SetCookie(w, &http.Cookie{Name: "hiproxy", Value: c.UIKey, Path: "/", HttpOnly: true, SameSite: http.SameSiteStrictMode, MaxAge: 365 * 24 * 3600})
		http.Redirect(w, r, "/", http.StatusSeeOther)
		return
	}
	if ck, err := r.Cookie("hiproxy"); err != nil || !same(ck.Value) {
		http.Error(w, "Open this page with: hi-proxy open", http.StatusForbidden)
		return
	}
	if r.Method == "GET" {
		if r.URL.Path != "/" {
			http.NotFound(w, r)
			return
		}
		u.page(w, "", "")
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 16<<10)
	if r.Method != "POST" || !same(r.PostFormValue("key")) {
		http.Error(w, "forbidden", http.StatusForbidden)
		return
	}
	domain := r.FormValue("domain")
	var err error
	notice := ""
	switch r.URL.Path {
	case "/link":
		err = u.startLink()
	case "/unlink":
		err, notice = Unlink(u.store), "This app is no longer linked."
	case "/check":
		var name string
		if name, err = proto.ParseName(domain); err == nil {
			var k proto.Check
			if err = API(c, "GET", "check", url.Values{"domain": {name}}, &k); err == nil {
				switch {
				case k.Yours:
					notice = name + " is already yours."
				case k.Available:
					notice = name + " is available."
				default:
					notice = name + " is not available: " + k.Reason + "."
				}
			}
		}
	case "/add":
		port, _ := strconv.Atoi(strings.TrimSpace(r.FormValue("port")))
		err, notice = AddForward(u.store, port, domain), "Added."
	case "/remove":
		err, notice = RemoveForward(u.store, domain), domain+" is no longer forwarded. It is still registered to you."
	case "/pause":
		err = u.store.Update(func(c *Config) error {
			for i := range c.Forwards {
				if c.Forwards[i].Domain == domain {
					c.Forwards[i].Paused = !c.Forwards[i].Paused
				}
			}
			return nil
		})
	default:
		http.NotFound(w, r)
		return
	}
	if err != nil {
		u.page(w, "", err.Error())
		return
	}
	u.page(w, notice, "")
}
