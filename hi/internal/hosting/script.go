package hosting

import (
	_ "embed"
	"errors"
	"fmt"
	"html"
	"io"
	"net/http"
	"net/url"
	"os"
	"path"
	"runtime/metrics"
	"strings"
	"time"
	"unicode"

	"github.com/dlclark/regexp2/v2"
	"github.com/dop251/goja"
	"golang.org/x/crypto/bcrypt"
)

// Limits of one page. A page belongs to the owner of the computer and is trusted;
// these only keep a mistake, or a visitor who finds one, from stopping everything.
const (
	scriptTime   = 5 * time.Second
	scriptMemory = 512 << 20
	maxBody      = 1 << 20
	maxPage      = 10 << 20
	maxSource    = 1 << 20
	maxLogLines  = 100
)

// running limits how many pages run at the same time, on all sites together.
var running = make(chan struct{}, 16)

//go:embed prelude.js
var preludeText string

var prelude = goja.MustCompile("hi-host", preludeText, false)

// The time limit cannot stop a regular expression, so those have their own.
func init() { regexp2.DefaultMatchTimeout = 2 * time.Second }

type cachedScript struct {
	changed time.Time
	size    int64
	script  *script
}

// compiled returns a page ready to run, given its path without a slash in front.
func (s *site) compiled(f *os.File, name string) (*script, error) {
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	s.mu.Lock()
	c, ok := s.scriptCache[name]
	s.mu.Unlock()
	if ok && c.changed.Equal(st.ModTime()) && c.size == st.Size() {
		return c.script, nil
	}
	if st.Size() > maxSource {
		return nil, errors.New(name + " is too large for a JavaScript page")
	}
	b, err := io.ReadAll(io.LimitReader(f, maxSource))
	if err != nil {
		return nil, err
	}
	p, err := translate(name, string(b))
	if err != nil {
		return nil, err
	}
	s.mu.Lock()
	s.scriptCache[name] = cachedScript{st.ModTime(), st.Size(), p}
	s.mu.Unlock()
	return p, nil
}

// ending stops a page early without an error: exit(), redirects and hi.login().
type ending struct{}

// run is one page being made.
type run struct {
	s       *site
	r       *http.Request
	files   visible
	vm      *goja.Runtime
	out     strings.Builder
	header  http.Header
	status  int
	change  *change
	scripts map[string]*script
	logged  int
}

// runScript answers with a JavaScript page. name is its path without a slash.
func (s *site) runScript(w *response, r *http.Request, files visible, name string, f *os.File, fail func(int, string)) {
	if r.Method == "POST" {
		if why := foreign(r); why != "" {
			fail(403, why)
			return
		}
	}
	body, status, err := readForm(w, r)
	if err != nil {
		fail(status, "the form cannot be read: "+clean(err.Error()))
		return
	}
	select {
	case running <- struct{}{}:
		defer func() { <-running }()
	case <-time.After(scriptTime):
		fail(503, "too many pages are running")
		return
	}
	first, err := s.compiled(f, name)
	if err != nil {
		fail(500, clean(err.Error()))
		return
	}
	p := &run{s: s, r: r, files: files, vm: goja.New(), header: http.Header{}, status: 200, scripts: map[string]*script{name: first}}
	p.header.Set("Content-Type", "text/html; charset=utf-8")
	p.header.Set("Cache-Control", "no-store")
	err = p.do(name, body)
	if p.change != nil {
		if err2 := p.change.finish(err == nil); err == nil {
			err = err2
		}
	}
	if err != nil {
		fail(500, clean(err.Error()))
		return
	}
	w.reason = ""
	for k, v := range p.header {
		w.Header()[k] = v
	}
	page := p.out.String()
	if p.status >= 300 { // response.go writes these
		w.page, w.pageType = page, p.header.Get("Content-Type")
		w.reason = "status set by " + name
		w.WriteHeader(p.status)
		return
	}
	if p.status == http.StatusNoContent {
		w.WriteHeader(p.status)
		return
	}
	w.Header().Set("Content-Length", fmt.Sprint(len(page)))
	w.WriteHeader(p.status)
	io.WriteString(w, page)
}

