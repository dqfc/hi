package server

import (
	"bytes"
	"cmp"
	"context"
	"database/sql"
	"errors"
	"fmt"
	"html/template"
	"io"
	"log"
	"math/rand/v2"
	"net/http"
	"net/url"
	"slices"
	"strings"
	"sync"
	"time"
	"unicode"
	"unicode/utf8"

	"golang.org/x/net/html"
	"golang.org/x/net/html/charset"

	"hi/internal/proto"
)

// Index is the search index. It has its own database file, which can be deleted
// at any time: the crawler fills it again.
type Index struct {
	db  *sql.DB
	max int64
}

const indexSchema = `
CREATE TABLE IF NOT EXISTS sites(
  host TEXT PRIMARY KEY, owner INTEGER NOT NULL, tried INTEGER NOT NULL, ok INTEGER NOT NULL, seen INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS docs(
  id INTEGER PRIMARY KEY, host TEXT NOT NULL, path TEXT NOT NULL, title TEXT NOT NULL, body TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS docs_host ON docs(host);
CREATE VIRTUAL TABLE IF NOT EXISTS fts USING fts5(host, title, body, content='docs', content_rowid='id', tokenize='unicode61 remove_diacritics 2');
CREATE TRIGGER IF NOT EXISTS docs_in AFTER INSERT ON docs BEGIN
  INSERT INTO fts(rowid,host,title,body) VALUES(new.id,new.host,new.title,new.body); END;
CREATE TRIGGER IF NOT EXISTS docs_out AFTER DELETE ON docs BEGIN
  INSERT INTO fts(fts,rowid,host,title,body) VALUES('delete',old.id,old.host,old.title,old.body); END;
`

func OpenIndex(path string, max int64) (*Index, error) {
	db, err := sql.Open("sqlite", "file:"+path+"?_pragma=auto_vacuum(INCREMENTAL)&_pragma=journal_mode(WAL)"+
		"&_pragma=synchronous(NORMAL)&_pragma=journal_size_limit(1048576)&_pragma=temp_store(MEMORY)&_pragma=busy_timeout(5000)")
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(1)
	if _, err := db.Exec(indexSchema); err != nil {
		db.Close()
		return nil, err
	}
	return &Index{db, max}, nil
}

type doc struct{ path, title, body string }

// Limits that keep the crawler light for small home servers and small disks.
const (
	crawlPages  = 50        // per site
	crawlBytes  = 512 << 10 // per page
	crawlText   = 8 << 10   // text kept per page
	crawlPause  = 500 * time.Millisecond
	crawlTime   = 3 * time.Minute // per site
	crawlAgent  = "hi-search"
	recrawl     = 6 * time.Hour
	recrawlHi   = 30 * time.Minute // the forum
	retryFailed = 10 * time.Minute
)

type site struct {
	owner, tried, seen int64
	ok                 bool
}

