package server

import (
	"database/sql"
	"fmt"
	"log"
	"net/http"
	"strings"
	"time"
)

// Private messages between forum members. Each side deletes its own copy; the
// row goes once both have.

type Message struct {
	ID, Created, Seen int64
	From, To          string
	Subject, Body     string
}

const (
	messagesPerPage = 25
	mailboxSize     = 300 // received, and as many sent
)

const messageQ = `SELECT m.id,m.created,m.seen,f.username,t.username,m.subject,m.body
	FROM messages m JOIN users f ON f.id=m.from_id JOIN users t ON t.id=m.to_id `

func scanMessage(r *sql.Rows, m *Message) error {
	return r.Scan(&m.ID, &m.Created, &m.Seen, &m.From, &m.To, &m.Subject, &m.Body)
}

func (s *Store) count(q string, args ...any) int64 {
	var n int64
	if err := s.db.QueryRow(q, args...).Scan(&n); err != nil {
		log.Printf("count: %v", err)
	}
	return n
}

func (s *Store) Unread(uid int64) int64 {
	return s.count(`SELECT count(*) FROM messages WHERE to_id=? AND to_gone=0 AND seen=0`, uid)
}

// Blocked reports whether u has blocked the other person.
func (s *Store) Blocked(u *User, other int64) bool {
	return u != nil && s.count(`SELECT count(*) FROM blocks WHERE user_id=? AND blocked_id=?`, u.ID, other) > 0
}

// SendMessage delivers a message unless the recipient has blocked the sender.
// Blocks do not stop the administrator and moderators.
func (s *Store) SendMessage(from *User, to, subject, body string) error {
	if err := s.room(); err != nil {
		return err
	}
	u, err := s.UserByName(to)
	if err != nil {
		return err
	}
	switch {
	case u == nil:
		return errUser("There is no member called " + to + ".")
	case u.ID == from.ID:
		return errUser("You cannot send a message to yourself.")
	case u.Banned:
		return errUser(u.Username + " is banned and cannot read messages.")
	case !from.Mod() && s.Blocked(u, from.ID):
		return errUser(u.Username + " does not accept messages from you.")
	}
	res, err := s.db.Exec(`INSERT INTO messages(from_id,to_id,subject,body,created) SELECT ?1,?2,?3,?4,?5
		WHERE (SELECT count(*) FROM messages WHERE to_id=?2 AND to_gone=0)<?6`, from.ID, u.ID, subject, body, now(), mailboxSize)
	if err != nil {
		return err
	}
	if n, _ := res.RowsAffected(); n == 0 {
		return errUser("The inbox of " + u.Username + " is full.")
	}
	// The oldest sent copies make way, so that sending never gets stuck.
	if _, err := s.db.Exec(`UPDATE messages SET from_gone=1 WHERE from_id=?1 AND from_gone=0 AND id NOT IN
		(SELECT id FROM messages WHERE from_id=?1 AND from_gone=0 ORDER BY id DESC LIMIT ?2)`, from.ID, mailboxSize); err != nil {
		return err
	}
	return s.sweepMessages()
}

// DeleteMessage removes uid's copy.
func (s *Store) DeleteMessage(uid int64, id string) error {
	_, err := s.db.Exec(`UPDATE messages SET to_gone=max(to_gone,to_id=?1), from_gone=max(from_gone,from_id=?1)
		WHERE id=?2 AND (to_id=?1 OR from_id=?1)`, uid, id)
	return err
}

func (s *Store) sweepMessages() error {
	_, err := s.db.Exec(`DELETE FROM messages WHERE from_gone=1 AND to_gone=1`)
	return err
}

