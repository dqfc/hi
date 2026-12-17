package hosting

import (
	"fmt"
	"net"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"
)

// LogSize is how many requests are remembered. The log is never written to disk.
const LogSize = 2000

// Log holds the latest requests of all sites as lines of text.
type Log struct {
	mu    sync.Mutex
	lines []string
	next  uint64 // number of the next line, counted since the start
}

func (l *Log) add(line string) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if len(l.lines) >= LogSize {
		l.lines = append(l.lines[:0], l.lines[len(l.lines)-LogSize+1:]...)
	}
	l.lines = append(l.lines, line)
	l.next++
}

// Since returns the lines from number from on that contain filter in any case,
// and the number to ask for next time.
func (l *Log) Since(from uint64, filter string) ([]string, uint64) {
	l.mu.Lock()
	defer l.mu.Unlock()
	filter = strings.ToLower(strings.TrimSpace(filter))
	var out []string
	for i := len(l.lines) - int(min(l.next-min(from, l.next), uint64(len(l.lines)))); i < len(l.lines); i++ {
		if strings.Contains(strings.ToLower(l.lines[i]), filter) {
			out = append(out, l.lines[i])
		}
	}
	return out, l.next
}

func (l *Log) Clear() {
	l.mu.Lock()
	l.lines = nil
	l.mu.Unlock()
}

// quote keeps a visitor from faking lines or hiding text in the log.
func quote(s string) string {
	if s == "" {
		return `"-"`
	}
	const most = 500
	if len(s) > most {
		s = s[:most] + "..."
	}
	return strconv.Quote(s)
}

// visitor is the address behind a request. hi-proxy connects from this computer
// for everyone, so its requests are known by their domain. X-Forwarded-For is
// shown in case a proxy in front sends it.
func visitor(r *http.Request) string {
	if f := r.Header.Get("X-Forwarded-For"); f != "" {
		f, _, _ = strings.Cut(f, ",")
		if ip := net.ParseIP(strings.TrimSpace(f)); ip != nil {
			return ip.String()
		}
	}
	host := r.Host
	if h, _, err := net.SplitHostPort(host); err == nil {
		host = h
	}
	if host != "" && host != "localhost" && net.ParseIP(strings.Trim(host, "[]")) == nil {
		return "hi-visitor"
	}
	h, _, _ := net.SplitHostPort(r.RemoteAddr)
	return h
}

// logLine is nginx's "combined" format, with the port in front, and the domain,
// the time taken and the reason of an error behind.
func logLine(port int, r *http.Request, w *response, start time.Time) string {
	s := fmt.Sprintf(":%d %s - - [%s] %s %d %d %s %s host=%s %dms", port, visitor(r),
		start.Format("02/Jan/2006:15:04:05 -0700"), quote(r.Method+" "+r.RequestURI+" "+r.Proto),
		w.status, w.size, quote(r.Referer()), quote(r.UserAgent()), quote(r.Host), time.Since(start).Milliseconds())
	if w.status >= 400 && w.reason != "" {
		s += " error: " + w.reason
	}
	return s
}