func (ix *Index) sites() (map[string]site, error) {
	rows, err := ix.db.Query(`SELECT host,owner,tried,ok,seen FROM sites`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := map[string]site{}
	for rows.Next() {
		var h string
		var s site
		if err := rows.Scan(&h, &s.owner, &s.tried, &s.ok, &s.seen); err != nil {
			return nil, err
		}
		out[h] = s
	}
	return out, rows.Err()
}

// save replaces what is known about a site. With no docs it only notes a failed
// visit and keeps the old pages, unless the domain has changed hands.
func (ix *Index) save(host string, owner int64, docs []doc) error {
	tx, err := ix.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	var old int64 = -1
	if err := tx.QueryRow(`SELECT owner FROM sites WHERE host=?`, host).Scan(&old); err != nil && !errors.Is(err, sql.ErrNoRows) {
		return err
	}
	ok := len(docs) > 0
	if ok || old != owner {
		if _, err := tx.Exec(`DELETE FROM docs WHERE host=?`, host); err != nil {
			return err
		}
		if _, err := tx.Exec(`DELETE FROM sites WHERE host=?`, host); err != nil {
			return err
		}
		if !ok {
			docs = []doc{{path: "/", title: host}} // findable by name at least
		}
		var used int64
		if err := tx.QueryRow(`SELECT (page_count-freelist_count)*page_size FROM pragma_page_count, pragma_freelist_count, pragma_page_size`).Scan(&used); err != nil {
			return err
		}
		if used > ix.max {
			docs = []doc{{path: "/", title: docs[0].title}} // full: names and titles only
		}
		for _, d := range docs {
			if _, err := tx.Exec(`INSERT INTO docs(host,path,title,body) VALUES(?,?,?,?)`, host, d.path, d.title, d.body); err != nil {
				return err
			}
		}
	}
	t := now()
	if _, err := tx.Exec(`INSERT INTO sites VALUES(?1,?2,?3,?4,CASE WHEN ?4 THEN ?3 ELSE 0 END)
		ON CONFLICT(host) DO UPDATE SET tried=?3, ok=?4, seen=CASE WHEN ?4 THEN ?3 ELSE seen END`, host, owner, t, ok); err != nil {
		return err
	}
	return tx.Commit()
}

// reindex makes the crawler visit a site, or every site if host is "", on its next
// round. Sites that are offline are visited when they come back. The old pages
// stay until then. It returns how many sites are affected.
func (ix *Index) reindex(host string) (int64, error) {
	res, err := ix.db.Exec(`UPDATE sites SET tried=0 WHERE ?1='' OR host=?1`, host)
	if err != nil {
		return 0, err
	}
	return res.RowsAffected()
}

func (ix *Index) drop(host string) {
	ix.db.Exec(`DELETE FROM docs WHERE host=?`, host)
	ix.db.Exec(`DELETE FROM sites WHERE host=?`, host)
}

// ---- crawler ----

// active maps every domain that may be shown to its owner. The built-in sites
// belong to owner 0. pages are the domains with a homepage on this server.
func (s *Server) active() (owners map[string]int64, pages map[string]bool, err error) {
	ds, err := s.st.Domains(`WHERE suspended=0 AND banned=0`)
	if err != nil {
		return nil, nil, err
	}
	m, pages := map[string]int64{}, map[string]bool{}
	for _, d := range ds {
		m[d.Name] = d.OwnerID
		if d.Page {
			pages[d.Name] = true
		}
	}
	for h := range builtin {
		m[h] = 0
	}
	return m, pages, nil
}

func (s *Server) crawl() {
	for _, d := range []struct{ host, title, body string }{
		{"whois.hi", "whois.hi - Who owns a domain?", "Look up the owner of any domain on the hi network."},
		{"accounts.hi", "accounts.hi - Your hi account", "Register, log in, claim domains and link proxy apps."},
		{"img.hi", "img.hi - Image hosting", "Upload pictures and show them on the forum and on your homepage."},
		{"search.hi", "search.hi - Search the hi network", "Find websites on the hi network."},
	} {
		if err := s.ix.save(d.host, 0, []doc{{"/", d.title, d.body}}); err != nil {
			log.Printf("search index: %v", err)
		}
	}
	slots := make(chan struct{}, 4)
	var mu sync.Mutex
	busy := map[string]bool{}
	for ; ; time.Sleep(10 * time.Second) {
		want, pages, err := s.active()
		if err != nil {
			log.Printf("crawler: %v", err)
			continue
		}
		known, err := s.ix.sites()
		if err != nil {
			log.Printf("crawler: %v", err)
			continue
		}
		for h := range known {
			if _, ok := want[h]; !ok {
				s.ix.drop(h)
			}
		}
		s.ix.db.Exec(`PRAGMA incremental_vacuum`)
		for h, owner := range want {
			if builtin[h] && h != "forum.hi" && h != videoSite {
				continue
			}
			k, seen := known[h]
			fresh := !seen || k.owner != owner
			if owner != 0 && !pages[h] && s.reg.find(h, owner) == nil {
				if fresh {
					s.ix.save(h, owner, nil)
				}
				continue
			}
			wait := recrawl
			if h == "forum.hi" || h == videoSite {
				wait = recrawlHi
			} else if !k.ok {
				wait = retryFailed
			}
			// A site that has come online for the first time is visited at once.
			if !fresh && k.seen+k.tried != 0 && time.Since(time.Unix(k.tried, 0)) < wait && !(k.seen == 0 && s.justUp(h, owner, k.tried)) {
				continue
			}
			mu.Lock()
			skip := busy[h]
			busy[h] = true
			mu.Unlock()
			if skip {
				continue
			}
			go func() {
				slots <- struct{}{}
				defer func() {
					<-slots
					mu.Lock()
					delete(busy, h)
					mu.Unlock()
				}()
				if err := s.ix.save(h, owner, s.visit(h)); err != nil {
					log.Printf("crawler: %s: %v", h, err)
				}
			}()
		}
	}
}

// justUp reports whether the tunnel serving a site connected after time t.
func (s *Server) justUp(host string, owner, t int64) bool {
	x := s.reg.find(host, owner)
	return x != nil && x.since > t
}

// memResponse collects what a built-in site answers.
type memResponse struct {
	h    http.Header
	code int
	b    bytes.Buffer
}

func (m *memResponse) Header() http.Header { return m.h }
func (m *memResponse) WriteHeader(c int)   { m.code = c }
func (m *memResponse) Write(p []byte) (int, error) {
	return m.b.Write(p)
}

// siteTransport reaches built-in sites directly and all others by tunnel. It can
// reach nothing else, so a crawled page cannot point the crawler elsewhere.
type siteTransport struct {
	s *Server
	t *http.Transport
}

func (t siteTransport) RoundTrip(r *http.Request) (*http.Response, error) {
	in := r.Clone(r.Context())
	in.Host = r.URL.Host
	in.Body = http.NoBody
	m := &memResponse{h: http.Header{}, code: 200}
	if h := t.s.sites[r.URL.Host]; h != nil {
		h.ServeHTTP(m, in)
	} else if !t.s.homepage(m, in, r.URL.Host) {
		return t.t.RoundTrip(r)
	}
	return &http.Response{StatusCode: m.code, Header: m.h, Body: io.NopCloser(&m.b), Request: r, Proto: "HTTP/1.1", ProtoMajor: 1, ProtoMinor: 1}, nil
}

// visit fetches a site breadth first from its front page. It returns nil if the
// site does not answer.
func (s *Server) visit(host string) []doc {
	ctx, cancel := context.WithTimeout(context.Background(), crawlTime)
	defer cancel()
	c := &http.Client{
		Timeout: 20 * time.Second,
		Transport: siteTransport{s, &http.Transport{DialContext: s.dialSite, DisableKeepAlives: true,
			MaxResponseHeaderBytes: 64 << 10}},
		CheckRedirect: func(r *http.Request, via []*http.Request) error {
			if r.URL.Host != host || len(via) > 4 {
				return http.ErrUseLastResponse
			}
			return nil
		},
	}
	get := func(path string) (*http.Response, []byte, error) {
		r, err := http.NewRequestWithContext(ctx, "GET", "http://"+host+path, nil)
		if err != nil {
			return nil, nil, err
		}
		r.Header.Set("User-Agent", crawlAgent+"/1.0 (+hi://search.hi/about)")
		res, err := c.Do(r)
		if err != nil {
			return nil, nil, err
		}
		defer res.Body.Close()
		b, err := io.ReadAll(io.LimitReader(res.Body, crawlBytes))
		return res, b, err
	}
	rules := robots{}
	res, b, err := get("/robots.txt")
	if err != nil {
		return nil
	}
	if res.StatusCode == 200 && !strings.Contains(res.Header.Get("Content-Type"), "html") {
		rules = parseRobots(string(b))
	}
	if host == "forum.hi" {
		rules = robots{{"/login", false}, {"/linked", false}, {"/admin", false}, {"/messages", false}}
	} else if host == videoSite {
		rules = robots{{"/login", false}, {"/linked", false}, {"/upload", false}, {"/mine", false}, {"/test", false}}
	}
	front := doc{path: "/", title: host}
	if !rules.allow("/") {
		return []doc{front} // listed by name only, as on whois.hi
	}
	var docs []doc
	queue, queued := []string{"/"}, map[string]bool{"/": true}
	for n := 0; len(queue) > 0 && n < crawlPages && ctx.Err() == nil; n++ {
		path := queue[0]
		queue = queue[1:]
		if n > 0 {
			time.Sleep(crawlPause)
		}
		res, b, err := get(path)
		if err != nil {
			if path == "/" {
				return nil
			}
			continue
		}
		if path == "/" {
			if res.StatusCode >= 502 && res.StatusCode <= 504 {
				return nil // the proxy app is up but the program behind it is not
			}
			docs = append(docs, front)
		}
		if res.StatusCode != 200 {
			continue
		}
		base := res.Request.URL
		if base.Host != host {
			continue
		}
		ct := res.Header.Get("Content-Type")
		if ct == "" {
			ct = http.DetectContentType(b)
		}
		var d doc
		var links []string
		switch {
		case strings.HasPrefix(ct, "text/html"), strings.HasPrefix(ct, "application/xhtml"):
			var index bool
			d, links, index = readPage(b, ct, base)
			if !index {
				d = doc{}
			}
		case strings.HasPrefix(ct, "text/plain"):
			d.body = clip(strings.ToValidUTF8(string(b), " "), crawlText)
		}
		if d.title == "" && d.body != "" {
			d.title = host
			if path != "/" {
				d.title += path
			}
		}
		if d.title != "" {
			d.path = path
			if path == "/" {
				docs[0] = d
			} else {
				docs = append(docs, d)
			}
		}
		for _, l := range links {
			if len(queued) < crawlPages*4 && !queued[l] && rules.allow(l) {
				queued[l] = true
				queue = append(queue, l)
			}
		}
	}
	return docs
}

// clip squeezes white space and cuts at a rune boundary.
func clip(s string, max int) string {
	s = strings.Join(strings.FieldsFunc(s, func(r rune) bool { return unicode.IsSpace(r) || unicode.IsControl(r) }), " ")
	if len(s) > max {
		for max > 0 && !utf8.RuneStart(s[max]) {
			max--
		}
		s = s[:max]
	}
	return s
}

// readPage extracts title, text and same-site links. index is false if the page
// asks not to be listed.
func readPage(b []byte, ct string, base *url.URL) (d doc, links []string, index bool) {
	index = true
	r, err := charset.NewReader(bytes.NewReader(b), ct)
	if err != nil {
		return d, nil, true
	}
	root, err := html.Parse(r)
	if err != nil {
		return d, nil, true
	}
	follow := true
	var text strings.Builder
	var about string
	attr := func(n *html.Node, k string) string {
		for _, a := range n.Attr {
			if a.Key == k {
				return a.Val
			}
		}
		return ""
	}
	var walk func(*html.Node, bool, int)
	walk = func(n *html.Node, show bool, depth int) {
		if depth > 400 {
			return
		}
		if n.Type == html.TextNode && show && text.Len() < crawlText*2 {
			text.WriteString(n.Data)
		}
		if n.Type == html.ElementNode {
			switch n.Data {
			case "script", "style", "noscript", "template", "marquee", "textarea", "select", "svg":
				return
			case "title":
				if d.title == "" && n.FirstChild != nil {
					d.title = clip(n.FirstChild.Data, 200)
				}
				return
			case "meta":
				switch strings.ToLower(attr(n, "name")) {
				case "description":
					about = clip(attr(n, "content"), 400)
				case "robots", crawlAgent:
					c := strings.ToLower(attr(n, "content"))
					if strings.Contains(c, "noindex") || strings.Contains(c, "none") {
						index = false
					}
					if strings.Contains(c, "nofollow") || strings.Contains(c, "none") {
						follow = false
					}
				}
			case "a", "area", "frame", "iframe":
				ref := attr(n, "href")
				if ref == "" {
					ref = attr(n, "src")
				}
				if u, err := base.Parse(strings.TrimSpace(ref)); ref != "" && err == nil && (u.Scheme == "http" || u.Scheme == "hi") &&
					proto.CleanHost(u.Host) == base.Host && len(u.RequestURI()) < 500 {
					links = append(links, u.RequestURI())
				}
			}
			for _, a := range n.Attr {
				if a.Key == "data-nosnippet" {
					show = false
				}
			}
			if show {
				text.WriteByte(' ')
			}
		}
		for c := n.FirstChild; c != nil; c = c.NextSibling {
			walk(c, show, depth+1)
		}
	}
	walk(root, true, 0)
	d.body = clip(about+" "+text.String(), crawlText)
	if !follow {
		links = nil
	}
	return d, links, index
}

// robots is the rule group of a robots.txt that applies to us.
type robots []struct {
	prefix string
	allow  bool
}

func parseRobots(s string) robots {
	var all, ours robots
	var forAll, forUs, inRules, named bool
	for _, line := range strings.Split(s, "\n") {
		line, _, _ = strings.Cut(line, "#")
		k, v, ok := strings.Cut(line, ":")
		if !ok {
			continue
		}
		k, v = strings.ToLower(strings.TrimSpace(k)), strings.TrimSpace(v)
		switch k {
		case "user-agent":
			if inRules {
				forAll, forUs, inRules = false, false, false
			}
			if v == "*" {
				forAll = true
			} else if strings.EqualFold(v, crawlAgent) {
				forUs, named = true, true
			}
		case "allow", "disallow":
			inRules = true
			if v == "" {
				continue
			}
			rule := robots{{strings.TrimSuffix(v, "*"), k == "allow"}}
			if forAll {
				all = append(all, rule...)
			}
			if forUs {
				ours = append(ours, rule...)
			}
		}
	}
	if named {
		return ours
	}
	return all
}

// allow applies the longest matching rule.
func (r robots) allow(path string) bool {
	best, ok := -1, true
	for _, x := range r {
		if strings.HasPrefix(path, x.prefix) && (len(x.prefix) > best || len(x.prefix) == best && x.allow) {
			best, ok = len(x.prefix), x.allow
		}
	}
	return ok
}

// ---- search.hi ----

type Result struct {
	Host, Path, Title string
	Snippet           template.HTML
	State             string // online, offline or notanswering
	Seen              int64
	More              bool // further pages of this site matched
}

// ftsQuery turns what someone typed into a safe full-text query. "site:name.hi"
// restricts the search to one site.
func ftsQuery(q string) (match, site string) {
	var out []string
	for _, w := range strings.Fields(q) {
		if h, ok := strings.CutPrefix(strings.ToLower(w), "site:"); ok {
			site = proto.CleanHost(strings.TrimSuffix(strings.TrimPrefix(h, "hi://"), "/"))
			continue
		}
		w = strings.TrimPrefix(w, "hi://")
		if strings.IndexFunc(w, func(r rune) bool { return unicode.IsLetter(r) || unicode.IsNumber(r) }) < 0 {
			continue
		}
		if len(out) < 12 {
			out = append(out, `"`+strings.ReplaceAll(w, `"`, "")+`"*`)
		}
	}
	return strings.Join(out, " "), site
}

const (
	resultsPerPage = 10
	indexPerPage   = 50
)

// search finds pages; without a query it returns the whole index from A to Z.
func (s *Server) search(q string) ([]Result, error) {
	match, only := ftsQuery(q)
	if match == "" && only == "" && q != "" {
		return nil, nil
	}
	active, pages, err := s.active()
	if err != nil {
		return nil, err
	}
	known, err := s.ix.sites()
	if err != nil {
		return nil, err
	}
	var rows *sql.Rows
	if q == "" {
		rows, err = s.ix.db.Query(`SELECT host,path,title,'' FROM docs`)
	} else if match == "" {
		rows, err = s.ix.db.Query(`SELECT host,path,title,substr(body,1,170) FROM docs WHERE host=? ORDER BY id LIMIT 200`, only)
	} else {
		// A match in the address counts most, then the title, then the text; front
		// pages come before deeper ones.
		rows, err = s.ix.db.Query(`SELECT docs.host,docs.path,docs.title,snippet(fts,2,char(2),char(3),' ... ',28)
			FROM fts JOIN docs ON docs.id=fts.rowid WHERE fts MATCH ?1 AND (?2='' OR docs.host=?2)
			ORDER BY bm25(fts,12,6,1)-(docs.path='/')*1.5 LIMIT 300`, match, only)
	}
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Result
	count := map[string]int{}
	last := map[string]int{}
	for rows.Next() {
		var r Result
		var snip string
		if err := rows.Scan(&r.Host, &r.Path, &r.Title, &snip); err != nil {
			return nil, err
		}
		owner, ok := active[r.Host]
		k := known[r.Host]
		if !ok || k.owner != owner {
			continue // suspended, released or handed over since the last visit
		}
		count[r.Host]++
		if q != "" && only == "" && count[r.Host] > 2 {
			out[last[r.Host]].More = true
			continue
		}
		switch {
		case owner == 0:
			r.State = "online"
		case !pages[r.Host] && s.reg.find(r.Host, owner) == nil:
			r.State = "offline"
		case !k.ok:
			r.State = "notanswering"
		default:
			r.State = "online"
		}
		r.Seen = k.seen
		e := template.HTMLEscapeString(snip)
		r.Snippet = template.HTML(strings.NewReplacer("\x02", "<b>", "\x03", "</b>").Replace(e))
		last[r.Host] = len(out)
		out = append(out, r)
	}
	if q == "" {
		slices.SortFunc(out, func(a, b Result) int {
			return cmp.Or(cmp.Compare(a.Letter(), b.Letter()), cmp.Compare(strings.ToLower(a.Title), strings.ToLower(b.Title)),
				cmp.Compare(a.Host, b.Host), cmp.Compare(a.Path, b.Path))
		})
	}
	return out, rows.Err()
}

// Letter is the heading under which the page stands in the index: # for titles
// that start with something else, which come first.
func (r Result) Letter() string {
	c, _ := utf8.DecodeRuneInString(r.Title)
	if !unicode.IsLetter(c) {
		return "#"
	}
	return string(unicode.ToUpper(c))
}

// indexPage shows every page in the index in alphabetical order.
func (s *Server) indexPage(w http.ResponseWriter, r *http.Request) error {
	all, err := s.search("")
	if err != nil {
		return err
	}
	cur, prev, after := pager(r, int64(len(all)), indexPerPage)
	type letter struct {
		Name string
		Page int
	}
	var letters []letter
	for i, x := range all {
		if l := x.Letter(); len(letters) == 0 || letters[len(letters)-1].Name != l {
			letters = append(letters, letter{l, i/indexPerPage + 1})
		}
	}
	type entry struct {
		Result
		First bool // of its letter, or of the page
	}
	var list []entry
	for i := (int(cur) - 1) * indexPerPage; i < min(int(cur)*indexPerPage, len(all)); i++ {
		list = append(list, entry{all[i], len(list) == 0 || all[i].Letter() != all[i-1].Letter()})
	}
	s.render(w, r, 200, "searchindex", page{Title: "All pages", D: map[string]any{"List": list, "Letters": letters,
		"Total": len(all), "Prev": prev, "Next": after}})
	return nil
}

// randomPage picks any page that can be opened right now.
func (s *Server) randomPage() (string, error) {
	all, err := s.search("")
	if err != nil {
		return "", err
	}
	all = slices.DeleteFunc(all, func(r Result) bool { return r.State != "online" || r.Host == "search.hi" })
	if len(all) == 0 {
		return "hi://forum.hi/", nil
	}
	r := all[rand.IntN(len(all))]
	return "hi://" + r.Host + r.Path, nil
}

func (s *Server) searchRoutes() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("/", s.notFound)
	m.HandleFunc("GET /{$}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		var pages, sites int64
		if err := s.ix.db.QueryRow(`SELECT (SELECT count(*) FROM docs),(SELECT count(*) FROM sites)`).Scan(&pages, &sites); err != nil {
			return err
		}
		s.render(w, r, 200, "searchhome", page{Title: "Search", D: map[string]int64{"Pages": pages, "Sites": sites}})
		return nil
	}))
	m.HandleFunc("GET /about", func(w http.ResponseWriter, r *http.Request) {
		s.render(w, r, 200, "searchabout", page{Title: "About search.hi"})
	})
	m.HandleFunc("GET /search", s.get(func(w http.ResponseWriter, r *http.Request) error {
		q := clip(strings.ToValidUTF8(r.FormValue("q"), ""), 200)
		if !s.lim.allow("search "+ip(r), 60, time.Minute) {
			return errSlow
		}
		if q == "" {
			if r.FormValue("lucky") == "" {
				return s.indexPage(w, r)
			}
			to, err := s.randomPage()
			if err != nil {
				return err
			}
			w.Header().Set("Cache-Control", "no-store") // another one next time
			redirect(w, to)
			return nil
		}
		start := time.Now()
		all, err := s.search(q)
		if err != nil {
			return err
		}
		if r.FormValue("lucky") != "" {
			for _, x := range all {
				if x.State == "online" {
					redirect(w, "hi://"+x.Host+x.Path)
					return nil
				}
			}
		}
		total := int64(len(all))
		cur, prev, after := pager(r, total, resultsPerPage)
		from := (cur - 1) * resultsPerPage
		to := min(from+resultsPerPage, total)
		var nums []int64
		for i := int64(1); i <= (total+resultsPerPage-1)/resultsPerPage; i++ {
			nums = append(nums, i)
		}
		s.render(w, r, 200, "results", page{Title: q, D: map[string]any{"Q": q, "Results": all[from:to], "Total": total,
			"From": from + 1, "To": to, "Time": fmt.Sprintf("%.2f", max(time.Since(start).Seconds(), 0.01)),
			"Cur": cur, "Prev": prev, "Next": after, "Pages": nums}})
		return nil
	}))
	return m
}
