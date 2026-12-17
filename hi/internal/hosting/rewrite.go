package hosting

import (
	"errors"
	"fmt"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"time"

	"github.com/dlclark/regexp2"
)

// mod_rewrite, as it works in .htaccess files.

type rewrite struct {
	on    bool
	base  string
	rules []rewriteRule
}

type rewriteRule struct {
	conds        []rewriteCond
	re           *regexp2.Regexp
	not          bool
	to           string
	status       int // of R, F and G, or 0
	last, end    bool
	chain, again bool
	raw          bool // NE
	addQuery     bool
	dropQuery    bool
	skip         int
	contentType  string
}

type rewriteCond struct {
	test    string
	re      *regexp2.Regexp
	op      string // instead of re: -f, =, -lt and so on
	operand string
	not, or bool
}

// flags splits [A,B=c] into its parts.
func flags(s string) ([][2]string, error) {
	if !strings.HasPrefix(s, "[") || !strings.HasSuffix(s, "]") {
		return nil, errors.New("flags are written as [A,B], without spaces")
	}
	var out [][2]string
	for _, f := range strings.Split(s[1:len(s)-1], ",") {
		if f = strings.TrimSpace(f); f != "" {
			k, v, _ := strings.Cut(f, "=")
			out = append(out, [2]string{strings.ToUpper(k), v})
		}
	}
	return out, nil
}

func (p *htParser) rewriteDirective(d string, args []string) error {
	if p.h.rewrite == nil {
		p.h.rewrite = &rewrite{}
	}
	w := p.h.rewrite
	switch d {
	case "rewriteengine":
		on, err := onOff(args[0])
		if err == nil {
			w.on = *on
		}
		return err
	case "rewritebase":
		if !strings.HasPrefix(args[0], "/") {
			return errors.New("RewriteBase starts with /")
		}
		w.base = strings.TrimSuffix(args[0], "/") + "/"
		return nil
	case "rewritecond":
		return p.rewriteCond(args)
	}

	if len(args) < 2 {
		return errors.New("RewriteRule needs a pattern and a target")
	}
	r := rewriteRule{to: args[1], conds: p.conds}
	p.conds = nil
	var noCase bool
	if len(args) == 3 {
		fs, err := flags(args[2])
		if err != nil {
			return err
		}
		for _, f := range fs {
			switch f[0] {
			case "L", "LAST":
				r.last = true
			case "END":
				r.last, r.end = true, true
			case "NC", "NOCASE":
				noCase = true
			case "NE", "NOESCAPE":
				r.raw = true
			case "QSA", "QSAPPEND":
				r.addQuery = true
			case "QSD", "QSDISCARD":
				r.dropQuery = true
			case "C", "CHAIN":
				r.chain = true
			case "N", "NEXT":
				r.again = true
			case "F", "FORBIDDEN":
				r.status = http.StatusForbidden
			case "G", "GONE":
				r.status = http.StatusGone
			case "R", "REDIRECT":
				names := map[string]int{"": 302, "temp": 302, "permanent": 301, "seeother": 303}
				n, ok := names[strings.ToLower(f[1])]
				if !ok {
					if n, err = strconv.Atoi(f[1]); err != nil || n < 300 || n > 599 {
						return errors.New("R needs a status from 300 to 599")
					}
				}
				r.status = n
			case "S", "SKIP":
				if r.skip, err = strconv.Atoi(f[1]); err != nil || r.skip < 0 {
					return errors.New("S needs a number")
				}
			case "T", "TYPE":
				r.contentType = f[1]
			case "PT", "PASSTHROUGH", "DPI", "DISCARDPATH", "NS", "NOSUBREQ":
			case "E", "ENV", "CO", "COOKIE", "B", "BNP":
				p.note("the flag %s of RewriteRule is not supported and was skipped", f[0])
			default:
				return errors.New("hi-host does not support the flag " + f[0] + " of RewriteRule")
			}
		}
	}
	pattern, not := strings.CutPrefix(args[0], "!")
	r.not = not
	var err error
	if r.re, err = compile(pattern, noCase); err != nil {
		return err
	}
	w.rules = append(w.rules, r)
	return nil
}

