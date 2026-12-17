package hosting

import (
	"errors"
	"fmt"
	"io"
	"maps"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/dlclark/regexp2"
)

// This file reads .htaccess files as Apache 2.4 does, as far as they make sense
// for plain files. A directive that only improves something is skipped with a
// note in the log if hi-host lacks it. One that could be there to protect
// something, or that nobody knows, makes the folder answer 500, as in Apache.

const htaccessName = ".htaccess"

// section is what a .htaccess file, or a <Files> part of one, sets. Empty fields
// leave the value of the folder above.
type section struct {
	indexes        *bool
	index          []string
	indexIgnore    []string
	fallback       *string
	errorDocs      map[int]string
	types          map[string]string // by extension
	charsets       map[string]string
	encodings      map[string]string
	programs       map[string]bool // extensions that Apache would run
	defaultCharset *string
	forceType      *string
	headers        []headerOp
	expiresOn      *bool
	expiresDefault *expiry
	expiresBy      map[string]expiry
	redirects      []redirect

	authType, authName, authFile *string
	require                      *require
	hosts                        *hostRules
	satisfyAny                   *bool
}

type fileSection struct {
	match func(name string) bool
	section
}

type htaccess struct {
	section
	files   []fileSection
	rewrite *rewrite // nil if it says nothing about rewriting
	notes   []string
}

type headerOp struct {
	op, name, value string
	always          bool
}

type expiry struct {
	modified bool // counts from the last change of the file, not from now
	after    time.Duration
}

type redirect struct {
	status int
	prefix string
	re     *regexp2.Regexp // instead of prefix
	to     string
}

func merged[K comparable, V any](base, over map[K]V) map[K]V {
	if len(over) == 0 {
		return base
	}
	m := maps.Clone(base)
	if m == nil {
		m = map[K]V{}
	}
	maps.Copy(m, over)
	return m
}

func override[T any](base **T, over *T) {
	if over != nil {
		*base = over
	}
}

// apply puts o on top of s. Neither's maps and slices are changed in place.
func (s *section) apply(o *section) {
	override(&s.indexes, o.indexes)
	if o.index != nil {
		s.index = o.index
	}
	s.indexIgnore = slices.Concat(s.indexIgnore, o.indexIgnore)
	override(&s.fallback, o.fallback)
	s.errorDocs = merged(s.errorDocs, o.errorDocs)
	s.types = merged(s.types, o.types)
	s.charsets = merged(s.charsets, o.charsets)
	s.encodings = merged(s.encodings, o.encodings)
	s.programs = merged(s.programs, o.programs)
	override(&s.defaultCharset, o.defaultCharset)
	override(&s.forceType, o.forceType)
	s.headers = slices.Concat(s.headers, o.headers)
	override(&s.expiresOn, o.expiresOn)
	override(&s.expiresDefault, o.expiresDefault)
	s.expiresBy = merged(s.expiresBy, o.expiresBy)
	s.redirects = slices.Concat(o.redirects, s.redirects) // the nearest folder comes first
	override(&s.authType, o.authType)
	override(&s.authName, o.authName)
	override(&s.authFile, o.authFile)
	override(&s.require, o.require)
	override(&s.hosts, o.hosts)
	override(&s.satisfyAny, o.satisfyAny)
}

// compile makes a regular expression of Perl's kind. A pattern that takes too
// long to match is an error, so that no visitor can keep the computer busy.
func compile(pattern string, ignoreCase bool) (*regexp2.Regexp, error) {
	o := regexp2.None
	if ignoreCase {
		o = regexp2.IgnoreCase
	}
	re, err := regexp2.Compile(pattern, regexp2.RegexOptions(o))
	if err != nil {
		return nil, err
	}
	re.MatchTimeout = 250 * time.Millisecond
	return re, nil
}

// Windows opens a file by its name in any case.
const foldNames = runtime.GOOS == "windows"

