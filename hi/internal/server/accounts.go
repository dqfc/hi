package server

import (
	"fmt"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"

	"hi/internal/proto"
)

// next limits post-login redirects to local paths.
func next(r *http.Request) string {
	n := r.FormValue("next")
	if strings.HasPrefix(n, "/") && !strings.HasPrefix(n, "//") && !strings.ContainsAny(n, "\\\r\n") {
		return n
	}
	return "/"
}

// member requires a signed-in user and sends everyone else to the login page.
func (s *Server) member(f func(http.ResponseWriter, *http.Request, *User) error) func(http.ResponseWriter, *http.Request) error {
	return func(w http.ResponseWriter, r *http.Request) error {
		u := s.user(r)
		if u == nil {
			to := "/"
			if r.Method == "GET" {
				to = r.URL.RequestURI()
				if r.URL.IsAbs() {
					to = r.URL.EscapedPath() + "?" + r.URL.RawQuery
				}
			}
			redirect(w, "/login?next="+url.QueryEscape(to))
			return nil
		}
		return f(w, r, u)
	}
}

func (s *Server) admin(f func(http.ResponseWriter, *http.Request, *User) error) func(http.ResponseWriter, *http.Request) error {
	return s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		if !u.Admin() {
			s.message(w, 403, "accounts.hi", "Administrators only", "Your account cannot open this page.")
			return nil
		}
		return f(w, r, u)
	})
}