// foreign finds forms that another site sent in the name of a visitor.
func foreign(r *http.Request) string {
	if r.Header.Get("Sec-Fetch-Site") == "cross-site" {
		return "a form of another site was sent here"
	}
	for _, name := range []string{"Origin", "Referer"} {
		if v := r.Header.Get(name); v != "" && v != "null" {
			if u, err := url.Parse(v); err != nil || !strings.EqualFold(u.Hostname(), hostOf(r)) {
				return "a form of another site was sent here: " + quote(v)
			}
			return ""
		}
	}
	return ""
}

// readForm reads what was sent, for at most half a minute and up to maxBody.
func readForm(w *response, r *http.Request) (string, int, error) {
	if r.Method != "POST" {
		return "", 0, r.ParseForm()
	}
	c := http.NewResponseController(w.ResponseWriter)
	c.SetReadDeadline(time.Now().Add(30 * time.Second))
	defer c.SetReadDeadline(time.Time{})
	r.Body = http.MaxBytesReader(w.ResponseWriter, r.Body, maxBody)
	var err error
	var body string
	kind, _, _ := strings.Cut(strings.ToLower(r.Header.Get("Content-Type")), ";")
	switch strings.TrimSpace(kind) {
	case "application/x-www-form-urlencoded":
		err = r.ParseForm()
	case "multipart/form-data":
		if err = r.ParseMultipartForm(maxBody); r.MultipartForm != nil {
			r.MultipartForm.RemoveAll()
		}
	default:
		var b []byte
		if b, err = io.ReadAll(r.Body); err == nil {
			body, err = string(b), r.ParseForm()
		}
	}
	var big *http.MaxBytesError
	if errors.As(err, &big) {
		return "", 413, err
	}
	return body, 400, err
}

// clean keeps control characters out of the log.
func clean(s string) string {
	s = strings.Map(func(r rune) rune {
		if r == '\n' || r == '\t' {
			return ' '
		}
		if !unicode.IsPrint(r) {
			return unicode.ReplacementChar
		}
		return r
	}, strings.ToValidUTF8(s, "\ufffd"))
	if len(s) > 2000 {
		s = strings.ToValidUTF8(s[:2000], "") + "..."
	}
	return s
}

// watch stops the page when it takes too long or too much memory.
func (p *run) watch(done chan struct{}) {
	start := time.Now()
	sample := []metrics.Sample{{Name: "/memory/classes/heap/objects:bytes"}}
	metrics.Read(sample)
	before := sample[0].Value.Uint64()
	tick := time.NewTicker(50 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-done:
			return
		case <-tick.C:
		}
		if time.Since(start) > scriptTime {
			p.vm.Interrupt(fmt.Sprintf("the page ran for more than %d seconds", int(scriptTime.Seconds())))
			return
		}
		if metrics.Read(sample); sample[0].Value.Uint64() > before+scriptMemory {
			p.vm.Interrupt("the pages use too much memory")
			return
		}
	}
}

func (p *run) do(name, body string) (err error) {
	done := make(chan struct{})
	defer close(done)
	defer func() {
		if x := recover(); x != nil {
			err = fmt.Errorf("%s: %v", name, x)
		}
	}()
	p.vm.SetMaxCallStackSize(1000)
	if err := p.define(body); err != nil {
		return err
	}
	go p.watch(done)
	setup, err := p.vm.RunProgram(prelude)
	if err != nil {
		return err
	}
	call, _ := goja.AssertFunction(setup)
	_, err = call(goja.Undefined(), p.vm.ToValue(name))
	return p.explain(err)
}

