package server

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net"
	"net/http"
	"net/http/httputil"
	"net/url"
	"strings"
	"sync"
	"time"

	"github.com/hashicorp/yamux"

	"hi/internal/proto"
)

type tunnel struct {
	sess   *yamux.Session
	user   int64
	device int64
	since  int64
}

// registry knows which connected proxy app serves which domain.
type registry struct {
	mu      sync.Mutex
	tunnels map[*tunnel]bool
	domains map[string]*tunnel
}

func newRegistry() *registry {
	return &registry{tunnels: map[*tunnel]bool{}, domains: map[string]*tunnel{}}
}

func (r *registry) add(t *tunnel) {
	r.mu.Lock()
	r.tunnels[t] = true
	r.mu.Unlock()
}

func (r *registry) remove(t *tunnel) {
	r.mu.Lock()
	delete(r.tunnels, t)
	for d, x := range r.domains {
		if x == t {
			delete(r.domains, d)
		}
	}
	r.mu.Unlock()
}

// set replaces the domains served by t. If another tunnel of the same owner
// served one of them, the newest tunnel wins.
func (r *registry) set(t *tunnel, names []string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if !r.tunnels[t] {
		return
	}
	for d, x := range r.domains {
		if x == t {
			delete(r.domains, d)
		}
	}
	for _, d := range names {
		r.domains[d] = t
	}
}

// find returns the tunnel for a domain only if it belongs to the current owner.
func (r *registry) find(name string, owner int64) *tunnel {
	r.mu.Lock()
	defer r.mu.Unlock()
	if t := r.domains[name]; t != nil && t.user == owner {
		return t
	}
	return nil
}

func (r *registry) deviceOnline(id int64) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	for t := range r.tunnels {
		if t.device == id {
			return true
		}
	}
	return false
}

func (r *registry) closeWhere(match func(*tunnel) bool) {
	r.mu.Lock()
	var hit []*tunnel
	for t := range r.tunnels {
		if match(t) {
			hit = append(hit, t)
		}
	}
	r.mu.Unlock()
	for _, t := range hit {
		t.sess.Close()
	}
}

func (s *Server) serveTunnel(w http.ResponseWriter, r *http.Request, u *User, dev int64) {
	if !strings.EqualFold(r.Header.Get("Upgrade"), proto.UpgradeName) {
		jsonError(w, http.StatusUpgradeRequired, "expected Upgrade: "+proto.UpgradeName)
		return
	}
	conn, buf, err := w.(http.Hijacker).Hijack()
	if err != nil {
		jsonError(w, 500, "cannot upgrade")
		return
	}
	defer conn.Close()
	conn.SetDeadline(time.Time{})
	if _, err := io.WriteString(conn, "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: "+proto.UpgradeName+"\r\n\r\n"); err != nil {
		return
	}
	cfg := yamux.DefaultConfig()
	cfg.LogOutput = io.Discard
	sess, err := yamux.Server(proto.BufConn{Conn: conn, R: buf.Reader}, cfg)
	if err != nil {
		return
	}
	defer sess.Close()
	t := &tunnel{sess: sess, user: u.ID, device: dev, since: now()}
	s.reg.add(t)
	defer s.reg.remove(t)

	ctl, err := sess.Accept()
	if err != nil {
		return
	}
	log.Printf("tunnel up: %s device %d", u.Username, dev)
	defer log.Printf("tunnel down: %s device %d", u.Username, dev)
	enc := json.NewEncoder(ctl)
	for {
		line, err := proto.ReadLine(ctl, 64<<10)
		if err != nil {
			return
		}
		var req proto.TunnelSet
		if json.Unmarshal([]byte(line), &req) != nil || len(req.Domains) > 500 {
			return
		}
		reply := proto.TunnelReply{Results: map[string]string{}, TLDs: proto.TLDs()}
		var live []string
		for _, raw := range req.Domains {
			reply.Results[raw] = s.tunnelDomain(raw, u)
			if reply.Results[raw] == "" {
				live = append(live, raw)
			}
		}
		s.reg.set(t, live)
		if enc.Encode(reply) != nil {
			return
		}
	}
}

// tunnelDomain says why u may not serve name, or "" if they may.
func (s *Server) tunnelDomain(raw string, u *User) string {
	name, err := proto.ParseDomain(raw)
	if err != nil || name != raw {
		return "invalid name"
	}
	c, err := s.st.Check(name, u)
	switch {
	case err != nil:
		return "server error"
	case !c.Yours && c.Available:
		return "not registered to you yet"
	case c.Reason != "":
		return c.Reason
	}
	return ""
}

var errOffline = errors.New("offline")

// dialSite opens a stream to the proxy app that serves a domain right now.
func (s *Server) dialSite(_ context.Context, _, addr string) (net.Conn, error) {
	host := proto.CleanHost(addr)
	owner, err := s.st.Route(host)
	if err != nil {
		return nil, err
	}
	t := s.reg.find(host, owner)
	if owner == 0 || t == nil {
		return nil, errOffline
	}
	c, err := t.sess.Open()
	if err != nil {
		return nil, errOffline
	}
	if _, err := io.WriteString(c, host+"\n"); err != nil {
		c.Close()
		return nil, errOffline
	}
	return c, nil
}

// newSiteProxy forwards requests through the owner's tunnel. Each request gets
// its own stream, so a pooled connection can never outlive a change of owner.
func (s *Server) newSiteProxy() *httputil.ReverseProxy {
	return &httputil.ReverseProxy{
		Rewrite: func(p *httputil.ProxyRequest) {
			host := proto.CleanHost(p.In.Host)
			p.SetURL(&url.URL{Scheme: "http", Host: host})
			p.Out.Host = host
		},
		Transport: &http.Transport{
			DisableKeepAlives:     true,
			DisableCompression:    true,
			ResponseHeaderTimeout: 2 * time.Minute,
			DialContext:           s.dialSite,
		},
		ModifyResponse: func(r *http.Response) error {
			if rest, ok := strings.CutPrefix(r.Header.Get("Location"), "hi://"); ok {
				r.Header.Set("Location", "http://"+rest) // see redirect
			}
			return nil
		},
		ErrorLog: log.New(io.Discard, "", 0),
		ErrorHandler: func(w http.ResponseWriter, r *http.Request, err error) {
			host := proto.CleanHost(r.Host)
			d, derr := s.st.Domain(host)
			switch {
			case derr != nil:
				s.message(w, 500, host, "Server error", "The central server could not look up this domain.")
			case d == nil:
				s.message(w, 404, host, "Nobody owns "+host, "This domain is not registered. You can claim it with the hi proxy app.")
			case d.Suspended:
				s.message(w, 451, host, host+" is suspended", "The administrator has suspended this domain.")
			case errors.Is(err, errOffline):
				s.message(w, 503, host, host+" is offline", "The owner's proxy app is not connected right now.")
			default:
				s.message(w, 502, host, host+" did not answer", "The proxy app is connected, but the program behind it did not respond.")
			}
		},
	}
}
