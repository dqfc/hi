package server

import (
	"bytes"
	"database/sql"
	"errors"
	"html/template"
	"net/http"
	"regexp"
	"strings"
	"time"

	"github.com/yuin/goldmark"
	"github.com/yuin/goldmark/ast"
	"github.com/yuin/goldmark/extension"
	"github.com/yuin/goldmark/renderer/html"
	"github.com/yuin/goldmark/text"

	"hi/internal/proto"
)

// Homepages: one page per domain, written in Markdown on accounts.hi and served
// by the central server whenever no proxy app serves the domain.

const maxHomepage = 20000 // characters

// HTML in the Markdown is left out and javascript: links are blanked, which is
// goldmark's default. Line breaks are kept, as on the forum.
var markdown = goldmark.New(
	goldmark.WithExtensions(extension.Table, extension.Strikethrough, extension.NewLinkify(
		extension.WithLinkifyAllowedProtocols([]string{"hi:", "http:", "https:"}),
		extension.WithLinkifyURLRegexp(regexp.MustCompile(`^(?:hi|https?)://[-a-zA-Z0-9@:%._+~#=]{1,256}\.[a-z][a-z0-9]*(?::\d+)?(?:[/#?][-a-zA-Z0-9@:%_+.~#$!?&/=();,]*)?`)))),
	goldmark.WithRendererOptions(html.WithHardWraps()))

// renderMarkdown returns the page and its first heading, which serves as title.
func renderMarkdown(src string) (template.HTML, string, error) {
	b := []byte(src)
	doc := markdown.Parser().Parse(text.NewReader(b))
	embedHosted(doc, b)
	var title strings.Builder
	ast.Walk(doc, func(n ast.Node, in bool) (ast.WalkStatus, error) {
		if h, ok := n.(*ast.Heading); ok && in {
			ast.Walk(h, func(n ast.Node, in bool) (ast.WalkStatus, error) {
				if t, ok := n.(*ast.Text); ok && in {
					title.Write(t.Segment.Value(b))
				}
				return ast.WalkContinue, nil
			})
			if title.Len() > 0 {
				return ast.WalkStop, nil
			}
		}
		return ast.WalkContinue, nil
	})
	var out bytes.Buffer
	if err := markdown.Renderer().Render(&out, b, doc); err != nil {
		return "", "", err
	}
	return template.HTML(out.String()), clip(title.String(), 200), nil
}

// embedHosted shows bare img.hi and hosehbo.hi addresses as pictures and videos, and lets the address of a
// picture's page stand for the picture.
func embedHosted(doc ast.Node, src []byte) {
	var links []*ast.AutoLink
	ast.Walk(doc, func(n ast.Node, in bool) (ast.WalkStatus, error) {
		switch n := n.(type) {
		case *ast.AutoLink:
			if in {
				links = append(links, n)
			}
		case *ast.Image:
			if at, _, ok := hostedImage(string(n.Destination)); ok {
				n.Destination = []byte(at)
			}
		}
		return ast.WalkContinue, nil
	})
	for _, l := range links {
		if at, about, ok := hostedImage(string(l.URL(src))); ok {
			a, pic := ast.NewLink(), ast.NewLink()
			a.Destination, pic.Destination = []byte(about), []byte(at)
			im := ast.NewImage(pic)
			im.AppendChild(im, ast.NewString([]byte("[picture]")))
			a.AppendChild(a, im)
			l.Parent().ReplaceChild(l.Parent(), l, a)
		} else if v, ok := hostedVideo(string(l.URL(src))); ok {
			html := ast.NewString([]byte(v))
			html.SetCode(true) // written as it is
			l.Parent().ReplaceChild(l.Parent(), l, html)
		}
	}
}

// Homepage returns the Markdown of a domain's page. A page belongs to whoever
// wrote it, so it vanishes when the domain is handed to someone else.
func (s *Store) Homepage(domain string, owner int64) (src string, ok bool, err error) {
	err = s.db.QueryRow(`SELECT source FROM homepages WHERE domain=? AND owner_id=?`, domain, owner).Scan(&src)
	if errors.Is(err, sql.ErrNoRows) {
		return "", false, nil
	}
	return src, err == nil, err
}

func (s *Store) SaveHomepage(domain string, owner int64, src string) error {
	if err := s.room(); err != nil {
		return err
	}
	_, err := s.db.Exec(`INSERT INTO homepages VALUES(?1,?2,?3,?4)
		ON CONFLICT(domain) DO UPDATE SET owner_id=?2, source=?3, updated=?4`, domain, owner, src, now())
	return err
}