func (s *Server) accountRoutes() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("/", s.notFound)
	m.HandleFunc("GET /{$}", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		return s.accountPage(w, r, u, "", "")
	})))
	entry := func(w http.ResponseWriter, r *http.Request, name, problem string, status int) {
		s.render(w, r, status, name, page{Title: map[string]string{"login": "Sign in", "register": "Create an account"}[name],
			Problem: problem, D: map[string]string{"Next": next(r), "Username": r.FormValue("username")}})
	}
	for _, name := range []string{"login", "register"} {
		m.HandleFunc("GET /"+name, func(w http.ResponseWriter, r *http.Request) { entry(w, r, name, "", 200) })
	}
	m.HandleFunc("POST /login", s.form(func(w http.ResponseWriter, r *http.Request) error {
		name := strings.TrimSpace(r.FormValue("username"))
		if !s.lim.allow("login "+ip(r), 20, 10*time.Minute) || !s.lim.allow("login "+ip(r)+" "+strings.ToLower(name), 8, 10*time.Minute) {
			return errSlow
		}
		u, err := s.st.Login(name, r.FormValue("password"))
		if e, ok := err.(errUser); ok {
			entry(w, r, "login", string(e), 400)
			return nil
		} else if err != nil {
			return err
		}
		if err := s.signIn(w, r, u); err != nil {
			return err
		}
		redirect(w, next(r))
		return nil
	}))
	m.HandleFunc("POST /register", s.form(func(w http.ResponseWriter, r *http.Request) error {
		if !s.lim.allow("register "+ip(r), 10, time.Hour) {
			return errSlow
		}
		if r.FormValue("password") != r.FormValue("again") {
			entry(w, r, "register", "The two passwords do not match.", 400)
			return nil
		}
		u, err := s.st.Register(strings.TrimSpace(r.FormValue("username")), r.FormValue("password"))
		if e, ok := err.(errUser); ok {
			entry(w, r, "register", string(e), 400)
			return nil
		} else if err != nil {
			return err
		}
		if err := s.signIn(w, r, u); err != nil {
			return err
		}
		redirect(w, next(r))
		return nil
	}))
	m.HandleFunc("POST /logout", s.form(func(w http.ResponseWriter, r *http.Request) error {
		s.signOut(w, r)
		redirect(w, "/login")
		return nil
	}))
	m.HandleFunc("POST /password", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		if !s.lim.allow("password "+u.Username, 8, 10*time.Minute) {
			return errSlow
		}
		if _, err := s.st.Login(u.Username, r.FormValue("old")); err != nil {
			return errUser("Your current password is not right.")
		}
		if r.FormValue("password") != r.FormValue("again") {
			return errUser("The two new passwords do not match.")
		}
		if err := s.st.SetPassword(u.ID, r.FormValue("password")); err != nil {
			return err
		}
		if err := s.signIn(w, r, u); err != nil {
			return err
		}
		return s.accountPage(w, r, u, "Password changed. Other sessions were signed out.", "")
	})))

	// Linking a proxy app: the app shows a code and the owner types it here.
	m.HandleFunc("GET /link", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		s.render(w, r, 200, "link", page{Title: "Link a proxy app", User: u})
		return nil
	})))
	m.HandleFunc("POST /link", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		if !s.lim.allow("code "+u.Username, 10, 10*time.Minute) {
			return errSlow
		}
		code := strings.ToUpper(strings.ReplaceAll(strings.TrimSpace(r.FormValue("code")), " ", ""))
		if len(code) == 8 {
			code = code[:4] + "-" + code[4:]
		}
		s.mu.Lock()
		s.prune()
		l := s.links[code]
		var device string
		if l != nil && l.user == nil {
			device = l.device
			if r.FormValue("confirm") == "yes" {
				l.user = u
			}
		}
		s.mu.Unlock()
		if device == "" {
			s.render(w, r, 400, "link", page{Title: "Link a proxy app", User: u, Problem: "That code is wrong or has expired."})
			return nil
		}
		if r.FormValue("confirm") != "yes" {
			s.render(w, r, 200, "link", page{Title: "Link a proxy app", User: u, D: map[string]string{"Code": code, "Device": device}})
			return nil
		}
		return s.accountPage(w, r, u, "Linked. "+device+" will connect within a few seconds.", "")
	})))
	m.HandleFunc("POST /unlink", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		id, _ := strconv.ParseInt(r.FormValue("id"), 10, 64)
		if err := s.unlink(u.ID, id); err != nil {
			return err
		}
		return s.accountPage(w, r, u, "The app was unlinked.", "")
	})))
	m.HandleFunc("POST /claim", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		name, err := proto.ParseDomain(r.FormValue("domain"))
		if err != nil {
			return s.accountPage(w, r, u, "", "Not a valid domain: "+err.Error()+".")
		}
		if err := s.st.Claim(name, u); err != nil {
			if e, ok := err.(errUser); ok {
				return s.accountPage(w, r, u, "", string(e))
			}
			return err
		}
		return s.accountPage(w, r, u, name+" is yours. Create a homepage for it here, or add it to a port in your proxy app.", "")
	})))
	m.HandleFunc("POST /release", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		name := r.FormValue("domain")
		if err := s.st.Release(name, u.ID); err != nil {
			return err
		}
		return s.accountPage(w, r, u, name+" was released.", "")
	})))

	// Sign-in for forum.hi: hand over a short-lived, single-use code.
	m.HandleFunc("GET /authorize", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		site := linkedSite(r)
		s.render(w, r, 200, "authorize", page{Title: "Log in to " + site, User: u, D: map[string]string{"State": r.FormValue("state"), "Site": site}})
		return nil
	})))
	m.HandleFunc("POST /authorize", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		code, site := randomToken(), linkedSite(r)
		s.mu.Lock()
		s.prune()
		s.codes[hashToken(code)] = authCode{user: u.ID, site: site, state: r.FormValue("state"), expires: time.Now().Add(2 * time.Minute)}
		s.mu.Unlock()
		redirect(w, "hi://"+site+"/linked?code="+code+"&state="+url.QueryEscape(r.FormValue("state")))
		return nil
	})))
	s.signInRoutes(m)
	s.homepageRoutes(m)
	s.adminRoutes(m)
	return m
}

// linkedSite names the built-in site that asks to use the account.
func linkedSite(r *http.Request) string {
	if s := r.FormValue("site"); s == "img.hi" || s == videoSite {
		return s
	}
	return "forum.hi"
}