// words splits a line into arguments, which may be quoted.
func words(line string) ([]string, error) {
	var out []string
	for {
		line = strings.TrimLeft(line, " \t")
		if line == "" {
			return out, nil
		}
		if q := line[0]; q == '"' || q == '\'' {
			var b strings.Builder
			i := 1
			for ; i < len(line) && line[i] != q; i++ {
				if line[i] == '\\' && i+1 < len(line) && (line[i+1] == q || line[i+1] == '\\') {
					i++
				}
				b.WriteByte(line[i])
			}
			if i >= len(line) {
				return nil, errors.New("a quotation mark is missing")
			}
			out, line = append(out, b.String()), line[i+1:]
			continue
		}
		i := strings.IndexAny(line, " \t")
		if i < 0 {
			i = len(line)
		}
		out, line = append(out, line[:i]), line[i:]
	}
}

// modules are the parts of Apache that hi-host stands in for, for <IfModule>.
var modules = map[string]bool{
	"alias": true, "rewrite": true, "headers": true, "expires": true, "mime": true, "dir": true,
	"autoindex": true, "auth_basic": true, "authn_core": true, "authn_file": true,
	"authz_core": true, "authz_host": true, "authz_user": true, "access_compat": true, "version": true,
}

// Directives without a use here. Leaving them out protects nobody less.
var harmless = map[string]bool{
	"addalt": true, "addaltbyencoding": true, "addaltbytype": true, "adddescription": true, "addicon": true,
	"addiconbyencoding": true, "addiconbytype": true, "addlanguage": true, "addoutputfilter": true,
	"addoutputfilterbytype": true, "allowoverride": true, "authbasicprovider": true, "authbasicauthoritative": true,
	"browsermatch": true, "browsermatchnocase": true, "checkspelling": true, "contentdigest": true,
	"defaulticon": true, "defaultlanguage": true, "defaulttype": true, "deflatecompressionlevel": true,
	"directoryslash": true, "enablemmap": true, "enablesendfile": true, "fileetag": true, "filterchain": true,
	"filterdeclare": true, "filterprovider": true, "forcelanguagepriority": true, "headername": true,
	"indexoptions": true, "indexorderdefault": true, "indexstylesheet": true, "languagepriority": true,
	"limitrequestbody": true, "multiviewsmatch": true, "passenv": true, "php_flag": true, "php_value": true,
	"readmename": true, "removeencoding": true, "removehandler": true, "removelanguage": true, "removetype": true,
	"removecharset": true, "requestheader": true, "rewriteoptions": true, "serversignature": true, "setenv": true,
	"setenvif": true, "setenvifnocase": true, "setoutputfilter": true, "unsetenv": true, "addinputfilter": true,
	"setinputfilter": true, "removeoutputfilter": true, "removeinputfilter": true, "serveradmin": true,
	"brotlicompressionquality": true, "suphp_configpath": true, "modpagespeed": true, "cookietracking": true,
}

type htParser struct {
	post  bool // read for a POST request, which <Limit> can single out
	h     *htaccess
	cur   *section // the file itself, or the <Files> being read
	conds []rewriteCond
}