func (p *htParser) rewriteCond(args []string) error {
	if len(args) < 2 || strings.EqualFold(args[0], "expr") {
		return errors.New("RewriteCond needs a text and a pattern")
	}
	c := rewriteCond{test: args[0]}
	var noCase bool
	if len(args) == 3 {
		fs, err := flags(args[2])
		if err != nil {
			return err
		}
		for _, f := range fs {
			switch f[0] {
			case "NC", "NOCASE":
				noCase = true
			case "OR", "ORNEXT":
				c.or = true
			case "NV", "NOVARY":
			default:
				return errors.New("RewriteCond has no flag " + f[0])
			}
		}
	}
	for _, v := range variable.FindAllStringSubmatch(c.test, -1) {
		if !knownVariable(v[1]) {
			return errors.New("hi-host does not know " + v[0])
		}
	}
	pattern, not := strings.CutPrefix(args[1], "!")
	c.not = not
	for _, op := range []string{"-lt", "-le", "-gt", "-ge", "-eq", "-ne"} {
		if rest, ok := strings.CutPrefix(pattern, op); ok {
			if n, err := strconv.Atoi(strings.TrimSpace(rest)); err == nil {
				c.op, c.operand = op, strconv.Itoa(n)
			}
		}
	}
	switch {
	case c.op != "":
	case pattern == "-f", pattern == "-F", pattern == "-U", pattern == "-d", pattern == "-s",
		pattern == "-l", pattern == "-L", pattern == "-h", pattern == "-x":
		c.op = pattern
	case pattern != "" && strings.ContainsRune("=<>", rune(pattern[0])):
		n := 1
		if pattern[0] != '=' && strings.HasPrefix(pattern[1:], "=") {
			n = 2
		}
		c.op, c.operand = pattern[:n], pattern[n:]
		if c.operand == `""` {
			c.operand = ""
		}
		if noCase {
			c.op, c.operand = "i"+c.op, strings.ToLower(c.operand)
		}
	default:
		var err error
		if c.re, err = compile(pattern, noCase); err != nil {
			return err
		}
	}
	p.conds = append(p.conds, c)
	return nil
}

// state is the request while rules change its address.
type state struct {
	s     *site
	r     *http.Request
	root  *os.Root
	path  string // decoded, always starting with one slash
	query string
	again bool // an earlier round changed the address
}

var variable = regexp.MustCompile(`%\{([^}]*)\}`)

var variables = map[string]func(*state) string{
	"DOCUMENT_ROOT":    func(t *state) string { return strings.TrimSuffix(filepath.ToSlash(t.s.dir), "/") },
	"REQUEST_FILENAME": func(t *state) string { return strings.TrimSuffix(filepath.ToSlash(t.s.dir), "/") + t.path },
	"REQUEST_URI":      func(t *state) string { return t.path },
	"QUERY_STRING":     func(t *state) string { return t.query },
	"REQUEST_METHOD":   func(t *state) string { return t.r.Method },
	"THE_REQUEST":      func(t *state) string { return t.r.Method + " " + t.r.RequestURI + " " + t.r.Proto },
	"SERVER_PROTOCOL":  func(t *state) string { return t.r.Proto },
	"HTTP_HOST":        func(t *state) string { return t.r.Host },
	"SERVER_NAME":      func(t *state) string { return hostOf(t.r) },
	"SERVER_PORT":      func(t *state) string { return strconv.Itoa(t.s.port) },
	"SERVER_SOFTWARE":  func(t *state) string { return "hi-host" },
	"HTTP_USER_AGENT":  func(t *state) string { return t.r.UserAgent() },
	"HTTP_REFERER":     func(t *state) string { return t.r.Referer() },
	"HTTP_COOKIE":      func(t *state) string { return t.r.Header.Get("Cookie") },
	"HTTP_ACCEPT":      func(t *state) string { return t.r.Header.Get("Accept") },
	"REMOTE_USER":      func(t *state) string { u, _, _ := t.r.BasicAuth(); return u },
	"REMOTE_HOST":      func(t *state) string { return remote(t.r) },
	"REMOTE_ADDR":      func(t *state) string { return remote(t.r) },
	"PATH_INFO":        func(t *state) string { return "" },
	// Visitors of a hi domain do use an encrypted connection, up to the central server.
	"HTTPS": func(t *state) string {
		if fromHi(t.r) {
			return "on"
		}
		return "off"
	},
	"REQUEST_SCHEME": func(t *state) string {
		if fromHi(t.r) {
			return "https"
		}
		return "http"
	},
	"SCRIPT_FILENAME": func(t *state) string { return strings.TrimSuffix(filepath.ToSlash(t.s.dir), "/") + t.path },
	"TIME_YEAR":       func(*state) string { return time.Now().Format("2006") },
	"TIME_MON":        func(*state) string { return time.Now().Format("01") },
	"TIME_DAY":        func(*state) string { return time.Now().Format("02") },
	"TIME_HOUR":       func(*state) string { return time.Now().Format("15") },
	"TIME_MIN":        func(*state) string { return time.Now().Format("04") },
	"TIME_SEC":        func(*state) string { return time.Now().Format("05") },
	"TIME_WDAY":       func(*state) string { return strconv.Itoa(int(time.Now().Weekday())) },
	"TIME":            func(*state) string { return time.Now().Format("20060102150405") },
}

