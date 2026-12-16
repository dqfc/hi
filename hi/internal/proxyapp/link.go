package proxyapp

import (
	"context"
	"errors"
	"net/url"
	"os"
	"runtime"
	"time"

	"hi/internal/proto"
)

// StartLink asks the central server for a code to show to the person.
func StartLink(s *ConfigStore) (proto.LinkStart, error) {
	c, _ := s.Watch()
	host, _ := os.Hostname()
	var l proto.LinkStart
	err := API(c, "POST", "link/start", url.Values{"device": {host + " (" + runtime.GOOS + ")"}}, &l)
	return l, err
}

// FinishLink waits until the code is approved on accounts.hi and stores the
// token it yields.
func FinishLink(ctx context.Context, s *ConfigStore, l proto.LinkStart) error {
	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(2 * time.Second):
		}
		c, _ := s.Watch()
		var p proto.LinkPoll
		if err := API(c, "POST", "link/poll", url.Values{"poll": {l.Poll}}, &p); err != nil {
			continue // a network blip; the code itself expires
		}
		switch p.Status {
		case "linked":
			return s.Update(func(c *Config) error {
				c.Token, c.Username = p.Token, p.Username
				return nil
			})
		case "expired":
			return errors.New("the code expired; start again")
		}
	}
}

func Unlink(s *ConfigStore) error {
	c, _ := s.Watch()
	if c.Token != "" {
		if err := API(c, "POST", "unlink", nil, nil); err != nil && !errors.Is(err, ErrUnlinked) {
			return err
		}
	}
	return s.Update(func(c *Config) error {
		c.Token, c.Username = "", ""
		return nil
	})
}