func parseHtaccess(text string, post bool) (*htaccess, error) {
	p := &htParser{post: post, h: &htaccess{}}
	p.cur = &p.h.section
	text = strings.ReplaceAll(strings.TrimPrefix(text, "\ufeff"), "\r\n", "\n")
	type open struct {
		tag  string
		skip bool
		done func() error
	}
	var stack []open
	skipping := func() bool { return slices.ContainsFunc(stack, func(o open) bool { return o.skip }) }
	lines := strings.Split(text, "\n")
	for i := 0; i < len(lines); i++ {
		at, line := i+1, lines[i]
		for strings.HasSuffix(line, "\\") && i+1 < len(lines) {
			i++
			line = line[:len(line)-1] + lines[i]
		}
		line = strings.TrimSpace(line)
		if line == "" || line[0] == '#' {
			continue
		}
		err := func() error {
			if strings.HasPrefix(line, "</") {
				tag := strings.ToLower(strings.TrimSpace(strings.Trim(line, "</>")))
				if len(stack) == 0 || stack[len(stack)-1].tag != tag {
					return fmt.Errorf("%s closes nothing", line)
				}
				o := stack[len(stack)-1]
				stack = stack[:len(stack)-1]
				if o.done != nil && !o.skip && !skipping() {
					return o.done()
				}
				return nil
			}
			if line[0] == '<' {
				if !strings.HasSuffix(line, ">") {
					return errors.New("a > is missing")
				}
				inner := strings.TrimSpace(line[1 : len(line)-1])
				tag, rest, _ := strings.Cut(strings.ReplaceAll(inner, "\t", " "), " ")
				o := open{tag: strings.ToLower(tag)}
				if skipping() {
					o.skip = true
				} else {
					args, err := words(rest)
					if err != nil {
						return err
					}
					if o.skip, o.done, err = p.open(o.tag, args); err != nil {
						return err
					}
				}
				stack = append(stack, o)
				return nil
			}
			if skipping() {
				return nil
			}
			args, err := words(line)
			if err != nil {
				return err
			}
			return p.directive(args[0], args[1:])
		}()
		if err != nil {
			return nil, fmt.Errorf("line %d: %w", at, err)
		}
	}
	if len(stack) > 0 {
		return nil, fmt.Errorf("<%s> is not closed", stack[len(stack)-1].tag)
	}
	if len(p.conds) > 0 {
		return nil, errors.New("the last RewriteCond has no RewriteRule")
	}
	return p.h, nil
}

// open starts a <part>. It says whether to skip what is inside, and what to do
// at the end.
func (p *htParser) open(tag string, args []string) (bool, func() error, error) {
	one := func() (string, bool, error) {
		if len(args) != 1 {
			return "", false, fmt.Errorf("<%s> needs one argument", tag)
		}
		name, not := strings.CutPrefix(args[0], "!")
		return strings.ToLower(name), not, nil
	}
	switch tag {
	case "ifmodule":
		name, not, err := one()
		name = strings.TrimSuffix(strings.TrimSuffix(strings.TrimPrefix(name, "mod_"), ".c"), "_module")
		return modules[name] == not, nil, err
	case "ifdefine":
		_, not, err := one()
		return !not, nil, err
	case "ifversion":
		yes, err := ifVersion(args)
		return !yes, nil, err
	case "limit", "limitexcept":
		// Apache treats GET and HEAD as one. Other methods than POST are never answered.
		listed := slices.ContainsFunc(args, func(a string) bool {
			return strings.EqualFold(a, "POST") == p.post && (p.post || strings.EqualFold(a, "GET") || strings.EqualFold(a, "HEAD"))
		})
		return listed != (tag == "limit"), nil, nil
	case "files", "filesmatch":
		if p.cur != &p.h.section {
			return false, nil, errors.New("<Files> cannot be inside another <Files>")
		}
		regex := tag == "filesmatch"
		if tag == "files" && len(args) == 2 && args[0] == "~" {
			regex, args = true, args[1:]
		}
		if len(args) != 1 {
			return false, nil, fmt.Errorf("<%s> needs one argument", tag)
		}
		match, err := fileMatcher(args[0], regex)
		if err != nil {
			return false, nil, err
		}
		f := &fileSection{match: match}
		p.cur = &f.section
		return false, func() error {
			p.h.files = append(p.h.files, *f)
			p.cur = &p.h.section
			return nil
		}, nil
	case "requireall", "requireany", "requirenone":
		outer := p.cur.require
		group := &require{kind: strings.TrimPrefix(tag, "require")}
		p.cur.require = group
		cur := p.cur
		return false, func() error {
			if outer == nil {
				outer = &require{kind: "any"}
			}
			outer.parts = append(outer.parts, group)
			cur.require = outer
			return nil
		}, nil
	}
	return false, nil, fmt.Errorf("hi-host does not support <%s>", tag)
}

