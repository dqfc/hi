// Package proxyapp is the hi proxy app: it links to an account, claims domains
// and forwards each one to a port on this computer.
package proxyapp

import (
	"bufio"
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"strings"
	"time"

	"github.com/hashicorp/yamux"

	"hi/internal/proto"
)

var ErrUnlinked = errors.New("this app is not linked to an account")

// API calls the central server.
func API(c Config, method, path string, form url.Values, out any) error {
	tc, err := proto.ClientTLS(c.Server)
	if err != nil {
		return err
	}
	h := &http.Client{Timeout: 20 * time.Second, Transport: &http.Transport{TLSClientConfig: tc, DisableKeepAlives: true}}
	u := "https://" + c.Server + proto.APIPrefix + path
	var body io.Reader
	if method == "GET" {
		u += "?" + form.Encode()
	} else {
		body = strings.NewReader(form.Encode())
	}
	req, err := http.NewRequest(method, u, body)
	if err != nil {
		return err
	}
	if body != nil {
		req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	}
	if c.Token != "" {
		req.Header.Set("Authorization", "Bearer "+c.Token)
	}
	res, err := h.Do(req)
	if err != nil {
		return fmt.Errorf("cannot reach the central server: %w", err)
	}
	defer res.Body.Close()
	if res.StatusCode == http.StatusUnauthorized {
		return ErrUnlinked
	}
	if res.StatusCode != 200 {
		var e proto.Error
		if json.NewDecoder(res.Body).Decode(&e) != nil || e.Error == "" {
			e.Error = "the central server answered " + res.Status
		}
		return errors.New(e.Error)
	}
	if out == nil {
		return nil
	}
	return json.NewDecoder(res.Body).Decode(out)
}

// dialTunnel opens the multiplexed connection to the central server.
func dialTunnel(ctx context.Context, c Config) (*yamux.Session, error) {
	tc, err := proto.ClientTLS(c.Server)
	if err != nil {
		return nil, err
	}
	d := tls.Dialer{NetDialer: &net.Dialer{Timeout: 15 * time.Second}, Config: tc}
	conn, err := d.DialContext(ctx, "tcp", c.Server)
	if err != nil {
		return nil, err
	}
	conn.SetDeadline(time.Now().Add(20 * time.Second))
	fmt.Fprintf(conn, "GET %stunnel HTTP/1.1\r\nHost: %s\r\nConnection: Upgrade\r\nUpgrade: %s\r\nAuthorization: Bearer %s\r\n\r\n",
		proto.APIPrefix, c.Server, proto.UpgradeName, c.Token)
	br := bufio.NewReader(conn)
	res, err := http.ReadResponse(br, nil)
	if err != nil {
		conn.Close()
		return nil, err
	}
	if res.StatusCode != http.StatusSwitchingProtocols {
		conn.Close()
		if res.StatusCode == http.StatusUnauthorized {
			return nil, ErrUnlinked
		}
		return nil, errors.New("the central server answered " + res.Status)
	}
	conn.SetDeadline(time.Time{})
	cfg := yamux.DefaultConfig()
	cfg.LogOutput = io.Discard
	s, err := yamux.Client(proto.BufConn{Conn: conn, R: br}, cfg)
	if err != nil {
		conn.Close()
	}
	return s, err
}

// Engine keeps the tunnel up and follows changes to the configuration.
type Engine struct {
	store  *ConfigStore
	status statusBox
}

func NewEngine(s *ConfigStore) *Engine { return &Engine{store: s} }

func (e *Engine) Run(ctx context.Context) {
	wait := time.Second
	for ctx.Err() == nil {
		c, changed := e.store.Watch()
		if c.Token == "" {
			e.status.set("not linked", nil)
			select {
			case <-changed:
			case <-ctx.Done():
			}
			continue
		}
		start := time.Now()
		err := e.session(ctx, c)
		if ctx.Err() != nil {
			return
		}
		if errors.Is(err, ErrUnlinked) {
			e.store.Update(func(n *Config) error {
				if n.Token == c.Token {
					n.Token, n.Username = "", ""
				}
				return nil
			})
			continue
		}
		if time.Since(start) > time.Minute {
			wait = time.Second
		}
		e.status.set(fmt.Sprintf("disconnected, retrying (%v)", err), nil)
		select {
		case <-time.After(wait):
		case <-ctx.Done():
		}
		wait = min(wait*2, 30*time.Second)
	}
}

func (e *Engine) session(ctx context.Context, c Config) error {
	e.status.set("connecting", nil)
	s, err := dialTunnel(ctx, c)
	if err != nil {
		return err
	}
	defer s.Close()
	stop := context.AfterFunc(ctx, func() { s.Close() })
	defer stop()
	ctl, err := s.Open()
	if err != nil {
		return err
	}
	go func() {
		for {
			st, err := s.Accept()
			if err != nil {
				return
			}
			go e.serve(st)
		}
	}()
	dec := json.NewDecoder(ctl)
	for {
		now, changed := e.store.Watch()
		if now.Token != c.Token || now.Server != c.Server {
			return errors.New("settings changed")
		}
		set := proto.TunnelSet{Domains: []string{}}
		for _, f := range now.Forwards {
			if !f.Paused {
				set.Domains = append(set.Domains, f.Domain)
			}
		}
		ctl.SetDeadline(time.Now().Add(20 * time.Second))
		if err := json.NewEncoder(ctl).Encode(set); err != nil {
			return err
		}
		var rep proto.TunnelReply
		if err := dec.Decode(&rep); err != nil {
			return err
		}
		proto.SetTLDs(rep.TLDs)
		e.status.set("connected", rep.Results)
		select {
		case <-changed:
		// Ask again now and then, so suspensions and transfers show up here.
		case <-time.After(time.Minute):
		case <-s.CloseChan():
			return errors.New("connection lost")
		}
	}
}

// serve connects one incoming stream to the local port behind its domain.
func (e *Engine) serve(st net.Conn) {
	defer st.Close()
	st.SetReadDeadline(time.Now().Add(15 * time.Second))
	domain, err := proto.ReadLine(st, 300)
	if err != nil {
		return
	}
	st.SetReadDeadline(time.Time{})
	c, _ := e.store.Watch()
	port := 0
	for _, f := range c.Forwards {
		if f.Domain == domain && !f.Paused {
			port = f.Port
		}
	}
	if port == 0 {
		return
	}
	local, err := dialLocal(port)
	if err != nil {
		msg := fmt.Sprintf("Nothing is listening on the port behind %s.\n", domain)
		// Read the request first, so the answer is not lost to a reset.
		http.ReadRequest(bufio.NewReader(st))
		fmt.Fprintf(st, "HTTP/1.1 502 Bad Gateway\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", len(msg), msg)
		return
	}
	defer local.Close()
	done := make(chan struct{})
	go func() {
		io.Copy(local, st)
		// The central server only half-closes once it is finished with us.
		if t, ok := local.(*net.TCPConn); ok {
			t.CloseWrite()
		}
		close(done)
	}()
	io.Copy(st, local)
	st.Close()
	local.Close()
	<-done
}

// dialLocal tries IPv4 then IPv6, since some dev servers listen on ::1 only.
func dialLocal(port int) (net.Conn, error) {
	c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", port), 5*time.Second)
	if err != nil {
		c, err = net.DialTimeout("tcp", fmt.Sprintf("[::1]:%d", port), 5*time.Second)
	}
	return c, err
}
