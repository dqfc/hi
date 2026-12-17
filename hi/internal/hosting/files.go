package hosting

import (
	"errors"
	"fmt"
	"io"
	"io/fs"
	"mime"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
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

// site answers the requests of one folder.
type site struct {
	dir  string
	port int
	log  *Log

	scripts *atomic.Bool // whether JavaScript pages may run
	data    *siteData    // what they save

	mu          sync.Mutex
	cache       map[string]cached // .htaccess files by folder
	scriptCache map[string]cachedScript
}

func newSite(dir string, port int, log *Log, scripts *atomic.Bool, data *siteData) *site {
	return &site{dir: dir, port: port, log: log, scripts: scripts, data: data,
		cache: map[string]cached{}, scriptCache: map[string]cachedScript{}}
}

// ServeHTTP serves the files below dir and notes each request in log. Names that
// start with a dot, such as .git and .env, are hidden, and links that lead out of
// dir are not followed. .htaccess files are obeyed.
func (s *site) ServeHTTP(rw http.ResponseWriter, r *http.Request) {
	start := time.Now()
	w := &response{ResponseWriter: rw, head: r.Method == "HEAD"}
	s.serve(w, r)
	if w.status == 0 {
		w.WriteHeader(http.StatusOK)
	}
	s.log.add(logLine(s.port, r, w, start))
}

func (s *site) serve(w *response, r *http.Request) {
	scripts := s.scripts.Load()
	if r.Method != "GET" && r.Method != "HEAD" && !(r.Method == "POST" && scripts) {
		w.Header().Set("Allow", "GET, HEAD")
		w.reason = "only files are served, so " + quote(r.Method) + " is not possible"
		w.WriteHeader(http.StatusMethodNotAllowed)
		return
	}
	if scripts && r.Method == "GET" && r.URL.Path == signInPath {
		s.finishSignIn(w, r)
		return
	}
	// Opened for each request, so that the folder can be replaced meanwhile;
	// Windows would not let anyone rename or delete it while it is open.
	root, err := os.OpenRoot(s.dir)
	if err != nil {
		w.reason = "the folder of the site cannot be opened: " + quote(s.dir)
		w.WriteHeader(http.StatusNotFound)
		return
	}
	defer root.Close()
	files := visible{root, s.dir, &w.reason}
	// Ask again each time, so that edited files show up at once.
	w.Header().Set("Cache-Control", "no-cache")

	t := &state{s: s, r: r, root: root, path: cleanPath(r.URL.Path), query: r.URL.RawQuery}
	var c *settings
	fail := func(status int, why string) {
		if why != "" {
			w.reason = why
		}
		s.fail(w, t, files, c, status)
	}
	goTo := func(status int, location string) {
		w.reason = ""
		if status < 400 {
			w.Header().Set("Location", location)
			w.WriteHeader(status)
			return
		}
		fail(status, "a rule in .htaccess")
	}
	notPosted := func() bool { // only JavaScript pages take forms
		if r.Method != "POST" {
			return true
		}
		w.Header().Set("Allow", "GET, HEAD")
		fail(405, "only "+ScriptExt+" pages can receive a form")
		return false
	}
	var rulesDone, fellBack bool // no more rewriting; FallbackResource was used
	var contentType string
	for round := 0; ; round++ {
		if round > 10 {
			fail(500, "the rules in .htaccess lead in circles")
			return
		}
		t.again = round > 0
		if c, err = s.settingsFor(root, t.path, r.Method == "POST"); err != nil {
			fail(500, err.Error())
			return
		}
		name := ""
		if !strings.HasSuffix(t.path, "/") {
			name = path.Base(t.path)
		}
		f := c.forFile(name)
		w.settings = f

		// First who may see it, as in Apache. Every changed address is checked anew.
		status, user, why, err := s.check(f, r)
		if user != "" {
			w.user = user
		}
		if err != nil {
			why = err.Error()
		}
		if status != 0 {
			fail(status, why)
			return
		}

		if !rulesDone {
			if c.rewrite != nil && c.rewrite.on {
				out, err := c.rewrite.run(t, c.rewriteDir)
				if err != nil {
					fail(500, err.Error())
					return
				}
				if out.status != 0 {
					goTo(out.status, out.location)
					return
				}
				if out.contentType != "" {
					contentType = out.contentType
				}
				rulesDone = out.end
				if out.changed {
					continue
				}
			}
			for _, rd := range f.redirects {
				to, ok, err := rd.target(t.path, t.query)
				if err != nil {
					fail(500, err.Error())
					return
				}
				if ok {
					goTo(rd.status, to)
					return
				}
			}
		}

		fallback := func() bool {
			if f.fallback == nil || *f.fallback == "" || fellBack {
				return false
			}
			fellBack, rulesDone = true, true
			t.path = cleanPath(*f.fallback)
			return true
		}
		inner := strings.Trim(t.path, "/")
		if inner == "" {
			inner = "."
		}
		file, err := files.open(inner)
		if err != nil {
			if errors.Is(err, fs.ErrPermission) {
				fail(403, "")
			} else if !fallback() {
				fail(404, "")
			} else {
				continue
			}
			return
		}
		st, err := file.Stat()
		if err != nil {
			file.Close()
			fail(500, err.Error())
			return
		}
		if !st.IsDir() {
			defer file.Close()
			if name == "" {
				fail(404, "this is a file, so its address has no / at the end")
				return
			}
			if strings.EqualFold(path.Ext(name), ScriptExt) {
				if !scripts {
					fail(403, "scripts are turned off for this site in hi-host")
					return
				}
				s.runScript(w, r, files, inner, file, fail)
				return
			}
			if isProgram(name) || f.programs[path.Ext(strings.ToLower(name))] {
				fail(403, "this is a program; hi-host cannot run it and does not show its source")
				return
			}
			if !notPosted() {
				return
			}
			s.send(w, r, f, name, st, file, contentType)
			return
		}
		file.Close()
		if name != "" {
			to := escapePath(t.path) + "/"
			if t.query != "" {
				to += "?" + t.query
			}
			goTo(http.StatusMovedPermanently, to)
			return
		}
		if next := s.indexOf(files, f, t.path, scripts); next != "" {
			t.path, rulesDone = next, true
			continue
		}
		if fallback() {
			continue
		}
		if f.indexes != nil && !*f.indexes {
			fail(403, "there is no index file, and .htaccess forbids the list of files")
			return
		}
		if !notPosted() {
			return
		}
		page, err := s.folder(files, c, r, t.path)
		if err != nil {
			fail(403, err.Error())
			return
		}
		w.reason = ""
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Header().Set("Content-Length", strconv.Itoa(len(page)))
		io.WriteString(w, page)
		return
	}
}

// indexOf returns the address of the first page of a folder, if it has one.
func (s *site) indexOf(files visible, f *section, dir string, scripts bool) string {
	names := f.index
	if names == nil {
		if names = []string{"index.html"}; scripts {
			names = []string{"index" + ScriptExt, "index.html"}
		}
	}
	for _, name := range names {
		next := name
		if !strings.HasPrefix(name, "/") {
			next = dir + name
		}
		next = cleanPath(next)
		file, err := files.open(strings.Trim(next, "/"))
		if err != nil {
			continue
		}
		st, err := file.Stat()
		file.Close()
		if err == nil && st.Mode().IsRegular() && !strings.HasSuffix(next, "/") {
			return next
		}
	}
	return ""
}

// folder returns the list of files of a folder, without those that .htaccess
// keeps from this visitor.
func (s *site) folder(files visible, c *settings, r *http.Request, dir string) (string, error) {
	inner := strings.Trim(dir, "/")
	if inner == "" {
		inner = "."
	}
	d, err := files.open(inner)
	if err != nil {
		return "", err
	}
	defer d.Close()
	all, err := d.ReadDir(-1)
	if err != nil {
		return "", err
	}
	var entries []fs.DirEntry
	for _, e := range all {
		if hidden(e.Name()) || slices.ContainsFunc(c.indexIgnore, func(p string) bool { return glob(p, e.Name()) }) {
			continue
		}
		if !e.IsDir() && len(c.files) > 0 {
			if status, _, _, err := s.check(c.forFile(e.Name()), r); status != 0 || err != nil {
				continue
			}
		}
		entries = append(entries, e)
	}
	return listing(files, dir, entries), nil
}

// send answers with a file, with the type and headers .htaccess asks for.
func (s *site) send(w *response, r *http.Request, f *section, name string, st fs.FileInfo, file *os.File, force string) {
	w.reason = ""
	h := w.Header()
	e := path.Ext(strings.ToLower(name))
	if enc := f.encodings[e]; enc != "" {
		h.Set("Content-Encoding", enc)
		e = path.Ext(strings.TrimSuffix(strings.ToLower(name), e))
	}
	typ, own := f.types[e]
	if !own {
		typ = mime.TypeByExtension(e)
	}
	kind, params, _ := strings.Cut(typ, ";")
	if cs := f.charsets[e]; cs != "" && kind != "" {
		typ = kind + "; charset=" + cs
	} else if cs := f.defaultCharset; cs != nil && (kind == "text/html" || kind == "text/plain") && !(own && params != "") {
		if typ = kind; *cs != "" {
			typ += "; charset=" + *cs
		}
	}
	if f.forceType != nil && *f.forceType != "" {
		typ = *f.forceType
	}
	if force != "" {
		typ = force
	}
	if typ == "" && h.Get("Content-Encoding") != "" {
		typ = "application/octet-stream"
	}
	if typ != "" {
		h.Set("Content-Type", typ)
	}
	if f.expiresOn != nil && *f.expiresOn {
		kind, _, _ := strings.Cut(typ, ";")
		x, ok := f.expiresBy[strings.ToLower(strings.TrimSpace(kind))]
		if !ok && f.expiresDefault != nil {
			x, ok = *f.expiresDefault, true
		}
		if ok {
			now := time.Now()
			until := now.Add(x.after)
			if x.modified {
				until = st.ModTime().Add(x.after)
			}
			h.Set("Expires", until.UTC().Format(http.TimeFormat))
			h.Set("Cache-Control", fmt.Sprintf("max-age=%d", max(0, int64(until.Sub(now).Round(time.Second)/time.Second))))
		}
	}
	http.ServeContent(w, r, name, st.ModTime(), file)
}

// fail answers with an error, and with the page that ErrorDocument names for it.
func (s *site) fail(w *response, t *state, files visible, c *settings, status int) {
	why := w.reason
	if status == http.StatusUnauthorized {
		realm := "hi-host"
		if w.settings != nil && w.settings.authName != nil {
			realm = *w.settings.authName
		}
		realm = strings.NewReplacer(`\`, `\\`, `"`, `\"`).Replace(realm)
		w.Header().Set("WWW-Authenticate", `Basic realm="`+realm+`", charset="UTF-8"`)
	}
	doc := ""
	if c != nil && w.settings != nil {
		doc = w.settings.errorDocs[status]
	}
	switch {
	case doc == "" || strings.EqualFold(doc, "default"):
	case absolute.MatchString(doc) && status != http.StatusUnauthorized:
		w.Header().Set("Location", doc)
		status = http.StatusFound
	case strings.HasPrefix(doc, "/"):
		w.page, w.pageType = s.errorFile(t, files, doc)
	case !absolute.MatchString(doc):
		w.page, w.pageType = doc, "text/html; charset=utf-8"
	}
	w.reason = why
	w.WriteHeader(status)
}

// errorFile reads the page for an error, if the visitor may see it.
func (s *site) errorFile(t *state, files visible, doc string) (string, string) {
	doc, _, _ = strings.Cut(doc, "?")
	doc = cleanPath(doc)
	c, err := s.settingsFor(t.root, doc, false)
	if err != nil {
		return "", ""
	}
	name := path.Base(doc)
	if status, _, _, err := s.check(c.forFile(name), t.r); status != 0 || err != nil {
		return "", ""
	}
	f, err := files.open(strings.Trim(doc, "/"))
	if err != nil {
		return "", ""
	}
	defer f.Close()
	e := path.Ext(strings.ToLower(name))
	if st, err := f.Stat(); err != nil || !st.Mode().IsRegular() || isProgram(name) {
		return "", ""
	}
	b, err := io.ReadAll(io.LimitReader(f, 1<<20))
	if err != nil {
		return "", ""
	}
	typ := mime.TypeByExtension(e)
	if typ == "" {
		typ = "text/html; charset=utf-8"
	}
	return string(b), typ
}

// isProgram finds files whose text is the source of a program, also in copies
// such as page.php.bak. It may hold passwords and is never shown.
func isProgram(name string) bool {
	name = strings.ToLower(name)
	return strings.Contains(name, ".php") || strings.Contains(name, ScriptExt) ||
		strings.HasSuffix(name, ".phtml") || strings.HasSuffix(name, ".phar")
}

func hidden(name string) bool {
	return strings.HasPrefix(name, ".") && name != "." && name != ".well-known"
}

// badName finds names that Windows would take for another file: streams such as
// file.txt::$DATA, backslashes, and dots or spaces at the end.
func badName(name string) bool {
	return strings.ContainsRune(name, 0) || runtime.GOOS == "windows" && name != "." &&
		(strings.ContainsAny(name, `\/:*?"<>|`) || strings.HasSuffix(name, ".") || strings.HasSuffix(name, " "))
}

// visible is a folder without its hidden names. It notes why the last file could
// not be opened.
type visible struct {
	root   *os.Root
	dir    string
	reason *string
}

func (v visible) Open(name string) (fs.File, error) {
	f, err := v.open(name)
	if err != nil {
		return nil, err
	}
	return f, nil
}

func (v visible) open(name string) (*os.File, error) {
	fail := func(why string, err error) (*os.File, error) {
		*v.reason = why + ": " + quote(filepath.Join(v.dir, filepath.FromSlash(name)))
		return nil, &fs.PathError{Op: "open", Path: name, Err: err}
	}
	parent := "."
	for _, part := range strings.Split(name, "/") {
		if hidden(part) {
			return fail("names that start with a dot are not served", fs.ErrNotExist)
		}
		if badName(part) || runtime.GOOS == "windows" && strings.Contains(part, "~") && !v.lists(parent, part) {
			return fail("this is not the real name of a file", fs.ErrNotExist)
		}
		parent = filepath.Join(parent, part)
	}
	name = filepath.FromSlash(name)
	// Looking first avoids opening a pipe or a device, which could wait forever.
	st, err := v.root.Stat(name)
	if err == nil && !st.IsDir() && !st.Mode().IsRegular() {
		return fail("not an ordinary file", fs.ErrNotExist)
	}
	var f *os.File
	if err == nil {
		f, err = v.root.Open(name)
	}
	switch {
	case errors.Is(err, fs.ErrNotExist):
		return fail("there is no such file", fs.ErrNotExist)
	case errors.Is(err, fs.ErrPermission):
		return fail("hi-host may not read this file", fs.ErrPermission)
	case err != nil: // also for links that lead out
		return fail("cannot be opened ("+err.Error()+")", fs.ErrNotExist)
	}
	return f, nil
}

// lists tells a real name with a ~ from the second, short name that Windows gives
// to files, such as GIT~1 for .git.
func (v visible) lists(dir, name string) bool {
	d, err := v.root.Open(dir)
	if err != nil {
		return false
	}
	defer d.Close()
	names, _ := d.Readdirnames(-1)
	return slices.ContainsFunc(names, func(n string) bool { return strings.EqualFold(n, name) })
}
