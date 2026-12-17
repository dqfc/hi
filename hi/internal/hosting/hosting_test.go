package hosting

import (
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func write(t *testing.T, path, text string) {
	t.Helper()
	os.MkdirAll(filepath.Dir(path), 0o755)
	if err := os.WriteFile(path, []byte(text), 0o644); err != nil {
		t.Fatal(err)
	}
}

func get(t *testing.T, url string) (int, string, http.Header) {
	t.Helper()
	res, err := http.Get(url)
	if err != nil {
		t.Fatal(err)
	}
	defer res.Body.Close()
	b, _ := io.ReadAll(res.Body)
	return res.StatusCode, string(b), res.Header
}

func TestHost(t *testing.T) {
	tmp := t.TempDir()
	a, b := filepath.Join(tmp, "a"), filepath.Join(tmp, "b")
	write(t, filepath.Join(a, "index.html"), "site a")
	write(t, filepath.Join(a, "app.js"), "1")
	write(t, filepath.Join(a, ".env"), "secret")
	write(t, filepath.Join(a, ".git", "config"), "secret")
	write(t, filepath.Join(a, ".well-known", "x"), "known")
	write(t, filepath.Join(b, "file.txt"), "b")
	write(t, filepath.Join(b, ".hidden"), "secret")
	write(t, filepath.Join(tmp, "outside"), "secret")
	os.Symlink("../outside", filepath.Join(a, "escape"))

	cfg := filepath.Join(tmp, "conf", "config.json")
	h, err := Open(cfg)
	if err != nil {
		t.Fatal(err)
	}
	pa := h.NextPort()
	if err := h.Add(a, pa); err != nil {
		t.Fatal(err)
	}
	pb := h.NextPort()
	if err := h.Add(b, pb); err != nil || pa == pb {
		t.Fatal(err, pa, pb)
	}
	ua, ub := h.Sites()[0].URL(), h.Sites()[1].URL()

	for path, want := range map[string]int{
		"": 200, "app.js": 200, ".well-known/x": 200, "none": 404, ".env": 404,
		".git/config": 404, "escape": 404, "%2e%2e/outside": 404,
	} {
		if code, body, _ := get(t, ua+path); code != want || strings.Contains(body, "secret") {
			t.Errorf("/%s: %d %q", path, code, body)
		}
	}
	if _, body, _ := get(t, ua); body != "site a" {
		t.Error(body)
	}
	if _, _, hd := get(t, ua+"app.js"); !strings.HasPrefix(hd.Get("Content-Type"), "text/javascript") {
		t.Error(hd)
	}
	if _, body, _ := get(t, ub); !strings.Contains(body, "file.txt") || strings.Contains(body, "hidden") {
		t.Error(body)
	}

	// The pages look like nginx's.
	os.Mkdir(filepath.Join(b, "a&b"), 0o755)
	os.Symlink(filepath.Join(tmp, "outside"), filepath.Join(b, "leads-out"))
	if _, body, _ := get(t, ub); !strings.HasPrefix(body, "<html>\r\n<head><title>Index of /</title></head>") ||
		!strings.Contains(body, `<a href="a&amp;b/">a&amp;b/</a>`) || strings.Contains(body, "leads-out") {
		t.Error(body)
	}
	if _, body, _ := get(t, ub+"a&b"); !strings.Contains(body, `<h1>Index of /a&amp;b/</h1><hr><pre><a href="../">../</a>`) {
		t.Error(body)
	}
	if _, body, hd := get(t, ua+"none?x=1"); !strings.Contains(body, "<center><h1>404 Not Found</h1></center>\r\n<hr><center>hi-host</center>") || !strings.HasPrefix(hd.Get("Content-Type"), "text/html") {
		t.Error(body, hd)
	}
	if res, err := http.Post(ua, "text/plain", nil); err != nil || res.StatusCode != 405 {
		t.Error(res, err)
	}
	req, _ := http.NewRequest("GET", ua+"app.js", nil)
	req.Host = "hello.hi"
	req.Header.Set("User-Agent", "evil\u202e\" 200")
	req.Header.Set("Range", "bytes=9-")
	if res, err := http.DefaultClient.Do(req); err != nil || res.StatusCode != 416 {
		t.Error(res, err)
	}

	// The log says who asked for what, and why it failed.
	lines, next := h.Log.Since(0, "GET /NONE?x=1")
	if len(lines) != 1 || !strings.Contains(lines[0], `HTTP/1.1" 404 `) || !strings.Contains(lines[0], "no such file") || !strings.Contains(lines[0], " 127.0.0.1 - - [") {
		t.Error(lines)
	}
	if lines, _ := h.Log.Since(next-1, ""); len(lines) != 1 || !strings.Contains(lines[0], "hi-visitor") || !strings.Contains(lines[0], `"evil\u202e\" 200"`) {
		t.Error(lines)
	}
	if lines, _ := h.Log.Since(next, ""); len(lines) != 0 {
		t.Error(lines)
	}

	// The folder may be deleted and made again while it is served.
	os.RemoveAll(b)
	if code, _, _ := get(t, ub); code != 404 {
		t.Error(code)
	}
	write(t, filepath.Join(b, "index.html"), "new b")
	if _, body, _ := get(t, ub); body != "new b" {
		t.Error(body)
	}

	for _, err := range []error{h.Add(a, pa), h.Add(a, 0), h.Add("", 1), h.Add("relative", 1), h.Add(filepath.Join(tmp, "outside"), 1)} {
		if err == nil {
			t.Error("a bad site was added")
		}
	}

	// Stopping is remembered, and a port in use is reported, not fatal.
	if err := h.SetRunning(pa, false); err != nil {
		t.Fatal(err)
	}
	if _, err := http.Get(ua); err == nil {
		t.Error("still running")
	}
	h.sites[1].stop()
	ln, err := net.Listen("tcp", address(pb))
	if err != nil {
		t.Fatal(err)
	}
	h, err = Open(cfg)
	if err != nil {
		t.Fatal(err)
	}
	s := h.Sites()
	if len(s) != 2 || s[0].State != "Stopped" || s[1].Running || !strings.Contains(s[1].State, "another program") {
		t.Errorf("%+v", s)
	}
	if h.SetRunning(pb, true) == nil {
		t.Error("a port in use was started")
	}
	ln.Close()
	if err := h.SetRunning(pb, true); err != nil {
		t.Error(err)
	}
	if err := h.Remove(pb); err != nil || len(h.Sites()) != 1 {
		t.Error(err)
	}
}

func TestLogSize(t *testing.T) {
	var l Log
	for range LogSize + 5 {
		l.add("x")
	}
	if lines, next := l.Since(0, ""); len(lines) != LogSize || next != LogSize+5 {
		t.Error(len(lines), next)
	}
	l.Clear()
	l.add("y")
	if lines, _ := l.Since(0, ""); len(lines) != 1 {
		t.Error(lines)
	}
}