func fileMatcher(pattern string, regex bool) (func(string) bool, error) {
	if regex {
		re, err := compile(pattern, foldNames)
		if err != nil {
			return nil, err
		}
		return func(name string) bool {
			ok, err := re.MatchString(name)
			return ok || err != nil
		}, nil
	}
	if _, err := path.Match(pattern, ""); err != nil {
		return nil, err
	}
	return func(name string) bool { return glob(pattern, name) }, nil
}

func glob(pattern, name string) bool {
	if foldNames {
		pattern, name = strings.ToLower(pattern), strings.ToLower(name)
	}
	ok, _ := path.Match(pattern, name)
	return ok
}

func ifVersion(args []string) (bool, error) {
	op := "="
	if len(args) == 2 {
		op, args = args[0], args[1:]
	}
	if len(args) != 1 {
		return false, errors.New("<IfVersion> needs a version")
	}
	not := strings.HasPrefix(op, "!")
	var cmp int
	for i, part := range strings.Split(args[0], ".") {
		n, err := strconv.Atoi(part)
		if err != nil || i > 2 {
			return false, errors.New("<IfVersion> needs a version such as 2.4")
		}
		if cmp == 0 {
			cmp = []int{2, 4, 62}[i] - n
		}
	}
	var yes bool
	switch strings.TrimPrefix(op, "!") {
	case "=", "==", "":
		yes = cmp == 0
	case ">":
		yes = cmp > 0
	case ">=":
		yes = cmp >= 0
	case "<":
		yes = cmp < 0
	case "<=":
		yes = cmp <= 0
	default:
		return false, errors.New("<IfVersion> cannot compare with " + op)
	}
	return yes != not, nil
}

func (p *htParser) note(format string, args ...any) {
	p.h.notes = append(p.h.notes, fmt.Sprintf(format, args...))
}

func onOff(s string) (*bool, error) {
	on := strings.EqualFold(s, "on")
	if !on && !strings.EqualFold(s, "off") {
		return nil, errors.New("expected On or Off")
	}
	return &on, nil
}

// ext is how extensions are kept: lower case, with a dot.
func ext(s string) string { return "." + strings.ToLower(strings.TrimPrefix(s, ".")) }