// homepage serves a domain's page and reports whether there is one to serve.
func (s *Server) homepage(w http.ResponseWriter, r *http.Request, host string) bool {
	owner, err := s.st.Route(host)
	if err != nil || owner == 0 || s.reg.find(host, owner) != nil {
		return false
	}
	src, ok, err := s.st.Homepage(host, owner)
	if err != nil || !ok {
		return false
	}
	switch {
	case r.URL.Path != "/" && r.URL.Path != "":
		s.message(w, 404, host, "Not found", "This site has only a homepage.")
	case r.Method != "GET" && r.Method != "HEAD":
		w.Header().Set("Allow", "GET, HEAD")
		s.message(w, 405, host, "Not possible", "This page can only be read.")
	default:
		body, title, err := renderMarkdown(src)
		if err != nil {
			s.fail(w, r, err)
			return true
		}
		if title == "" {
			title = host
		}
		secure(w)
		w.Header().Set("Content-Security-Policy", withImages(anyCSP))
		if err := s.tmpl.ExecuteTemplate(w, "homepage", page{Site: host, Title: title, D: body}); err != nil {
			return true // the visitor left
		}
	}
	return true
}

func (s *Server) homepageRoutes(m *http.ServeMux) {
	// mine returns the domain named in the form if u may edit its page.
	mine := func(r *http.Request, u *User) (string, error) {
		name, err := proto.ParseDomain(r.FormValue("domain"))
		if err != nil {
			return "", errUser("Not a valid domain: " + err.Error() + ".")
		}
		d, err := s.st.Domain(name)
		if err != nil {
			return "", err
		}
		if d == nil || d.OwnerID != u.ID {
			return "", errUser("You do not own " + name + ".")
		}
		if d.Suspended {
			return "", errUser(name + " is suspended by the administrator.")
		}
		return name, nil
	}
	show := func(w http.ResponseWriter, r *http.Request, u *User, status int, name, src, notice, problem string, preview bool) error {
		_, saved, err := s.st.Homepage(name, u.ID)
		if err != nil {
			return err
		}
		d := map[string]any{"Name": name, "Source": src, "Saved": saved, "Max": maxHomepage, "App": s.reg.find(name, u.ID) != nil}
		if preview {
			body, _, err := renderMarkdown(src)
			if err != nil {
				return err
			}
			d["Preview"] = body
		}
		s.render(w, r, status, "edithome", page{Title: "Homepage of " + name, User: u, Notice: notice, Problem: problem, Images: anyCSP, D: d})
		return nil
	}
	m.HandleFunc("GET /homepage", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		name, err := mine(r, u)
		if err != nil {
			return err
		}
		src, ok, err := s.st.Homepage(name, u.ID)
		if err != nil {
			return err
		}
		if !ok {
			src = "# Welcome to " + name + "\n\nThis is my homepage. It is **under construction**.\n\n## My links\n\n- [The forum](hi://forum.hi/)\n- [Search](hi://search.hi/)\n"
		}
		return show(w, r, u, 200, name, src, "", "", false)
	})))
	m.HandleFunc("POST /homepage", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		name, err := mine(r, u)
		if err != nil {
			return err
		}
		if !s.lim.allow("homepage "+u.Username, 60, 5*time.Minute) {
			return errSlow
		}
		if r.PostFormValue("remove") != "" {
			if _, err := s.st.db.Exec(`DELETE FROM homepages WHERE domain=? AND owner_id=?`, name, u.ID); err != nil {
				return err
			}
			s.ix.drop(name) // found by name again after the crawler's next round
			return s.accountPage(w, r, u, "The homepage of "+name+" was deleted.", "")
		}
		// A text that cannot be saved is shown again, so that it is not lost.
		src, err := textField(r, "source", "page", maxHomepage)
		if err != nil {
			return show(w, r, u, 400, name, r.PostFormValue("source"), "", err.Error(), false)
		}
		if r.PostFormValue("preview") != "" {
			return show(w, r, u, 200, name, src, "This is a preview. It is not saved yet.", "", true)
		}
		if err := s.st.SaveHomepage(name, u.ID, src); err != nil {
			if e, ok := err.(errUser); ok {
				return show(w, r, u, 400, name, src, "", string(e), false)
			}
			return err
		}
		if _, err := s.ix.reindex(name); err != nil {
			return err
		}
		return show(w, r, u, 200, name, src, "Saved.", "", true)
	})))
}
