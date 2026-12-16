package proxyapp

import (
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"net/url"
	"os"
	"path/filepath"
	"sync"
	"time"

	"hi/internal/proto"
)

type Forward struct {
	Port   int    `json:"port"`
	Domain string `json:"domain"`
	Paused bool   `json:"paused,omitempty"`
}

type Config struct {
	Server   string    `json:"server"`
	Username string    `json:"username,omitempty"`
	Token    string    `json:"token,omitempty"`
	UIKey    string    `json:"ui_key"`
	Forwards []Forward `json:"forwards"`
}

// ConfigStore is the settings file. The command line and a running app may both
// change it, so the running app also watches the file.
type ConfigStore struct {
	path string

	mu      sync.Mutex
	c       Config
	mtime   time.Time
	changed chan struct{}
}

func DefaultPath() (string, error) {
	d, err := os.UserConfigDir()
	return filepath.Join(d, "hi-proxy", "config.json"), err
}

func OpenConfig(path string) (*ConfigStore, error) {
	s := &ConfigStore{path: path, changed: make(chan struct{})}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return nil, err
	}
	if err := s.load(); err != nil {
		return nil, err
	}
	if s.c.UIKey == "" {
		if err := s.Update(func(c *Config) error {
			b := make([]byte, 16)
			if _, err := rand.Read(b); err != nil {
				return err
			}
			c.UIKey = hex.EncodeToString(b)
			return nil
		}); err != nil {
			return nil, err
		}
	}
	return s, nil
}

func (s *ConfigStore) load() error {
	st, err := os.Stat(s.path)
	if os.IsNotExist(err) {
		s.c.Server = proto.DefaultServer
		return nil
	} else if err != nil {
		return err
	}
	b, err := os.ReadFile(s.path)
	if err != nil {
		return err
	}
	var c Config
	if err := json.Unmarshal(b, &c); err != nil {
		return fmt.Errorf("%s: %w", s.path, err)
	}
	if c.Server == "" {
		c.Server = proto.DefaultServer
	}
	s.c, s.mtime = c, st.ModTime()
	return nil
}

func (s *ConfigStore) notify() {
	close(s.changed)
	s.changed = make(chan struct{})
}

// Watch returns the settings and a channel that closes when they next change.
func (s *ConfigStore) Watch() (Config, <-chan struct{}) {
	s.mu.Lock()
	defer s.mu.Unlock()
	c := s.c
	c.Forwards = append([]Forward(nil), s.c.Forwards...)
	return c, s.changed
}

// Update re-reads the file, applies f and replaces the file atomically.
func (s *ConfigStore) Update(f func(*Config) error) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.load(); err != nil {
		return err
	}
	c := s.c
	c.Forwards = append([]Forward(nil), s.c.Forwards...)
	if err := f(&c); err != nil {
		return err
	}
	b, err := json.MarshalIndent(c, "", "  ")
	if err != nil {
		return err
	}
	tmp := s.path + ".new"
	if err := os.WriteFile(tmp, append(b, '\n'), 0o600); err != nil {
		return err
	}
	if err := os.Rename(tmp, s.path); err != nil {
		return err
	}
	s.c = c
	if st, err := os.Stat(s.path); err == nil {
		s.mtime = st.ModTime()
	}
	s.notify()
	return nil
}

// Poll picks up changes made by another process.
func (s *ConfigStore) Poll() {
	for range time.Tick(2 * time.Second) {
		s.mu.Lock()
		if st, err := os.Stat(s.path); err == nil && !st.ModTime().Equal(s.mtime) {
			if s.load() == nil {
				s.notify()
			}
		}
		s.mu.Unlock()
	}
}

// AddForward checks the domain with the central server, claims it if it is
// free, and saves the mapping.
func AddForward(s *ConfigStore, port int, domain string) error {
	if port < 1 || port > 65535 {
		return errors.New("the port must be between 1 and 65535")
	}
	name, err := proto.ParseDomain(domain)
	if err != nil {
		return err
	}
	c, _ := s.Watch()
	if c.Token == "" {
		return ErrUnlinked
	}
	for _, f := range c.Forwards {
		if f.Domain == name {
			return fmt.Errorf("%s already forwards to port %d; remove it first", name, f.Port)
		}
	}
	if err := API(c, "POST", "claim", url.Values{"domain": {name}}, nil); err != nil {
		return err
	}
	return s.Update(func(c *Config) error {
		c.Forwards = append(c.Forwards, Forward{Port: port, Domain: name})
		return nil
	})
}

// RemoveForward stops forwarding. The domain stays registered to its owner.
func RemoveForward(s *ConfigStore, domain string) error {
	return s.Update(func(c *Config) error {
		for i, f := range c.Forwards {
			if f.Domain == domain {
				c.Forwards = append(c.Forwards[:i], c.Forwards[i+1:]...)
				return nil
			}
		}
		return errors.New(domain + " is not being forwarded")
	})
}

type statusBox struct {
	mu      sync.Mutex
	text    string
	results map[string]string
}

func (b *statusBox) set(text string, results map[string]string) {
	b.mu.Lock()
	b.text, b.results = text, results
	b.mu.Unlock()
}

func (b *statusBox) get() (string, map[string]string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.text, b.results
}