func remote(r *http.Request) string {
	if ip := clientAddr(r); ip.IsValid() {
		return ip.String()
	}
	return ""
}

func knownVariable(name string) bool {
	up := strings.ToUpper(name)
	return variables[up] != nil || strings.HasPrefix(up, "HTTP:") || strings.HasPrefix(up, "ENV:")
}

func (t *state) value(name string) string {
	up := strings.ToUpper(name)
	if f := variables[up]; f != nil {
		return f(t)
	}
	if strings.HasPrefix(up, "HTTP:") {
		return t.r.Header.Get(name[5:])
	}
	if up == "ENV:REDIRECT_STATUS" && t.again {
		return "200"
	}
	return ""
}

func groups(m *regexp2.Match) []string {
	var out []string
	if m != nil {
		for _, g := range m.Groups() {
			out = append(out, g.String())
		}
	}
	return out
}

// expandGroups replaces $1 or %1.
func expandGroups(s string, sign byte, g []string) string {
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		switch {
		case s[i] == '\\' && i+1 < len(s):
			i++
			b.WriteByte(s[i])
		case s[i] == sign && i+1 < len(s) && s[i+1] >= '0' && s[i+1] <= '9':
			i++
			if n := int(s[i] - '0'); n < len(g) {
				b.WriteString(g[n])
			}
		default:
			b.WriteByte(s[i])
		}
	}
	return b.String()
}

// expand fills in $1, %1 and %{NAME} in one pass, so that nothing a visitor sends
// is expanded again.
func (t *state) expand(s string, rule, cond []string) string {
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		c := s[i]
		if i+1 < len(s) {
			next := s[i+1]
			if c == '\\' {
				b.WriteByte(next)
				i++
				continue
			}
			if (c == '$' || c == '%') && next >= '0' && next <= '9' {
				g := rule
				if c == '%' {
					g = cond
				}
				if n := int(next - '0'); n < len(g) {
					b.WriteString(g[n])
				}
				i++
				continue
			}
			if c == '%' && next == '{' {
				if end := strings.IndexByte(s[i:], '}'); end > 0 {
					b.WriteString(t.value(s[i+2 : i+end]))
					i += end
					continue
				}
			}
		}
		b.WriteByte(c)
	}
	return b.String()
}

func (c *rewriteCond) holds(t *state, rule, last []string) (bool, []string, error) {
	text := t.expand(c.test, rule, last)
	if c.re != nil {
		m, err := c.re.FindStringMatch(text)
		if err != nil {
			return false, nil, err
		}
		return (m != nil) != c.not, groups(m), nil
	}
	op := c.op
	if strings.HasPrefix(op, "i") {
		op, text = op[1:], strings.ToLower(text)
	}
	var ok bool
	switch op {
	case "=":
		ok = text == c.operand
	case "<":
		ok = text < c.operand
	case ">":
		ok = text > c.operand
	case "<=":
		ok = text <= c.operand
	case ">=":
		ok = text >= c.operand
	case "-lt", "-le", "-gt", "-ge", "-eq", "-ne":
		a, _ := strconv.Atoi(strings.TrimSpace(text))
		b, _ := strconv.Atoi(c.operand)
		ok = map[string]bool{"-lt": a < b, "-le": a <= b, "-gt": a > b, "-ge": a >= b, "-eq": a == b, "-ne": a != b}[op]
	default:
		ok = t.test(op, text)
	}
	return ok != c.not, nil, nil
}

// test answers -f, -d and their like, for names inside the site only.
func (t *state) test(op, name string) bool {
	if op != "-F" && op != "-U" {
		var ok bool
		if name, ok = strings.CutPrefix(name, variables["DOCUMENT_ROOT"](t)); !ok {
			return false
		}
	}
	name = strings.TrimPrefix(path.Clean("/"+name), "/")
	for _, part := range strings.Split(name, "/") {
		if badName(part) {
			return false
		}
	}
	name = filepath.FromSlash(name)
	if name == "" {
		name = "."
	}
	st, err := t.root.Stat(name)
	if op == "-l" || op == "-L" || op == "-h" {
		st, err = t.root.Lstat(name)
	}
	if err != nil {
		return false
	}
	switch op {
	case "-d":
		return st.IsDir()
	case "-s":
		return st.Mode().IsRegular() && st.Size() > 0
	case "-l", "-L", "-h":
		return st.Mode()&os.ModeSymlink != 0
	case "-x":
		return st.Mode()&0o111 != 0
	}
	return st.Mode().IsRegular() || op == "-U"
}

