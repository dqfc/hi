package server

import (
	"crypto/subtle"
	"database/sql"
	"fmt"
	"net/http"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"
)

type Board struct {
	ID, Threads, Posts int64
	Name, About        string
}

type Thread struct {
	ID, BoardID, Replies, Created, Updated int64
	Title, Author, Board                   string
	Locked, Pinned                         bool
}

type Post struct {
	ID, Created        int64
	Joined, Posts      int64
	Author, Role, Body string
	Removed, Banned    bool
}

const (
	threadsPerPage = 30
	postsPerPage   = 25
)

const threadQ = `SELECT t.id,t.board_id,(SELECT count(*)-1 FROM posts WHERE thread_id=t.id),t.created,t.updated,t.title,u.username,b.name,t.locked,t.pinned
	FROM threads t JOIN users u ON u.id=t.author_id JOIN boards b ON b.id=t.board_id `

func scanThread(r *sql.Rows, t *Thread) error {
	return r.Scan(&t.ID, &t.BoardID, &t.Replies, &t.Created, &t.Updated, &t.Title, &t.Author, &t.Board, &t.Locked, &t.Pinned)
}

func (s *Server) thread(id int64) (*Thread, error) {
	t, err := list(s.st, scanThread, threadQ+`WHERE t.id=?`, id)
	if err != nil {
		return nil, err
	}
	if len(t) == 0 {
		return nil, errUser("That thread does not exist.")
	}
	return &t[0], nil
}

func pathID(r *http.Request) int64 {
	id, _ := strconv.ParseInt(r.PathValue("id"), 10, 64)
	return id
}

// pager returns the current page and the pages before and after it, 0 for none.
func pager(r *http.Request, total int64, per int64) (cur, prev, after int64) {
	last := max((total+per-1)/per, 1)
	cur, _ = strconv.ParseInt(r.FormValue("page"), 10, 64)
	cur = min(max(cur, 1), last)
	if cur < last {
		after = cur + 1
	}
	return cur, cur - 1, after
}

func textField(r *http.Request, field, what string, limit int) (string, error) {
	v := strings.TrimSpace(strings.ReplaceAll(r.FormValue(field), "\r\n", "\n"))
	if v == "" || !utf8.ValidString(v) {
		return "", errUser("The " + what + " is empty.")
	}
	if utf8.RuneCountInString(v) > limit {
		return "", errUser(fmt.Sprintf("The %s is longer than %d characters.", what, limit))
	}
	return v, nil
}

// linkedSignIn adds logging in with a hi account to a site other than accounts.hi.
func (s *Server) linkedSignIn(m *http.ServeMux, site string) {
	m.HandleFunc("GET /login", func(w http.ResponseWriter, r *http.Request) {
		state := randomToken()
		setCookie(w, "state", state, 900)
		redirect(w, "hi://accounts.hi/authorize?site="+site+"&state="+state)
	})
	m.HandleFunc("GET /linked", s.get(func(w http.ResponseWriter, r *http.Request) error {
		state := r.FormValue("state")
		key := hashToken(r.FormValue("code"))
		s.mu.Lock()
		s.prune()
		a, ok := s.codes[key]
		delete(s.codes, key)
		s.mu.Unlock()
		c, err := r.Cookie("state")
		if !ok || err != nil || a.site != site || a.state != state || subtle.ConstantTimeCompare([]byte(c.Value), []byte(state)) != 1 {
			return errUser("This sign-in link has expired. Go back to " + site + " and log in again.")
		}
		u, err := s.st.UserByID(a.user)
		if err != nil {
			return err
		}
		if u == nil || u.Banned {
			return errUser("This account cannot use " + site + ".")
		}
		setCookie(w, "state", "", -1)
		if err := s.signIn(w, r, u); err != nil {
			return err
		}
		redirect(w, "/")
		return nil
	}))
	m.HandleFunc("POST /logout", s.form(func(w http.ResponseWriter, r *http.Request) error {
		s.signOut(w, r)
		redirect(w, "/")
		return nil
	}))
}

