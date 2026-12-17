package hosting

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"maps"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"slices"
	"strings"
	"sync"
	"time"
)

// maxData is how much the pages of one folder may save.
const maxData = 16 << 20

// siteData is what the JavaScript pages of one folder save. It is one JSON file
// outside the folder, so that it is never served or published by accident.
type siteData struct {
	path string
	turn chan struct{} // held by the page that uses store; see take

	mu     sync.Mutex
	loaded bool
	file   dataFile
}

type dataFile struct {
	Folder string                     `json:"folder"`
	Key    string                     `json:"key"` // signs the cookies of people who log in
	Data   map[string]json.RawMessage `json:"data"`
}

// dataFor returns the same siteData for the same folder, even on two ports.
func (h *Host) dataFor(dir string) *siteData {
	id := dir
	if runtime.GOOS == "windows" {
		id = strings.ToLower(id)
	}
	if d := h.data[id]; d != nil {
		return d
	}
	sum := sha256.Sum256([]byte(id))
	name := regexp.MustCompile(`[^A-Za-z0-9_-]+`).ReplaceAllString(filepath.Base(dir), "_")
	d := newSiteData(filepath.Join(filepath.Dir(h.path), "data", name+"-"+hex.EncodeToString(sum[:6])+".json"), dir)
	h.data[id] = d
	return d
}

func newSiteData(path, dir string) *siteData {
	return &siteData{path: path, turn: make(chan struct{}, 1), file: dataFile{Folder: dir}}
}

// load reads the file once. The caller holds mu.
func (d *siteData) load() error {
	if d.loaded {
		return nil
	}
	b, err := os.ReadFile(d.path)
	if err == nil {
		f := dataFile{}
		if err = json.Unmarshal(b, &f); err == nil {
			d.file = f
		}
	} else if errors.Is(err, os.ErrNotExist) {
		err = nil
	}
	if err != nil { // never replace a file that may only need repair
		return fmt.Errorf("the saved data cannot be read: %s: %w", d.path, err)
	}
	d.loaded = true
	return nil
}

// write replaces the file. The caller holds mu.
func (d *siteData) write(f dataFile) error {
	b, err := json.MarshalIndent(f, "", " ")
	if err != nil {
		return err
	}
	if len(b) > maxData {
		return fmt.Errorf("the saved data would be larger than %d MB", maxData>>20)
	}
	if err := os.MkdirAll(filepath.Dir(d.path), 0o700); err != nil {
		return err
	}
	tmp := d.path + ".new"
	if err := os.WriteFile(tmp, b, 0o600); err != nil {
		return err
	}
	if err := os.Rename(tmp, d.path); err != nil {
		return err
	}
	d.file = f
	return nil
}

// key returns the secret of the site and makes it the first time.
func (d *siteData) key() ([]byte, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if err := d.load(); err != nil {
		return nil, err
	}
	if d.file.Key == "" {
		f := d.file
		f.Key = randomID()
		if err := d.write(f); err != nil {
			return nil, err
		}
	}
	return []byte(d.file.Key), nil
}

func randomID() string {
	b := make([]byte, 32)
	rand.Read(b)
	return hex.EncodeToString(b)
}

// change is the use of the data by one page. Pages that save something take turns,
// and what a page changes counts all at once when it ends, or not at all if it fails.
type change struct {
	d   *siteData
	old map[string]json.RawMessage
	now map[string]json.RawMessage // nil for what was deleted
}

func (d *siteData) take() (*change, error) {
	select {
	case d.turn <- struct{}{}:
	case <-time.After(scriptTime):
		return nil, errors.New("other pages use the saved data for too long")
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if err := d.load(); err != nil {
		<-d.turn
		return nil, err
	}
	return &change{d: d, old: d.file.Data, now: map[string]json.RawMessage{}}, nil
}

func (c *change) get(key string) json.RawMessage {
	if v, ok := c.now[key]; ok {
		return v
	}
	return c.old[key]
}

func (c *change) keys() []string {
	m := map[string]bool{}
	for k := range c.old {
		m[k] = true
	}
	for k, v := range c.now {
		if m[k] = v != nil; v == nil {
			delete(m, k)
		}
	}
	return slices.Sorted(maps.Keys(m))
}

// finish lets the next page in, and saves the changes first if keep is set.
func (c *change) finish(keep bool) error {
	defer func() { <-c.d.turn }()
	if !keep || len(c.now) == 0 {
		return nil
	}
	c.d.mu.Lock()
	defer c.d.mu.Unlock()
	f := c.d.file
	f.Data = map[string]json.RawMessage{}
	for _, k := range c.keys() {
		f.Data[k] = c.get(k)
	}
	return c.d.write(f)
}