func (s *Server) messageRoutes(m *http.ServeMux) {
	box := func(sent bool) http.HandlerFunc {
		return s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
			where, title, name := `WHERE m.to_id=? AND m.to_gone=0 `, "Inbox", "inbox"
			if sent {
				where, title, name = `WHERE m.from_id=? AND m.from_gone=0 `, "Sent Messages", "sent"
			}
			total := s.st.count(`SELECT count(*) FROM messages m `+where, u.ID)
			cur, prev, after := pager(r, total, messagesPerPage)
			ms, err := list(s.st, scanMessage, messageQ+where+`ORDER BY m.id DESC LIMIT ? OFFSET ?`, u.ID, messagesPerPage, (cur-1)*messagesPerPage)
			if err != nil {
				return err
			}
			p := page{Title: title, User: u, D: map[string]any{"Sent": sent, "Box": name, "Messages": ms, "Total": total,
				"Max": mailboxSize, "Prev": prev, "Next": after}}
			if r.FormValue("sent") != "" {
				p.Notice = "Your message has been sent."
			}
			s.render(w, r, 200, "messages", p)
			return nil
		}))
	}
	m.HandleFunc("GET /messages", box(false))
	m.HandleFunc("GET /messages/sent", box(true))

	compose := func(w http.ResponseWriter, r *http.Request, u *User, status int, to, subject, body, problem string) {
		s.render(w, r, status, "compose", page{Title: "New Message", User: u, Problem: problem,
			D: map[string]string{"To": to, "Subject": subject, "Body": body}})
	}
	m.HandleFunc("GET /messages/new", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		compose(w, r, u, 200, r.FormValue("to"), "", "", "")
		return nil
	})))
	m.HandleFunc("POST /messages/new", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		to := strings.TrimSpace(r.FormValue("to"))
		subject, err := textField(r, "subject", "subject", 120)
		var body string
		if err == nil {
			body, err = textField(r, "body", "message", 10000)
		}
		if err == nil && !s.lim.allow("message "+u.Username, 10, 5*time.Minute) {
			err = errUser("You are sending messages too quickly. Wait a few minutes.")
		}
		if err == nil {
			err = s.st.SendMessage(u, to, strings.Join(strings.Fields(subject), " "), body)
		}
		if e, ok := err.(errUser); ok {
			// Show the form again, so that what was written is not lost.
			compose(w, r, u, 400, to, r.FormValue("subject"), r.FormValue("body"), string(e))
			return nil
		} else if err != nil {
			return err
		}
		redirect(w, "/messages/sent?sent=1")
		return nil
	})))
	m.HandleFunc("GET /messages/{id}", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		ms, err := list(s.st, scanMessage, messageQ+`WHERE m.id=?1 AND (m.to_id=?2 AND m.to_gone=0 OR m.from_id=?2 AND m.from_gone=0)`, pathID(r), u.ID)
		if err != nil {
			return err
		}
		if len(ms) == 0 {
			s.notFound(w, r) // the same for a missing message and for someone else's
			return nil
		}
		x := ms[0]
		received := x.To == u.Username
		if received && x.Seen == 0 {
			if _, err := s.st.db.Exec(`UPDATE messages SET seen=? WHERE id=?`, now(), x.ID); err != nil {
				return err
			}
		}
		re, other, name := x.Subject, x.To, "sent"
		if received {
			other, name = x.From, "inbox"
		}
		if !strings.HasPrefix(strings.ToLower(re), "re:") {
			re = "Re: " + re
		}
		if c := []rune(re); len(c) > 120 {
			re = string(c[:120])
		}
		s.render(w, r, 200, "pm", page{Title: x.Subject, User: u, Images: hostedCSP, D: map[string]any{"M": x, "Received": received,
			"Box": name, "Other": other, "Re": re}})
		return nil
	})))
	m.HandleFunc("POST /messages/delete", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		ids := r.PostForm["id"]
		if len(ids) == 0 {
			return errUser("Tick the messages to delete first.")
		}
		for _, id := range ids[:min(len(ids), messagesPerPage)] {
			if err := s.st.DeleteMessage(u.ID, id); err != nil {
				return err
			}
		}
		if err := s.st.sweepMessages(); err != nil {
			return err
		}
		if r.FormValue("box") == "sent" {
			redirect(w, "/messages/sent")
		} else {
			redirect(w, "/messages")
		}
		return nil
	})))
	m.HandleFunc("POST /messages/block", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		x, err := s.st.UserByName(r.FormValue("user"))
		if err != nil {
			return err
		}
		if x == nil || x.ID == u.ID {
			return errUser("You cannot block that name.")
		}
		q := `INSERT OR IGNORE INTO blocks VALUES(?,?)`
		if r.FormValue("do") == "unblock" {
			q = `DELETE FROM blocks WHERE user_id=? AND blocked_id=?`
		}
		if _, err := s.st.db.Exec(q, u.ID, x.ID); err != nil {
			return err
		}
		redirect(w, fmt.Sprintf("/user/%s", x.Username))
		return nil
	})))
}