func (p *htParser) directive(name string, args []string) error {
	s, d := p.cur, strings.ToLower(name)
	need := func(least, most int) error {
		if len(args) < least || most >= 0 && len(args) > most {
			return fmt.Errorf("%s has the wrong number of arguments", name)
		}
		return nil
	}
	byExt := func(m *map[string]string, value string) error {
		if err := need(2, -1); err != nil {
			return err
		}
		if *m == nil {
			*m = map[string]string{}
		}
		for _, e := range args[1:] {
			(*m)[ext(e)] = value
		}
		return nil
	}
	program := func(exts []string) {
		if s.programs == nil {
			s.programs = map[string]bool{}
		}
		for _, e := range exts {
			s.programs[ext(e)] = true
		}
	}

	switch d {
	case "rewriteengine", "rewritebase", "rewritecond", "rewriterule":
		if s != &p.h.section {
			return errors.New(name + " inside <Files> is not supported")
		}
		if err := need(1, 3); err != nil {
			return err
		}
		return p.rewriteDirective(d, args)

	case "redirect", "redirectpermanent", "redirecttemp", "redirectmatch":
		return p.redirectDirective(d, args)

	case "options":
		for i, a := range args {
			word := strings.ToLower(strings.TrimLeft(a, "+-"))
			off := strings.HasPrefix(a, "-") || word == "none"
			if i == 0 && word == strings.ToLower(a) { // without + or -, the list is complete
				s.indexes = new(bool)
			}
			switch word {
			case "indexes", "all", "none":
				on := !off
				s.indexes = &on
			case "multiviews", "execcgi", "includes", "includesnoexec":
				if !off {
					p.note("Options %s is not supported", word)
				}
			case "followsymlinks", "symlinksifownermatch":
			default:
				return errors.New("unknown option " + a)
			}
		}
		return need(1, -1)
	case "directoryindex":
		if len(args) == 1 && strings.EqualFold(args[0], "disabled") {
			args = nil
		}
		s.index = append([]string{}, args...)
		return nil
	case "indexignore":
		for _, a := range args {
			if _, err := path.Match(a, ""); err != nil {
				return err
			}
		}
		s.indexIgnore = append(s.indexIgnore, args...)
		return nil
	case "fallbackresource":
		if err := need(1, 1); err != nil {
			return err
		}
		to := args[0]
		if strings.EqualFold(to, "disabled") {
			to = ""
		} else if !strings.HasPrefix(to, "/") {
			return errors.New("the address of FallbackResource starts with /")
		}
		s.fallback = &to
		return nil

	case "errordocument":
		if err := need(2, -1); err != nil {
			return err
		}
		code, err := strconv.Atoi(args[0])
		if err != nil || code < 400 || code > 599 {
			return errors.New("ErrorDocument needs an error number such as 404")
		}
		if s.errorDocs == nil {
			s.errorDocs = map[int]string{}
		}
		s.errorDocs[code] = strings.Join(args[1:], " ")
		return nil

	case "addtype":
		if len(args) > 1 && strings.Contains(strings.ToLower(args[0]), "x-httpd-") {
			program(args[1:])
			return nil
		}
		return byExt(&s.types, first(args))
	case "addcharset":
		return byExt(&s.charsets, first(args))
	case "addencoding":
		return byExt(&s.encodings, first(args))
	case "addhandler":
		if err := need(2, -1); err != nil {
			return err
		}
		if h := strings.ToLower(args[0]); h != "default-handler" && h != "type-map" {
			program(args[1:])
		}
		return nil
	case "sethandler", "action":
		if len(args) > 0 && (strings.EqualFold(args[0], "none") || strings.EqualFold(args[0], "default-handler")) {
			return nil
		}
		return errors.New(name + " runs programs, which hi-host does not do")
	case "adddefaultcharset":
		if err := need(1, 1); err != nil {
			return err
		}
		c := args[0]
		if strings.EqualFold(c, "on") {
			c = "iso-8859-1"
		} else if strings.EqualFold(c, "off") {
			c = ""
		}
		s.defaultCharset = &c
		return nil
	case "forcetype":
		if err := need(1, 1); err != nil {
			return err
		}
		t := args[0]
		if strings.EqualFold(t, "none") {
			t = ""
		}
		s.forceType = &t
		return nil

	case "header":
		op := headerOp{}
		if len(args) > 0 && (strings.EqualFold(args[0], "always") || strings.EqualFold(args[0], "onsuccess")) {
			op.always = strings.EqualFold(args[0], "always")
			args = args[1:]
		}
		if err := need(2, 4); err != nil {
			return err
		}
		op.op, op.name = strings.ToLower(args[0]), strings.TrimSuffix(args[1], ":")
		switch op.op {
		case "unset":
			s.headers = append(s.headers, op)
			return need(2, 2)
		case "set", "append", "merge", "add", "setifempty":
			if err := need(3, 4); err != nil {
				return err
			}
			op.value = strings.ReplaceAll(args[2], "%%", "\x00")
			if len(args) == 4 || strings.Contains(op.value, "%") {
				p.note("Header %s with a condition or a %%variable is not supported", op.name)
				return nil
			}
			op.value = strings.ReplaceAll(op.value, "\x00", "%")
			s.headers = append(s.headers, op)
			return nil
		}
		p.note("Header %s is not supported", args[0])
		return nil

	case "expiresactive":
		if err := need(1, 1); err != nil {
			return err
		}
		on, err := onOff(args[0])
		s.expiresOn = on
		return err
	case "expiresdefault":
		e, err := parseExpiry(strings.Join(args, " "))
		s.expiresDefault = &e
		return err
	case "expiresbytype":
		if err := need(2, -1); err != nil {
			return err
		}
		e, err := parseExpiry(strings.Join(args[1:], " "))
		if s.expiresBy == nil {
			s.expiresBy = map[string]expiry{}
		}
		s.expiresBy[strings.ToLower(args[0])] = e
		return err

	case "authtype", "authname", "authuserfile", "require", "order", "allow", "deny", "satisfy":
		return p.accessDirective(d, args)
	}
	if harmless[d] {
		p.note("%s is not supported and was skipped", name)
		return nil
	}
	return fmt.Errorf("hi-host does not know %s", name)
}