// explain names the page and line of an error.
func (p *run) explain(err error) error {
	var stop *goja.InterruptedError
	if errors.As(err, &stop) {
		if _, ok := stop.Value().(ending); ok {
			return nil
		}
		return fmt.Errorf("%v%s", stop.Value(), p.where(stop.Stack()))
	}
	var deep *goja.StackOverflowError
	if errors.As(err, &deep) {
		return errors.New("functions or includes call each other without end" + p.where(deep.Stack()))
	}
	var ex *goja.Exception
	if errors.As(err, &ex) {
		return fmt.Errorf("%s%s", ex.Value(), p.where(ex.Stack()))
	}
	return err
}

func (p *run) where(stack []goja.StackFrame) string {
	for _, f := range stack {
		if s := p.scripts[f.SrcName()]; s != nil {
			return fmt.Sprintf(" (%s line %d)", f.SrcName(), s.line(f.Position().Line))
		}
	}
	return ""
}

func (p *run) throw(format string, args ...any) {
	panic(p.vm.NewTypeError("%s", fmt.Sprintf(format, args...)))
}

func (p *run) stop() { p.vm.Interrupt(ending{}) }

func (p *run) write(s string) {
	if p.out.Len()+len(s) > maxPage {
		p.throw("the page is larger than %d MB", maxPage>>20)
	}
	p.out.WriteString(s)
}

// dict makes an object without the names that every JavaScript object has.
func (p *run) dict(m map[string]string) *goja.Object {
	o := p.vm.NewObject()
	o.SetPrototype(nil)
	for k, v := range m {
		o.Set(k, v)
	}
	return o
}

func firsts(v url.Values) map[string]string {
	m := map[string]string{}
	for k, l := range v {
		if len(l) > 0 {
			m[k] = strings.ToValidUTF8(l[0], "\ufffd")
		}
	}
	return m
}

func text(v goja.Value) string {
	if v == nil || goja.IsUndefined(v) || goja.IsNull(v) {
		return ""
	}
	return v.String()
}

// saved returns the data of the site, waiting for other pages that use it.
func (p *run) saved() *change {
	if p.change == nil {
		c, err := p.s.data.take()
		if err != nil {
			p.throw("%v", err)
		}
		p.change = c
	}
	return p.change
}

