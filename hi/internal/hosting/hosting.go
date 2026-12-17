// Package hosting serves folders as static websites, each on its own port of
// this computer. It is the part of hi-host that every system shares.
package hosting

import (
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	"unicode/utf8"
)

// Site is one folder on one port. The port identifies it.
type Site struct {
	Dir     string `json:"dir"`
	Port    int    `json:"port"`
	Stopped bool   `json:"stopped,omitempty"`
	Scripts bool   `json:"scripts,omitempty"` // runs JavaScript pages
}

// URL is the address of the site on this computer.
func (s Site) URL() string { return "http://" + address(s.Port) + "/" }

// Status is a site and what it is doing now.
type Status struct {
	Site
	Running bool
	State   string
}

type entry struct {
	Site
	srv *http.Server // nil unless running
	err error        // why it could not start
	run atomic.Bool  // Scripts, for the running server
}

// Host runs the sites and keeps their list in a file.
type Host struct {
	Log  Log // every request to any site
	path string

	mu    sync.Mutex
	sites []*entry
	data  map[string]*siteData // by folder
}

type file struct {
	Sites []Site `json:"sites"`
}

func DefaultPath() (string, error) {
	d, err := os.UserConfigDir()
	return filepath.Join(d, "hi-host", "config.json"), err
}

// Open reads the list and starts every site that was not stopped. A site that
// cannot start stays in the list with its reason.
func Open(path string) (*Host, error) {
	h := &Host{path: path, data: map[string]*siteData{}}
	b, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return h, nil
	} else if err != nil {
		return nil, err
	}
	var f file
	if err := json.Unmarshal(b, &f); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	for _, s := range f.Sites {
		e := &entry{Site: s}
		if !s.Stopped {
			h.start(e)
		}
		h.sites = append(h.sites, e)
	}
	return h, nil
}

func (h *Host) save() error {
	f := file{Sites: []Site{}}
	for _, e := range h.sites {
		f.Sites = append(f.Sites, e.Site)
	}
	b, err := json.MarshalIndent(f, "", "  ")
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(h.path), 0o700); err != nil {
		return err
	}
	tmp := h.path + ".new"
	if err := os.WriteFile(tmp, append(b, '\n'), 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, h.path)
}

// Sites returns every site in the order they were added.
func (h *Host) Sites() []Status {
	h.mu.Lock()
	defer h.mu.Unlock()
	var out []Status
	for _, e := range h.sites {
		s := Status{Site: e.Site, Running: e.srv != nil, State: "Stopped"}
		if s.Running {
			s.State = "Running"
			if _, err := os.Stat(e.Dir); err != nil {
				s.State = "Running, but the folder is missing"
			} else if e.Scripts {
				s.State = "Running, with scripts"
			}
		} else if e.err != nil {
			s.State = "Not running: " + e.err.Error()
		}
		out = append(out, s)
	}
	return out
}

func (h *Host) find(port int) int {
	for i, e := range h.sites {
		if e.Port == port {
			return i
		}
	}
	return -1
}

// Add starts serving dir on port, and adds it to the list if that worked.
func (h *Host) Add(dir string, port int) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	if dir == "" {
		return errors.New("Choose a folder first.")
	}
	if !filepath.IsAbs(dir) || !utf8.ValidString(dir) {
		return errors.New("Write the whole path of the folder, or use Browse.")
	}
	if st, err := os.Stat(dir); err != nil || !st.IsDir() {
		return fmt.Errorf("There is no folder %s.", dir)
	}
	if port < 1 || port > 65535 {
		return errors.New("The port must be between 1 and 65535.")
	}
	if i := h.find(port); i >= 0 {
		return fmt.Errorf("Port %d already serves %s.", port, h.sites[i].Dir)
	}
	e := &entry{Site: Site{Dir: filepath.Clean(dir), Port: port}}
	if err := h.start(e); err != nil {
		return fmt.Errorf("Port %d: %w.", port, err)
	}
	h.sites = append(h.sites, e)
	if err := h.save(); err != nil {
		e.stop()
		h.sites = h.sites[:len(h.sites)-1]
		return err
	}
	return nil
}

// Remove stops a site and forgets it. The folder is not touched.
func (h *Host) Remove(port int) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	i := h.find(port)
	if i < 0 {
		return nil
	}
	h.sites[i].stop()
	h.sites = append(h.sites[:i], h.sites[i+1:]...)
	return h.save()
}

// SetRunning starts or stops a site, also for the next time hi-host opens.
func (h *Host) SetRunning(port int, on bool) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	i := h.find(port)
	if i < 0 {
		return nil
	}
	e := h.sites[i]
	e.stop()
	e.Stopped = !on
	var err error
	if on {
		if err = h.start(e); err != nil {
			err = fmt.Errorf("Port %d: %w.", port, err)
		}
	}
	return errors.Join(err, h.save())
}

// SetScripts lets the JavaScript pages of a site run, or stops them.
func (h *Host) SetScripts(port int, on bool) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	i := h.find(port)
	if i < 0 {
		return nil
	}
	h.sites[i].Scripts = on
	h.sites[i].run.Store(on)
	return h.save()
}

// NextPort suggests a port that is free.
func (h *Host) NextPort() int {
	h.mu.Lock()
	defer h.mu.Unlock()
	for p := 8080; p < 8180; p++ {
		if h.find(p) >= 0 {
			continue
		}
		if ln, err := net.Listen("tcp", address(p)); err == nil {
			ln.Close()
			return p
		}
	}
	return 8080
}

// address is on the loopback interface only: the public way in is hi-proxy.
func address(port int) string { return net.JoinHostPort("127.0.0.1", strconv.Itoa(port)) }

func (h *Host) start(e *entry) error {
	ln, err := net.Listen("tcp", address(e.Port))
	if err != nil {
		e.err = explain(err)
		return e.err
	}
	e.err = nil
	e.run.Store(e.Scripts)
	e.srv = &http.Server{
		Handler:           newSite(e.Dir, e.Port, &h.Log, &e.run, h.dataFor(e.Dir)),
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       2 * time.Minute,
	}
	go func(srv *http.Server) {
		if err := srv.Serve(ln); !errors.Is(err, http.ErrServerClosed) {
			log.Print(err)
		}
	}(e.srv)
	return nil
}

func (e *entry) stop() {
	if e.srv != nil {
		e.srv.Close()
		e.srv = nil
	}
	e.err = nil
}

func explain(err error) error {
	// Windows reports its own socket error numbers.
	const wsaAccess, wsaInUse = syscall.Errno(10013), syscall.Errno(10048)
	switch {
	case errors.Is(err, syscall.EADDRINUSE), errors.Is(err, wsaInUse):
		return errors.New("another program is using this port")
	case errors.Is(err, syscall.EACCES), errors.Is(err, wsaAccess):
		return errors.New("the system does not allow this port; try one above 1024")
	}
	return err
}