func (s *Server) forumRoutes() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("/", s.notFound)

	s.linkedSignIn(m, "forum.hi")

	// ---- reading ----
	m.HandleFunc("GET /{$}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		bs, err := list(s.st, func(r *sql.Rows, b *Board) error { return r.Scan(&b.ID, &b.Name, &b.About, &b.Threads, &b.Posts) },
			`SELECT id,name,about,(SELECT count(*) FROM threads WHERE board_id=boards.id),
			 (SELECT count(*) FROM posts JOIN threads ON threads.id=thread_id WHERE board_id=boards.id) FROM boards ORDER BY id`)
		if err != nil {
			return err
		}
		ts, err := list(s.st, scanThread, threadQ+`ORDER BY t.updated DESC, t.id DESC LIMIT 10`)
		if err != nil {
			return err
		}
		var posts, users int64
		var newest string
		if err := s.st.db.QueryRow(`SELECT (SELECT count(*) FROM posts WHERE removed=0),(SELECT count(*) FROM users),
			coalesce((SELECT username FROM users ORDER BY id DESC LIMIT 1),'')`).Scan(&posts, &users, &newest); err != nil {
			return err
		}
		s.render(w, r, 200, "forum", page{Title: "Forum Index", D: map[string]any{"Boards": bs, "Recent": ts,
			"Posts": posts, "Users": users, "Newest": newest}})
		return nil
	}))
	m.HandleFunc("GET /board/{id}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		b := Board{ID: pathID(r)}
		err := s.st.db.QueryRow(`SELECT name,about,(SELECT count(*) FROM threads WHERE board_id=boards.id) FROM boards WHERE id=?`, b.ID).Scan(&b.Name, &b.About, &b.Threads)
		if err == sql.ErrNoRows {
			s.notFound(w, r)
			return nil
		} else if err != nil {
			return err
		}
		cur, prev, after := pager(r, b.Threads, threadsPerPage)
		ts, err := list(s.st, scanThread, threadQ+`WHERE t.board_id=? ORDER BY t.pinned DESC, t.updated DESC, t.id DESC LIMIT ? OFFSET ?`,
			b.ID, threadsPerPage, (cur-1)*threadsPerPage)
		if err != nil {
			return err
		}
		s.render(w, r, 200, "board", page{Title: b.Name, D: map[string]any{"Board": b, "Threads": ts, "Prev": prev, "Next": after}})
		return nil
	}))
	m.HandleFunc("GET /thread/{id}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		t, err := s.thread(pathID(r))
		if err != nil {
			return err
		}
		cur, prev, after := pager(r, t.Replies+1, postsPerPage)
		ps, err := list(s.st, func(r *sql.Rows, p *Post) error {
			return r.Scan(&p.ID, &p.Created, &p.Author, &p.Role, &p.Banned, &p.Body, &p.Removed, &p.Joined, &p.Posts)
		}, `SELECT p.id,p.created,u.username,u.role,u.banned,p.body,p.removed,u.created,
			(SELECT count(*) FROM posts x WHERE x.author_id=u.id AND x.removed=0) FROM posts p JOIN users u ON u.id=p.author_id
			WHERE thread_id=? ORDER BY p.id LIMIT ? OFFSET ?`, t.ID, postsPerPage, (cur-1)*postsPerPage)
		if err != nil {
			return err
		}
		s.render(w, r, 200, "thread", page{Title: t.Title, Images: hostedCSP, D: map[string]any{"Thread": t, "Posts": ps, "Prev": prev, "Next": after}})
		return nil
	}))
	m.HandleFunc("GET /user/{name}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		u, err := s.st.UserByName(r.PathValue("name"))
		if err != nil {
			return err
		}
		if u == nil {
			s.notFound(w, r)
			return nil
		}
		ds, err := s.st.Domains(`WHERE owner_id=? ORDER BY name`, u.ID)
		if err != nil {
			return err
		}
		s.markOnline(ds)
		var n int64
		if err := s.st.db.QueryRow(`SELECT count(*) FROM posts WHERE author_id=? AND removed=0`, u.ID).Scan(&n); err != nil {
			return err
		}
		s.render(w, r, 200, "profile", page{Title: u.Username, D: map[string]any{"U": u, "Domains": ds, "Posts": n, "Blocked": s.st.Blocked(s.user(r), u.ID)}})
		return nil
	}))

	s.messageRoutes(m)

	// ---- writing ----
	m.HandleFunc("POST /board/{id}", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		title, err := textField(r, "title", "title", 120)
		if err != nil {
			return err
		}
		body, err := textField(r, "body", "message", 10000)
		if err != nil {
			return err
		}
		if !s.lim.allow("post "+u.Username, 10, 5*time.Minute) {
			return errUser("You are posting too quickly. Wait a few minutes.")
		}
		if err := s.st.room(); err != nil {
			return err
		}
		tx, err := s.st.db.Begin()
		if err != nil {
			return err
		}
		defer tx.Rollback()
		res, err := tx.Exec(`INSERT INTO threads(board_id,author_id,title,created,updated) SELECT id,?,?,?,? FROM boards WHERE id=?`,
			u.ID, title, now(), now(), pathID(r))
		if err != nil {
			return err
		}
		if n, _ := res.RowsAffected(); n == 0 {
			return errUser("That board does not exist.")
		}
		id, _ := res.LastInsertId()
		if _, err := tx.Exec(`INSERT INTO posts(thread_id,author_id,body,created) VALUES(?,?,?,?)`, id, u.ID, body, now()); err != nil {
			return err
		}
		if err := tx.Commit(); err != nil {
			return err
		}
		redirect(w, fmt.Sprintf("/thread/%d", id))
		return nil
	})))
	m.HandleFunc("POST /thread/{id}", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		t, err := s.thread(pathID(r))
		if err != nil {
			return err
		}
		if t.Locked && !u.Mod() {
			return errUser("This thread is locked.")
		}
		body, err := textField(r, "body", "message", 10000)
		if err != nil {
			return err
		}
		if !s.lim.allow("post "+u.Username, 10, 5*time.Minute) {
			return errUser("You are posting too quickly. Wait a few minutes.")
		}
		if err := s.st.room(); err != nil {
			return err
		}
		res, err := s.st.db.Exec(`INSERT INTO posts(thread_id,author_id,body,created) VALUES(?,?,?,?)`, t.ID, u.ID, body, now())
		if err != nil {
			return err
		}
		id, _ := res.LastInsertId()
		if _, err := s.st.db.Exec(`UPDATE threads SET updated=? WHERE id=?`, now(), t.ID); err != nil {
			return err
		}
		redirect(w, fmt.Sprintf("/thread/%d?page=%d#p%d", t.ID, (t.Replies+1)/postsPerPage+1, id))
		return nil
	})))
	m.HandleFunc("POST /post/{id}/remove", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		var author, thread int64
		err := s.st.db.QueryRow(`SELECT author_id,thread_id FROM posts WHERE id=?`, pathID(r)).Scan(&author, &thread)
		if err == sql.ErrNoRows || (err == nil && author != u.ID && !u.Mod()) {
			return errUser("You cannot remove that post.")
		} else if err != nil {
			return err
		}
		if _, err := s.st.db.Exec(`UPDATE posts SET removed=1 WHERE id=?`, pathID(r)); err != nil {
			return err
		}
		if author != u.ID {
			s.st.Audit(u, fmt.Sprintf("Removed post %d in thread %d.", pathID(r), thread))
		}
		redirect(w, fmt.Sprintf("/thread/%d", thread))
		return nil
	})))

	// ---- moderation ----
	m.HandleFunc("POST /thread/{id}/mod", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		if !u.Mod() {
			return errUser("Only moderators can do that.")
		}
		t, err := s.thread(pathID(r))
		if err != nil {
			return err
		}
		do := r.FormValue("do")
		q := map[string]string{
			"lock": `UPDATE threads SET locked=1 WHERE id=?`, "unlock": `UPDATE threads SET locked=0 WHERE id=?`,
			"pin": `UPDATE threads SET pinned=1 WHERE id=?`, "unpin": `UPDATE threads SET pinned=0 WHERE id=?`,
			"delete": `DELETE FROM threads WHERE id=?`,
		}[do]
		if q == "" {
			return errUser("Unknown action.")
		}
		if _, err := s.st.db.Exec(q, t.ID); err != nil {
			return err
		}
		s.st.Audit(u, fmt.Sprintf("Forum: %s thread %d (%s).", do, t.ID, t.Title))
		if do == "delete" {
			redirect(w, fmt.Sprintf("/board/%d", t.BoardID))
		} else {
			redirect(w, fmt.Sprintf("/thread/%d", t.ID))
		}
		return nil
	})))
	// ---- forum panel: announcements for moderators, the rest for the administrator ----
	m.HandleFunc("GET /admin", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		if !u.Mod() {
			s.message(w, 403, "forum.hi", "Moderators only", "Your account cannot open this page.")
			return nil
		}
		s.render(w, r, 200, "panel", page{Title: "Forum Panel", User: u, D: maxAnnouncements})
		return nil
	})))
	// mayAnnounce: moderators control forum announcements, only the administrator global ones.
	mayAnnounce := func(u *User, scope string) bool {
		return scope == scopeForum && u.Mod() || scope == scopeGlobal && u.Admin()
	}
	m.HandleFunc("POST /announce", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		scope := r.FormValue("scope")
		if !mayAnnounce(u, scope) {
			return errUser("You cannot post that kind of announcement.")
		}
		body, err := textField(r, "body", "announcement", 300)
		if err != nil {
			return err
		}
		body = strings.Join(strings.Fields(body), " ") // one line, for the marquee
		res, err := s.st.db.Exec(`INSERT INTO announcements(scope,body,author,created) SELECT ?,?,?,?
			WHERE (SELECT count(*) FROM announcements WHERE scope=?)<?`, scope, body, u.Username, now(), scope, maxAnnouncements)
		if err != nil {
			return err
		}
		if n, _ := res.RowsAffected(); n == 0 {
			return errUser("There are already as many announcements as fit. Remove one first.")
		}
		s.st.Audit(u, "Added "+scope+" announcement: "+body)
		redirect(w, "/admin")
		return nil
	})))
	m.HandleFunc("POST /announce/remove", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		var scope, body string
		err := s.st.db.QueryRow(`SELECT scope,body FROM announcements WHERE id=?`, r.FormValue("id")).Scan(&scope, &body)
		if err == sql.ErrNoRows || (err == nil && !mayAnnounce(u, scope)) {
			return errUser("You cannot remove that announcement.")
		} else if err != nil {
			return err
		}
		if _, err := s.st.db.Exec(`DELETE FROM announcements WHERE id=?`, r.FormValue("id")); err != nil {
			return err
		}
		s.st.Audit(u, "Removed "+scope+" announcement: "+body)
		redirect(w, "/admin")
		return nil
	})))
	m.HandleFunc("POST /boards", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		if !u.Admin() {
			return errUser("Only the administrator can add boards.")
		}
		name, err := textField(r, "name", "board name", 40)
		if err != nil {
			return err
		}
		about, err := textField(r, "about", "description", 120)
		if err != nil {
			return err
		}
		if _, err := s.st.db.Exec(`INSERT INTO boards(name,about) VALUES(?,?)`, name, about); err != nil {
			return err
		}
		s.st.Audit(u, "Added forum board "+name+".")
		redirect(w, "/")
		return nil
	})))
	return m
}