// define gives the page the functions that docs describe. prelude.js adds those
// that are simpler in JavaScript.
func (p *run) define(body string) error {
	vm, r := p.vm, p.r
	object := func(fields map[string]any) *goja.Object {
		o := vm.NewObject()
		for k, v := range fields {
			o.Set(k, v)
		}
		return o
	}
	type call = goja.FunctionCall
	nothing := goja.Undefined()

	headers := map[string]string{}
	for k, v := range r.Header {
		headers[strings.ToLower(k)] = strings.ToValidUTF8(strings.Join(v, ", "), "\ufffd")
	}
	cookies := map[string]string{}
	for _, c := range r.Cookies() {
		if c.Name == userCookie || c.Name == signInCookie {
			continue
		}
		v, err := url.PathUnescape(c.Value)
		if err != nil {
			v = c.Value
		}
		cookies[c.Name] = strings.ToValidUTF8(v, "\ufffd")
	}
	delete(headers, "cookie")
	vm.Set("query", p.dict(firsts(r.URL.Query())))
	vm.Set("form", p.dict(firsts(r.PostForm)))
	vm.Set("cookies", p.dict(cookies))
	vm.Set("request", object(map[string]any{
		"method": r.Method, "path": strings.ToValidUTF8(r.URL.Path, "\ufffd"), "url": r.URL.RequestURI(), "host": r.Host,
		"ip": remote(r), "headers": p.dict(headers), "body": strings.ToValidUTF8(body, "\ufffd"),
		"values": func(c call) goja.Value {
			var l []any
			for _, v := range append(r.PostForm[text(c.Argument(0))], r.URL.Query()[text(c.Argument(0))]...) {
				l = append(l, strings.ToValidUTF8(v, "\ufffd"))
			}
			return vm.NewArray(l...)
		},
	}))

	response := object(map[string]any{
		"setHeader": func(c call) goja.Value {
			name := http.CanonicalHeaderKey(text(c.Argument(0)))
			switch name {
			case "", "Content-Length", "Transfer-Encoding", "Connection", "Set-Cookie":
				p.throw("setHeader cannot set %q", name)
			}
			p.header.Set(name, text(c.Argument(1)))
			return nothing
		},
		"redirect": func(c call) goja.Value {
			status := int64(http.StatusSeeOther)
			if v := c.Argument(1); !goja.IsUndefined(v) {
				status = v.ToInteger()
			}
			to := text(c.Argument(0))
			if to == "" || status < 300 || status > 399 || status == 304 {
				p.throw("redirect needs an address, and a status from 300 to 399 if any")
			}
			p.status = int(status)
			p.header.Set("Location", to)
			p.stop()
			return nothing
		},
		"cookie": func(c call) goja.Value {
			k := &http.Cookie{Name: text(c.Argument(0)), Value: url.PathEscape(text(c.Argument(1))), Path: "/", HttpOnly: true, SameSite: http.SameSiteLaxMode}
			if k.Name == userCookie || k.Name == signInCookie {
				p.throw("this cookie belongs to hi.login")
			}
			if v := c.Argument(1); goja.IsNull(v) || goja.IsUndefined(v) {
				k.MaxAge = -1
			}
			if o, ok := c.Argument(2).(*goja.Object); ok {
				if v := o.Get("days"); v != nil && k.MaxAge == 0 {
					k.MaxAge = int(v.ToFloat() * 24 * 3600)
				}
				if v := o.Get("path"); v != nil {
					k.Path = text(v)
				}
				if v := o.Get("httpOnly"); v != nil {
					k.HttpOnly = v.ToBoolean()
				}
			}
			line := k.String()
			if line == "" {
				p.throw("%q cannot be the name of a cookie", k.Name)
			}
			p.header.Add("Set-Cookie", line)
			return nothing
		},
	})
	response.DefineAccessorProperty("status", vm.ToValue(func(call) goja.Value { return vm.ToValue(p.status) }),
		vm.ToValue(func(c call) goja.Value {
			n := c.Argument(0).ToInteger()
			if n < 200 || n > 599 {
				p.throw("the status must be from 200 to 599")
			}
			p.status = int(n)
			return nothing
		}), goja.FLAG_FALSE, goja.FLAG_TRUE)
	vm.Set("response", response)

	vm.Set("$store", object(map[string]any{
		"get": func(c call) goja.Value {
			if v := p.saved().get(text(c.Argument(0))); v != nil {
				return vm.ToValue(string(v))
			}
			return nothing
		},
		"set": func(c call) goja.Value {
			p.saved().now[text(c.Argument(0))] = []byte(text(c.Argument(1)))
			return nothing
		},
		"delete": func(c call) goja.Value { p.saved().now[text(c.Argument(0))] = nil; return nothing },
		"keys": func(call) goja.Value {
			var l []any
			for _, k := range p.saved().keys() {
				l = append(l, k)
			}
			return vm.NewArray(l...)
		},
	}))

	vm.Set("$write", func(c call) goja.Value { p.write(text(c.Argument(0))); return nothing })
	vm.Set("$escape", func(c call) goja.Value { p.write(html.EscapeString(text(c.Argument(0)))); return nothing })
	vm.Set("$load", p.load)
	vm.Set("escapeHtml", func(c call) goja.Value { return vm.ToValue(html.EscapeString(text(c.Argument(0)))) })
	vm.Set("exit", func(call) goja.Value { p.stop(); return nothing })
	vm.Set("randomId", func(call) goja.Value { return vm.ToValue(randomID()) })
	vm.Set("hashPassword", func(c call) goja.Value {
		b, err := bcrypt.GenerateFromPassword([]byte(text(c.Argument(0))), bcrypt.DefaultCost)
		if err != nil {
			p.throw("%v", err)
		}
		return vm.ToValue(string(b))
	})
	vm.Set("checkPassword", func(c call) goja.Value {
		return vm.ToValue(bcrypt.CompareHashAndPassword([]byte(text(c.Argument(1))), []byte(text(c.Argument(0)))) == nil)
	})
	vm.Set("log", func(c call) goja.Value {
		var l []string
		for _, a := range c.Arguments {
			l = append(l, text(a))
		}
		if p.logged++; p.logged <= maxLogLines {
			p.s.log.add(fmt.Sprintf(":%d log: %s: %s", p.s.port, clean(r.URL.Path), clean(strings.Join(l, " "))))
		}
		return nothing
	})
	return p.defineHi()
}

