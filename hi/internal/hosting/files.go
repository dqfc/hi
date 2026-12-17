package hosting

import (
	"errors"
	"io/fs"
	"mime"
	"net/http"
	"os"
	"strings"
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

// Handler serves the files below dir. Names that start with a dot, such as .git
// and .env, are hidden, and links that lead out of dir are not followed.
func Handler(dir string) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		// Opened for each request, so that the folder can be replaced meanwhile;
		// Windows would not let anyone rename or delete it while it is open.
		root, err := os.OpenRoot(dir)
		if err != nil {
			http.Error(w, "The folder of this site is missing.", http.StatusNotFound)
			return
		}
		defer root.Close()
		// Ask again each time, so that edited files show up at once.
		w.Header().Set("Cache-Control", "no-cache")
		http.FileServerFS(visible{root.FS()}).ServeHTTP(w, r)
	})
}

func hidden(name string) bool {
	return strings.HasPrefix(name, ".") && name != "." && name != ".well-known"
}

// visible is a file system without its hidden names.
type visible struct{ fs.FS }

func (v visible) Open(name string) (fs.File, error) {
	for _, part := range strings.Split(name, "/") {
		if hidden(part) {
			return nil, &fs.PathError{Op: "open", Path: name, Err: fs.ErrNotExist}
		}
	}
	f, err := v.FS.Open(name)
	if err != nil {
		if !errors.Is(err, fs.ErrPermission) {
			err = fs.ErrNotExist // also for links that lead out
		}
		return nil, &fs.PathError{Op: "open", Path: name, Err: err}
	}
	osf, ok := f.(*os.File)
	if !ok {
		f.Close()
		return nil, errors.New("not a file of this computer")
	}
	// Reading a pipe or a device could wait forever.
	if st, err := f.Stat(); err != nil || !st.IsDir() && !st.Mode().IsRegular() {
		f.Close()
		return nil, &fs.PathError{Op: "open", Path: name, Err: fs.ErrNotExist}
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