func (s *Server) accountPage(w http.ResponseWriter, r *http.Request, u *User, notice, problem string) error {
	ds, err := s.st.Domains(`WHERE owner_id=? ORDER BY name`, u.ID)
	if err != nil {
		return err
	}
	s.markOnline(ds)
	dev, err := s.st.Devices(u.ID)
	if err != nil {
		return err
	}
	for i := range dev {
		dev[i].Online = s.reg.deviceOnline(dev[i].ID)
	}
	status := 200
	if problem != "" {
		status = 400
	}
	s.render(w, r, status, "account", page{Title: "Your account", User: u, Notice: notice, Problem: problem,
		D: map[string]any{"Domains": ds, "Devices": dev, "Max": maxDomains}})
	return nil
}

func (s *Server) markOnline(ds []Domain) {
	for i := range ds {
		ds[i].Online = !ds[i].Suspended && (ds[i].Page || s.reg.find(ds[i].Name, ds[i].OwnerID) != nil)
	}
}

// ---- whois.hi ----

func (s *Server) whoisRoutes() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("/", s.get(func(w http.ResponseWriter, r *http.Request) error {
		q := strings.TrimSpace(r.FormValue("q"))
		if q == "" {
			q = strings.Trim(r.URL.Path, "/")
		}
		d := map[string]any{"Q": q}
		p := page{Title: "Who owns a domain?", D: d}
		status := 200
		if q == "" {
			recent, err := s.st.Domains(`ORDER BY domains.created DESC, name LIMIT 20`)
			if err != nil {
				return err
			}
			s.markOnline(recent)
			d["Recent"] = recent
		} else if name, err := proto.ParseDomain(q); err != nil {
			status, p.Problem = 400, "Not a valid domain: "+err.Error()+"."
		} else {
			p.Title, d["Q"], d["Name"] = name, name, name
			if builtin[name] {
				d["Builtin"] = true
			} else if x, err := s.st.Domain(name); err != nil {
				return err
			} else if x != nil {
				one := []Domain{*x}
				s.markOnline(one)
				d["Found"] = one[0]
			}
		}
		s.render(w, r, status, "whois", p)
		return nil
	}))
	return m
}

// ---- admin panel, on accounts.hi/admin ----