// defineHi adds hi.user, hi.login and the rest of signing in with a hi account.
func (p *run) defineHi() error {
	vm, r := p.vm, p.r
	key, err := p.s.data.key()
	if err != nil {
		return err
	}
	hi := vm.NewObject()
	hi.Set("available", fromHi(r)) // whether hi.login can work at this address
	var user goja.Value = goja.Null()
	visitor := ""
	if v, ok := getSigned(key, r, userCookie); ok {
		o := vm.NewObject()
		o.Set("id", v.ID)
		o.Set("name", v.Name)
		user, visitor = o, v.ID
	}
	hi.Set("user", user)
	// Forms carry this, so that the page can tell its own from forged ones.
	hi.Set("token", mac(key, "token "+strings.ToLower(hostOf(r))+" "+visitor))
	hi.Set("login", func(c goja.FunctionCall) goja.Value {
		to := text(c.Argument(0))
		if to == "" {
			if to = r.URL.EscapedPath(); r.Method != "POST" && r.URL.RawQuery != "" {
				to += "?" + r.URL.RawQuery
			}
		}
		if !localPath(to) {
			p.throw("hi.login needs an address on this site that starts with /")
		}
		at, err := startSignIn(p.header, key, r, to)
		if err != nil {
			p.throw("%v", err)
		}
		p.status = http.StatusSeeOther
		p.header.Set("Location", at)
		p.stop()
		return goja.Undefined()
	})
	hi.Set("logout", func(goja.FunctionCall) goja.Value {
		setCookie(p.header, userCookie, "", -1)
		hi.Set("user", goja.Null())
		return goja.Undefined()
	})
	return vm.Set("hi", hi)
}

// load finds the file of an include. It returns the folder of the file and the
// function that writes it; other files than JavaScript pages are written at once.
func (p *run) load(c goja.FunctionCall) goja.Value {
	dir, name := text(c.Argument(0)), text(c.Argument(1))
	if !strings.HasPrefix(name, "/") {
		name = dir + "/" + name
	}
	name = strings.TrimPrefix(path.Clean("/"+name), "/")
	f, err := p.files.open(name)
	if err != nil {
		p.throw("include: %s", *p.files.reason)
	}
	defer f.Close()
	if st, err := f.Stat(); err != nil || st.IsDir() {
		p.throw("include: %s is a folder", name)
	}
	if !strings.EqualFold(path.Ext(name), ScriptExt) {
		if isProgram(name) {
			p.throw("include: %s is a program of another kind", name)
		}
		b, err := io.ReadAll(io.LimitReader(f, maxPage+1))
		if err != nil {
			p.throw("include: %v", err)
		}
		p.write(string(b))
		return goja.Undefined()
	}
	s := p.scripts[name]
	if s == nil {
		if s, err = p.s.compiled(f, name); err != nil {
			p.throw("include: %v", err)
		}
		p.scripts[name] = s
	}
	fn, err := p.vm.RunProgram(s.prog)
	if err != nil {
		p.throw("include: %v", err)
	}
	return p.vm.NewArray(path.Dir("/"+name), fn)
}