func first(args []string) string {
	if len(args) == 0 {
		return ""
	}
	return args[0]
}

// parseExpiry reads "access plus 1 month 2 days", A3600 and M3600.
func parseExpiry(s string) (expiry, error) {
	bad := fmt.Errorf("the time %q is not understood", s)
	if len(s) > 1 && (s[0] == 'A' || s[0] == 'M') {
		if n, err := strconv.ParseInt(s[1:], 10, 32); err == nil {
			return expiry{s[0] == 'M', time.Duration(n) * time.Second}, nil
		}
	}
	f := strings.Fields(strings.ToLower(s))
	if len(f) == 0 {
		return expiry{}, bad
	}
	var e expiry
	switch f[0] {
	case "modification":
		e.modified = true
	case "access", "now":
	default:
		return e, bad
	}
	f = f[1:]
	if len(f) > 0 && f[0] == "plus" {
		f = f[1:]
	}
	if len(f)%2 != 0 {
		return e, bad
	}
	const day = 24 * time.Hour
	units := map[string]time.Duration{"second": time.Second, "sec": time.Second, "minute": time.Minute, "min": time.Minute,
		"hour": time.Hour, "day": day, "week": 7 * day, "month": 30 * day, "year": 365 * day}
	for ; len(f) > 0; f = f[2:] {
		n, err := strconv.ParseInt(f[0], 10, 32)
		u, ok := units[strings.TrimSuffix(f[1], "s")]
		if err != nil || !ok || n > 100000 {
			return e, bad
		}
		e.after += time.Duration(n) * u
	}
	return e, nil
}

func (p *htParser) redirectDirective(d string, args []string) error {
	r := redirect{status: http.StatusFound}
	if d == "redirectpermanent" {
		r.status = http.StatusMovedPermanently
	}
	if (d == "redirect" || d == "redirectmatch") && len(args) > 1 {
		names := map[string]int{"permanent": 301, "temp": 302, "seeother": 303, "gone": 410}
		n, ok := names[strings.ToLower(args[0])]
		if !ok {
			var err error
			if n, err = strconv.Atoi(args[0]); err == nil && (n < 300 || n > 599) {
				return errors.New("a redirect needs a status from 300 to 599")
			}
		}
		if n != 0 {
			r.status, args = n, args[1:]
		}
	}
	want := 2
	if r.status >= 400 {
		want = 1
	}
	if len(args) != want {
		return errors.New("a redirect needs a path and a new address")
	}
	if want == 2 {
		r.to = args[1]
	}
	if d == "redirectmatch" {
		var err error
		if r.re, err = compile(args[0], false); err != nil {
			return err
		}
	} else if r.prefix = args[0]; !strings.HasPrefix(r.prefix, "/") {
		return errors.New("the path of a redirect starts with /")
	}
	p.cur.redirects = append(p.cur.redirects, r)
	return nil
}