func (s *Server) adminRoutes(m *http.ServeMux) {
	show := func(w http.ResponseWriter, r *http.Request, u *User, notice string) error {
		q := strings.TrimSpace(r.FormValue("q"))
		like := "%" + strings.NewReplacer(`\`, `\\`, `%`, `\%`, `_`, `\_`).Replace(q) + "%"
		ds, err := s.st.Domains(`WHERE name LIKE ? ESCAPE '\' OR username LIKE ? ESCAPE '\' ORDER BY name LIMIT 200`, like, like)
		if err != nil {
			return err
		}
		s.markOnline(ds)
		users, err := s.st.Users(`WHERE username LIKE ? ESCAPE '\' ORDER BY role='user', username LIMIT 200`, like)
		if err != nil {
			return err
		}
		log, err := s.st.AuditLog()
		if err != nil {
			return err
		}
		s.render(w, r, 200, "admin", page{Title: "Admin panel", User: u, Notice: notice,
			D: map[string]any{"Q": q, "Domains": ds, "Users": users, "Log": log, "TLDs": proto.TLDs()}})
		return nil
	}
	m.HandleFunc("GET /admin", s.get(s.admin(func(w http.ResponseWriter, r *http.Request, u *User) error { return show(w, r, u, "") })))

	act := func(path string, f func(*http.Request, *User) (string, error)) {
		m.HandleFunc("POST /admin/"+path, s.form(s.admin(func(w http.ResponseWriter, r *http.Request, u *User) error {
			done, err := f(r, u)
			if err != nil {
				return err
			}
			// Temporary passwords must not end up in the log.
			logged, _, _ := strings.Cut(done, " Temporary password:")
			s.st.Audit(u, logged)
			r.Form.Del("q")
			return show(w, r, u, done)
		})))
	}
	act("reindex", func(r *http.Request, _ *User) (string, error) {
		var name string
		if r.FormValue("do") != "all" {
			var err error
			if name, err = proto.ParseDomain(r.FormValue("domain")); err != nil {
				return "", errUser("Cannot reindex: " + err.Error() + ".")
			}
		}
		n, err := s.ix.reindex(name)
		if err != nil {
			return "", err
		}
		if name == "" {
			return "Reindexing all sites. Offline sites follow when they come back.", nil
		}
		if n == 0 {
			return "", errUser(name + " is not in the search index.")
		}
		return "Reindexing " + name + ". If it is offline, it follows when it comes back.", nil
	})
	act("tld", func(r *http.Request, _ *User) (string, error) {
		t := strings.TrimPrefix(strings.ToLower(strings.TrimSpace(r.FormValue("tld"))), ".")
		if r.FormValue("do") == "remove" {
			return "Removed the ending ." + t + ".", s.st.RemoveTLD(t)
		}
		return "Added the ending ." + t + ".", s.st.AddTLD(t)
	})
	act("domain", func(r *http.Request, _ *User) (string, error) {
		name, err := proto.ParseDomain(r.FormValue("domain"))
		if err != nil {
			return "", errUser("Not a valid domain: " + err.Error() + ".")
		}
		if builtin[name] {
			return "", errUser(name + " is served by the central server and cannot be changed.")
		}
		exec := func(done, q string, args ...any) (string, error) {
			res, err := s.st.db.Exec(q, args...)
			if err != nil {
				return "", err
			}
			if n, _ := res.RowsAffected(); n == 0 {
				return "", errUser(name + " is not registered.")
			}
			return done, nil
		}
		switch r.FormValue("do") {
		case "suspend":
			return exec("Suspended "+name+".", `UPDATE domains SET suspended=1 WHERE name=?`, name)
		case "restore":
			return exec("Restored "+name+".", `UPDATE domains SET suspended=0 WHERE name=?`, name)
		case "delete":
			return exec("Deleted "+name+".", `DELETE FROM domains WHERE name=?`, name)
		case "assign":
			to, err := s.st.UserByName(strings.TrimSpace(r.FormValue("owner")))
			if err != nil {
				return "", err
			}
			if to == nil {
				return "", errUser("There is no such user.")
			}
			return exec("Assigned "+name+" to "+to.Username+".", `INSERT INTO domains(name,owner_id,created) VALUES(?,?,?)
				ON CONFLICT(name) DO UPDATE SET owner_id=excluded.owner_id`, name, to.ID, now())
		}
		return "", errUser("Unknown action.")
	})
	act("user", func(r *http.Request, admin *User) (string, error) {
		id, _ := strconv.ParseInt(r.FormValue("id"), 10, 64)
		t, err := s.st.UserByID(id)
		if err != nil {
			return "", err
		}
		if t == nil {
			return "", errUser("There is no such user.")
		}
		if t.Role == "admin" {
			return "", errUser("The administrator's own account cannot be changed here.")
		}
		set := func(done, q string, args ...any) (string, error) {
			_, err := s.st.db.Exec(q, args...)
			return done, err
		}
		switch r.FormValue("do") {
		case "mod":
			return set("Made "+t.Username+" a forum moderator.", `UPDATE users SET role='mod' WHERE id=?`, id)
		case "unmod":
			return set("Removed "+t.Username+" as forum moderator.", `UPDATE users SET role='user' WHERE id=?`, id)
		case "unban":
			return set("Unbanned "+t.Username+".", `UPDATE users SET banned=0 WHERE id=?`, id)
		case "ban":
			if _, err := set("", `UPDATE users SET banned=1 WHERE id=?`, id); err != nil {
				return "", err
			}
			s.reg.closeWhere(func(x *tunnel) bool { return x.user == id })
			return "Banned " + t.Username + ".", s.st.EndSessions(id)
		case "reset":
			pw := randomToken()[:16]
			if err := s.st.SetPassword(id, pw); err != nil {
				return "", err
			}
			return fmt.Sprintf("Reset the password of %s. Temporary password: %s", t.Username, pw), nil
		}
		return "", errUser("Unknown action.")
	})
}