// outcome is what the rules want: an answer with status, or a changed address.
type outcome struct {
	status      int
	location    string
	contentType string
	changed     bool
	end         bool
}

var absolute = regexp.MustCompile(`^[a-zA-Z][a-zA-Z0-9+.-]*://`)

// run applies the rules of the .htaccess in the folder with address dir.
func (w *rewrite) run(t *state, dir string) (outcome, error) {
	var out outcome
	base := w.base
	if base == "" {
		base = dir
	}
	before, beforeQuery := t.path, t.query
	cur := strings.TrimPrefix(t.path, dir)
	whole := t.path // the address of cur
	rounds := 0
	for i := 0; i < len(w.rules); i++ {
		r := &w.rules[i]
		ok, g, last, err := r.applies(t, cur)
		if err != nil {
			return out, fmt.Errorf("RewriteRule: %w", err)
		}
		if !ok {
			for r.chain && i+1 < len(w.rules) { // the rest of the chain too
				i++
				r = &w.rules[i]
			}
			continue
		}
		if r.contentType != "" {
			out.contentType = r.contentType
		}
		if r.status >= 400 {
			out.status = r.status
			return out, nil
		}
		if r.to != "-" {
			to, query, hasQuery := strings.Cut(r.to, "?")
			to = t.expand(to, g, last)
			query = t.expand(query, g, last)
			switch {
			case hasQuery && r.addQuery && t.query != "" && query != "":
				query += "&" + t.query
			case hasQuery && r.addQuery && query == "":
				query = t.query
			case !hasQuery && !r.dropQuery:
				query = t.query
			}
			if absolute.MatchString(to) {
				if out.status = r.status; out.status == 0 {
					out.status = http.StatusFound
				}
				out.location = to
				if !r.raw {
					n := len(absolute.FindString(to))
					out.location = to[:n] + escapePath(to[n:])
				}
				if query != "" {
					out.location += "?" + query
				}
				return out, nil
			}
			if !strings.HasPrefix(to, "/") {
				to = base + to
			}
			// DOCUMENT_ROOT in front is the same as nothing.
			if rest, ok := strings.CutPrefix(to, variables["DOCUMENT_ROOT"](t)+"/"); ok {
				to = "/" + rest
			}
			t.query = query
			whole = cleanPath(to)
			if r.status != 0 {
				// Escaped or not, it stays an address of this site.
				out.status, out.location = r.status, to
				if !r.raw {
					out.location = escapePath(to)
				}
				out.location = "/" + strings.TrimLeft(out.location, "/\\")
				if query != "" {
					out.location += "?" + query
				}
				return out, nil
			}
			cur = strings.TrimPrefix(whole, dir)
		} else if r.status != 0 {
			out.status, out.location = r.status, escapePath(whole)
			if t.query != "" {
				out.location += "?" + t.query
			}
			return out, nil
		}
		if r.end {
			out.end = true
		}
		if r.last {
			break
		}
		if r.again {
			if rounds++; rounds > 100 {
				return out, errors.New("the flag N repeats the rules without end")
			}
			i = -1
			continue
		}
		i += r.skip
	}
	t.path = whole
	out.changed = t.path != before || t.query != beforeQuery
	return out, nil
}

func (r *rewriteRule) applies(t *state, cur string) (bool, []string, []string, error) {
	m, err := r.re.FindStringMatch(cur)
	if err != nil || (m != nil) == r.not {
		return false, nil, nil, err
	}
	g := groups(m)
	var last []string
	for i := 0; i < len(r.conds); i++ {
		ok, found, err := r.conds[i].holds(t, g, last)
		if err != nil {
			return false, nil, nil, err
		}
		if ok {
			if found != nil {
				last = found
			}
			for i < len(r.conds) && r.conds[i].or { // one of them is enough
				i++
			}
		} else if !r.conds[i].or {
			return false, nil, nil, nil
		}
	}
	return true, g, last, nil
}

// cleanPath removes . and .. and double slashes, and keeps a slash at the end.
func cleanPath(p string) string {
	c := path.Clean("/" + p)
	if c != "/" && (strings.HasSuffix(p, "/") || strings.HasSuffix(p, "/.") || strings.HasSuffix(p, "/..")) {
		c += "/"
	}
	return c
}

// escapePath writes a path so that it can stand in an address.
func escapePath(p string) string {
	var b strings.Builder
	for i := 0; i < len(p); i++ {
		c := p[i]
		if c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || strings.IndexByte("$-_.+!*'(),:@&=/~;", c) >= 0 {
			b.WriteByte(c)
		} else {
			fmt.Fprintf(&b, "%%%02X", c)
		}
	}
	return b.String()
}