// target returns where the redirect sends a path, if it applies.
func (r redirect) target(p, query string) (string, bool, error) {
	var to string
	if r.re != nil {
		m, err := r.re.FindStringMatch(p)
		if m == nil || err != nil {
			return "", false, err
		}
		g := groups(m)
		for i := range g {
			g[i] = escapePath(g[i])
		}
		to = expandGroups(r.to, '$', g)
	} else {
		rest, ok := strings.CutPrefix(p, r.prefix)
		if !ok || rest != "" && rest[0] != '/' && !strings.HasSuffix(r.prefix, "/") {
			return "", false, nil
		}
		to = r.to + escapePath(rest)
	}
	if query != "" && !strings.Contains(to, "?") {
		to += "?" + query
	}
	return to, true, nil
}

// cached is a .htaccess file that was read before.
type cached struct {
	changed time.Time
	size    int64
	h       *htaccess
	err     error
}

// htaccessIn returns the file of one folder, or nil if it has none.
func (s *site) htaccessIn(root *os.Root, dir string, post bool) (*htaccess, error) {
	name := filepath.Join(dir, htaccessName)
	st, err := root.Stat(name)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	fail := func(err error) (*htaccess, error) {
		return nil, fmt.Errorf("%s: %w", quote(filepath.Join(s.dir, name)), err)
	}
	if err != nil {
		return fail(err)
	}
	if !st.Mode().IsRegular() || st.Size() > 1<<20 {
		return fail(errors.New("this is not an ordinary small file"))
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	key := dir
	if post {
		key += "\x00POST"
	}
	c, ok := s.cache[key]
	if !ok || !c.changed.Equal(st.ModTime()) || c.size != st.Size() {
		f, err := root.Open(name)
		if err != nil {
			return fail(err)
		}
		b, err := io.ReadAll(io.LimitReader(f, 1<<20))
		f.Close()
		if err != nil {
			return fail(err)
		}
		c = cached{changed: st.ModTime(), size: st.Size()}
		c.h, c.err = parseHtaccess(string(b), post)
		s.cache[key] = c
		if c.err == nil && !post {
			for _, n := range c.h.notes {
				s.log.add(fmt.Sprintf(":%d note: %s: %s", s.port, quote(filepath.Join(s.dir, name)), n))
			}
		}
	}
	if c.err != nil {
		return fail(c.err)
	}
	return c.h, nil
}

// settings is what all .htaccess files say about one address.
type settings struct {
	section
	files      []fileSection
	rewrite    *rewrite
	rewriteDir string // address of the folder of rewrite, with a slash at the end
}

// forFile adds what the <Files> parts say about a name.
func (c *settings) forFile(name string) *section {
	s := c.section
	for i := range c.files {
		if name != "" && c.files[i].match(name) {
			s.apply(&c.files[i].section)
		}
	}
	return &s
}

// settingsFor reads the .htaccess files from the top folder down to the one of p.
func (s *site) settingsFor(root *os.Root, p string, post bool) (*settings, error) {
	c := &settings{}
	parts := strings.Split(strings.Trim(path.Dir(p+"x"), "/"), "/")
	if parts[0] == "" {
		parts = nil
	}
	dir := "."
	for i := 0; ; i++ {
		h, err := s.htaccessIn(root, dir, post)
		if err != nil {
			return c, err
		}
		if h != nil {
			c.section.apply(&h.section)
			c.files = append(c.files, h.files...)
			if h.rewrite != nil { // as in Apache, the nearest one alone counts
				c.rewrite = h.rewrite
				c.rewriteDir = "/" + strings.Join(parts[:i], "/")
				if i > 0 {
					c.rewriteDir += "/"
				}
			}
		}
		if i == len(parts) || badName(parts[i]) {
			return c, nil
		}
		dir = filepath.Join(dir, parts[i])
		if st, err := root.Stat(dir); err != nil || !st.IsDir() {
			return c, nil // nothing below can be served either
		}
	}
}
