package hosting

import (
	"fmt"
	"html"
	"io"
	"io/fs"
	"net/http"
	"net/url"
	"slices"
	"sort"
	"strings"
	"unicode/utf8"
)

// The pages hi-host writes itself look like those of nginx.

func errorPage(status int) string {
	text := http.StatusText(status)
	if status == http.StatusMethodNotAllowed {
		text = "Not Allowed"
	}
	t := fmt.Sprintf("%d %s", status, text)
	return "<html>\r\n<head><title>" + t + "</title></head>\r\n<body>\r\n<center><h1>" + t +
		"</h1></center>\r\n<hr><center>hi-host</center>\r\n</body>\r\n</html>\r\n"
}

// listing is the page of a folder without an index.html. path ends with a slash.
func listing(files fs.FS, path string, entries []fs.DirEntry) string {
	type item struct {
		name string
		info fs.FileInfo
	}
	var items []item
	for _, e := range entries {
		info, err := e.Info()
		if err != nil {
			continue
		}
		if !info.IsDir() && !info.Mode().IsRegular() {
			// Show what a link leads to, and only if it can be opened.
			f, err := files.Open(strings.TrimPrefix(path, "/") + e.Name())
			if err != nil {
				continue
			}
			info, err = f.Stat()
			f.Close()
			if err != nil {
				continue
			}
		}
		items = append(items, item{e.Name(), info})
	}
	sort.Slice(items, func(i, j int) bool {
		if a, b := items[i].info.IsDir(), items[j].info.IsDir(); a != b {
			return a
		}
		return items[i].name < items[j].name
	})

	var b strings.Builder
	t := "Index of " + html.EscapeString(path)
	b.WriteString("<html>\r\n<head><title>" + t + "</title></head>\r\n<body>\r\n<h1>" + t + "</h1><hr><pre>")
	if path != "/" {
		b.WriteString(`<a href="../">../</a>` + "\r\n")
	}
	for _, it := range items {
		name, size := it.name, fmt.Sprint(it.info.Size())
		if it.info.IsDir() {
			name, size = name+"/", "-"
		}
		const width = 50
		short, n := name, utf8.RuneCountInString(name)
		if n > width {
			short = string([]rune(name)[:width-3]) + "..>"
			n = width
		}
		fmt.Fprintf(&b, `<a href="%s">%s</a>%s %s %19s`+"\r\n",
			html.EscapeString((&url.URL{Path: name}).String()), html.EscapeString(short),
			strings.Repeat(" ", width-n), it.info.ModTime().UTC().Format("02-Jan-2006 15:04"), size)
	}
	b.WriteString("</pre><hr></body>\r\n</html>\r\n")
	return b.String()
}

// response notes what was sent, and replaces the text of redirects and errors
// with an nginx-like page.
type response struct {
	http.ResponseWriter
	head     bool // a HEAD request, which gets no body
	status   int
	size     int64
	replaced bool
	reason   string // why a file could not be opened, for the log
	user     string // who logged in

	settings       *section // of .htaccess, for its headers
	page, pageType string   // the page of ErrorDocument, if there is one
}

func (w *response) WriteHeader(status int) {
	if w.status != 0 {
		return
	}
	w.status = status
	w.addHeaders()
	if status < 300 || status == http.StatusNotModified {
		w.ResponseWriter.WriteHeader(status)
		return
	}
	w.replaced = true
	page, typ := w.page, w.pageType
	if page == "" || status < 400 {
		page, typ = errorPage(status), "text/html; charset=utf-8"
	}
	h := w.Header()
	h.Del("Content-Encoding")
	h.Set("Content-Type", typ)
	h.Set("Content-Length", fmt.Sprint(len(page)))
	w.ResponseWriter.WriteHeader(status)
	if !w.head {
		n, _ := io.WriteString(w.ResponseWriter, page)
		w.size = int64(n)
	}
}

// addHeaders does what the Header lines of .htaccess say.
func (w *response) addHeaders() {
	if w.settings == nil {
		return
	}
	h := w.Header()
	for _, o := range w.settings.headers {
		if w.status >= 400 && !o.always {
			continue
		}
		switch strings.ToLower(o.name) {
		case "content-length", "transfer-encoding", "connection":
			continue // a wrong one would break the answer
		}
		old := h.Values(o.name)
		switch o.op {
		case "set":
			h.Set(o.name, o.value)
		case "setifempty":
			if len(old) == 0 {
				h.Set(o.name, o.value)
			}
		case "add":
			h.Add(o.name, o.value)
		case "unset":
			h.Del(o.name)
		case "append", "merge":
			all := strings.Join(old, ", ")
			if o.op == "merge" && slices.Contains(strings.Split(all, ", "), o.value) {
				continue
			}
			if all != "" {
				all += ", "
			}
			h.Set(o.name, all+o.value)
		}
	}
}

func (w *response) Write(b []byte) (int, error) {
	if w.status == 0 {
		w.WriteHeader(http.StatusOK)
	}
	if w.replaced || w.head {
		return len(b), nil
	}
	n, err := w.ResponseWriter.Write(b)
	w.size += int64(n)
	return n, err
}

// ReadFrom keeps the system's fast way of sending files.
func (w *response) ReadFrom(r io.Reader) (int64, error) {
	if w.status == 0 {
		w.WriteHeader(http.StatusOK)
	}
	if w.replaced || w.head {
		return io.Copy(io.Discard, r)
	}
	n, err := io.Copy(w.ResponseWriter, r)
	w.size += n
	return n, err
}
