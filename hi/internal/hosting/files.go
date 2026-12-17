package hosting

import (
	"errors"
	"io"
	"io/fs"
	"mime"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

func init() {
	// Windows takes these from the registry, where other programs break them.
	for ext, t := range map[string]string{
		".html": "text/html; charset=utf-8", ".htm": "text/html; charset=utf-8",
		".css": "text/css; charset=utf-8", ".js": "text/javascript; charset=utf-8",
		".mjs": "text/javascript; charset=utf-8", ".json": "application/json",
		".txt": "text/plain; charset=utf-8", ".xml": "text/xml; charset=utf-8",
		".svg": "image/svg+xml", ".png": "image/png", ".jpg": "image/jpeg",
		".jpeg": "image/jpeg", ".gif": "image/gif", ".webp": "image/webp",
		".avif": "image/avif", ".ico": "image/x-icon", ".wasm": "application/wasm",
		".woff": "font/woff", ".woff2": "font/woff2", ".pdf": "application/pdf",
		".mp3": "audio/mpeg", ".mp4": "video/mp4", ".webm": "video/webm",
	} {
		mime.AddExtensionType(ext, t)
	}
}

// Handler serves the files below dir and notes each request in log. Names that
// start with a dot, such as .git and .env, are hidden, and links that lead out of
// dir are not followed.
func Handler(dir string, port int, log *Log) http.Handler {
	return http.HandlerFunc(func(rw http.ResponseWriter, r *http.Request) {
		start := time.Now()
		w := &response{ResponseWriter: rw, head: r.Method == "HEAD"}
		serve(w, r, dir)
		if w.status == 0 {
			w.WriteHeader(http.StatusOK)
		}
		log.add(logLine(port, r, w, start))
	})
}

func serve(w *response, r *http.Request, dir string) {
	if r.Method != "GET" && r.Method != "HEAD" {
		w.Header().Set("Allow", "GET, HEAD")
		w.reason = "only files are served, so " + quote(r.Method) + " is not possible"
		w.WriteHeader(http.StatusMethodNotAllowed)
		return
	}
	// Opened for each request, so that the folder can be replaced meanwhile;
	// Windows would not let anyone rename or delete it while it is open.
	root, err := os.OpenRoot(dir)
	if err != nil {
		w.reason = "the folder of the site cannot be opened: " + quote(dir)
		w.WriteHeader(http.StatusNotFound)
		return
	}
	defer root.Close()
	files := visible{root.FS(), dir, &w.reason}
	// Ask again each time, so that edited files show up at once.
	w.Header().Set("Cache-Control", "no-cache")
	if strings.HasSuffix(r.URL.Path, "/") {
		if page, ok := folder(files, path.Clean("/"+r.URL.Path)); ok {
			w.Header().Set("Content-Type", "text/html; charset=utf-8")
			w.Header().Set("Content-Length", strconv.Itoa(len(page)))
			io.WriteString(w, page)
			return
		}
	}
	http.FileServerFS(files).ServeHTTP(w, r)
}

// folder returns the list of files of a folder that has no index.html.
func folder(files visible, name string) (string, bool) {
	inner := strings.TrimPrefix(name, "/")
	if inner == "" {
		inner = "."
	}
	f, err := files.Open(inner)
	if err != nil {
		return "", false
	}
	defer f.Close()
	d, ok := f.(fs.ReadDirFile)
	if st, err := f.Stat(); err != nil || !st.IsDir() || !ok {
		return "", false
	}
	if i, err := files.Open(path.Join(inner, "index.html")); err == nil {
		i.Close()
		return "", false
	}
	entries, err := d.ReadDir(-1)
	if err != nil {
		return "", false
	}
	if name != "/" {
		name += "/"
	}
	return listing(files, name, entries), true
}

func hidden(name string) bool {
	return strings.HasPrefix(name, ".") && name != "." && name != ".well-known"
}

// visible is a file system without its hidden names. It notes why the last file
// could not be opened.
type visible struct {
	fs.FS
	dir    string
	reason *string
}

func (v visible) Open(name string) (fs.File, error) {
	fail := func(why string, err error) (fs.File, error) {
		*v.reason = why + ": " + quote(filepath.Join(v.dir, filepath.FromSlash(name)))
		return nil, &fs.PathError{Op: "open", Path: name, Err: err}
	}
	for _, part := range strings.Split(name, "/") {
		if hidden(part) {
			return fail("names that start with a dot are not served", fs.ErrNotExist)
		}
	}
	f, err := v.FS.Open(name)
	switch {
	case errors.Is(err, fs.ErrNotExist):
		return fail("there is no such file", fs.ErrNotExist)
	case errors.Is(err, fs.ErrPermission):
		return fail("hi-host may not read this file", fs.ErrPermission)
	case err != nil: // also for links that lead out
		return fail("cannot be opened ("+err.Error()+")", fs.ErrNotExist)
	}
	osf, ok := f.(*os.File)
	// Reading a pipe or a device could wait forever.
	if st, err := f.Stat(); !ok || err != nil || !st.IsDir() && !st.Mode().IsRegular() {
		f.Close()
		return fail("not an ordinary file", fs.ErrNotExist)
	}
	return visibleFile{osf}, nil
}

type visibleFile struct{ *os.File }

func (f visibleFile) ReadDir(n int) ([]fs.DirEntry, error) {
	all, err := f.File.ReadDir(n)
	var out []fs.DirEntry
	for _, e := range all {
		if !hidden(e.Name()) {
			out = append(out, e)
		}
	}
	return out, err
}
