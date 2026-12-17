package server

import (
	"crypto/rand"
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"errors"
	"regexp"
	"strings"
	"time"

	"golang.org/x/crypto/bcrypt"
	_ "modernc.org/sqlite"

	"hi/internal/proto"
)

const schema = `
CREATE TABLE IF NOT EXISTS users(
  id INTEGER PRIMARY KEY, username TEXT NOT NULL UNIQUE COLLATE NOCASE, pw TEXT NOT NULL,
  role TEXT NOT NULL DEFAULT 'user', banned INTEGER NOT NULL DEFAULT 0, created INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS sessions(
  token TEXT PRIMARY KEY, user_id INTEGER NOT NULL REFERENCES users(id), site TEXT NOT NULL, expires INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS devices(
  id INTEGER PRIMARY KEY, user_id INTEGER NOT NULL REFERENCES users(id), name TEXT NOT NULL,
  token TEXT NOT NULL UNIQUE, created INTEGER NOT NULL, seen INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS domains(
  name TEXT PRIMARY KEY, owner_id INTEGER NOT NULL REFERENCES users(id),
  suspended INTEGER NOT NULL DEFAULT 0, created INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS domains_owner ON domains(owner_id);
CREATE TABLE IF NOT EXISTS homepages(
  domain TEXT PRIMARY KEY REFERENCES domains(name) ON DELETE CASCADE, owner_id INTEGER NOT NULL REFERENCES users(id),
  source TEXT NOT NULL, updated INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS images(
  id TEXT PRIMARY KEY, ext TEXT NOT NULL, owner_id INTEGER NOT NULL REFERENCES users(id),
  size INTEGER NOT NULL, was INTEGER NOT NULL, w INTEGER NOT NULL, h INTEGER NOT NULL, created INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS images_owner ON images(owner_id, created);
CREATE TABLE IF NOT EXISTS videos(
  id TEXT PRIMARY KEY, owner_id INTEGER NOT NULL REFERENCES users(id), title TEXT NOT NULL, about TEXT NOT NULL,
  state TEXT NOT NULL DEFAULT 'wait', problem TEXT NOT NULL DEFAULT '', size INTEGER NOT NULL DEFAULT 0, was INTEGER NOT NULL,
  seconds INTEGER NOT NULL DEFAULT 0, w INTEGER NOT NULL DEFAULT 0, h INTEGER NOT NULL DEFAULT 0,
  views INTEGER NOT NULL DEFAULT 0, created INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS videos_owner ON videos(owner_id, created);
CREATE INDEX IF NOT EXISTS videos_state ON videos(state, created);
CREATE TABLE IF NOT EXISTS boards(
  id INTEGER PRIMARY KEY, name TEXT NOT NULL, about TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS threads(
  id INTEGER PRIMARY KEY, board_id INTEGER NOT NULL REFERENCES boards(id), author_id INTEGER NOT NULL REFERENCES users(id),
  title TEXT NOT NULL, created INTEGER NOT NULL, updated INTEGER NOT NULL,
  locked INTEGER NOT NULL DEFAULT 0, pinned INTEGER NOT NULL DEFAULT 0);
CREATE INDEX IF NOT EXISTS threads_board ON threads(board_id, pinned, updated);
CREATE TABLE IF NOT EXISTS posts(
  id INTEGER PRIMARY KEY, thread_id INTEGER NOT NULL REFERENCES threads(id) ON DELETE CASCADE,
  author_id INTEGER NOT NULL REFERENCES users(id), body TEXT NOT NULL, created INTEGER NOT NULL,
  removed INTEGER NOT NULL DEFAULT 0);
CREATE INDEX IF NOT EXISTS posts_thread ON posts(thread_id, id);
CREATE TABLE IF NOT EXISTS messages(
  id INTEGER PRIMARY KEY, from_id INTEGER NOT NULL REFERENCES users(id), to_id INTEGER NOT NULL REFERENCES users(id),
  subject TEXT NOT NULL, body TEXT NOT NULL, created INTEGER NOT NULL, seen INTEGER NOT NULL DEFAULT 0,
  from_gone INTEGER NOT NULL DEFAULT 0, to_gone INTEGER NOT NULL DEFAULT 0);
CREATE INDEX IF NOT EXISTS messages_to ON messages(to_id, to_gone, id);
CREATE INDEX IF NOT EXISTS messages_from ON messages(from_id, from_gone, id);
CREATE TABLE IF NOT EXISTS blocks(
  user_id INTEGER NOT NULL REFERENCES users(id), blocked_id INTEGER NOT NULL REFERENCES users(id),
  PRIMARY KEY(user_id, blocked_id)) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS audit(
  id INTEGER PRIMARY KEY, actor TEXT NOT NULL, action TEXT NOT NULL, at INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS tlds(name TEXT PRIMARY KEY);
CREATE TABLE IF NOT EXISTS announcements(
  id INTEGER PRIMARY KEY, scope TEXT NOT NULL, body TEXT NOT NULL, author TEXT NOT NULL, created INTEGER NOT NULL);
INSERT INTO boards(name, about) SELECT 'General', 'Anything about the hi network'
  WHERE NOT EXISTS (SELECT 1 FROM boards);
`

type User struct {
	ID       int64
	Username string
	Role     string
	Banned   bool
	Created  int64
}

func (u *User) Admin() bool { return u != nil && u.Role == "admin" }
func (u *User) Mod() bool   { return u != nil && (u.Role == "admin" || u.Role == "mod") }

type Domain struct {
	Name, Owner string
	OwnerID     int64
	Suspended   bool
	Created     int64
	Online      bool
	Page        bool // has a homepage on the central server
}

type Device struct {
	ID            int64
	Name          string
	Created, Seen int64
	Online        bool
}

// Store wraps the database. It uses a single connection, so rows must always be
// drained before the next query; list does that.
type Store struct {
	db  *sql.DB
	max int64 // bytes
}

func OpenStore(path string, max int64) (*Store, error) {
	db, err := sql.Open("sqlite", "file:"+path+"?_pragma=auto_vacuum(INCREMENTAL)&_pragma=journal_mode(WAL)"+
		"&_pragma=journal_size_limit(1048576)&_pragma=temp_store(MEMORY)&_pragma=busy_timeout(5000)&_pragma=foreign_keys(1)")
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(1)
	if _, err := db.Exec(schema); err != nil {
		db.Close()
		return nil, err
	}
	s := &Store{db, max}
	if err := s.loadTLDs(); err != nil {
		db.Close()
		return nil, err
	}
	s.tidy()
	go func() {
		for range time.Tick(time.Hour) {
			s.tidy()
		}
	}()
	return s, nil
}

// tidy drops what is no longer needed and returns the space to the disk.
func (s *Store) tidy() {
	s.db.Exec(`DELETE FROM sessions WHERE expires<?`, now())
	s.db.Exec(`DELETE FROM audit WHERE id<=(SELECT max(id) FROM audit)-2000`)
	s.db.Exec(`UPDATE posts SET body='' WHERE removed=1 AND body<>''`)
	s.db.Exec(`PRAGMA incremental_vacuum`)
	s.db.Exec(`PRAGMA wal_checkpoint(TRUNCATE)`)
}

// room refuses new content once the database is full. Signing in, moderating
// and deleting keep working, so space can always be freed.
func (s *Store) room() error {
	var used int64
	err := s.db.QueryRow(`SELECT (page_count-freelist_count)*page_size FROM pragma_page_count, pragma_freelist_count, pragma_page_size`).Scan(&used)
	if err != nil {
		return err
	}
	if used >= s.max {
		return errUser("The central server is out of space. Please tell the administrator.")
	}
	return nil
}

func list[T any](s *Store, scan func(*sql.Rows, *T) error, q string, args ...any) ([]T, error) {
	rows, err := s.db.Query(q, args...)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []T
	for rows.Next() {
		var v T
		if err := scan(rows, &v); err != nil {
			return nil, err
		}
		out = append(out, v)
	}
	return out, rows.Err()
}

// errUser is an error whose text is safe and useful to show to the person.
type errUser string

func (e errUser) Error() string { return string(e) }

func now() int64 { return time.Now().Unix() }

func randomToken() string {
	b := make([]byte, 32)
	if _, err := rand.Read(b); err != nil {
		panic(err)
	}
	return hex.EncodeToString(b)
}

// Only hashes of bearer tokens are stored.
func hashToken(t string) string {
	h := sha256.Sum256([]byte(t))
	return hex.EncodeToString(h[:])
}

var usernameRE = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_-]{2,19}$`)

func hashPassword(pw string) (string, error) {
	if len(pw) < 8 || len(pw) > 72 {
		return "", errUser("Passwords must be 8 to 72 characters long.")
	}
	h, err := bcrypt.GenerateFromPassword([]byte(pw), 11)
	return string(h), err
}

// Register creates an account. The very first one becomes the administrator;
// the check is part of the INSERT, so two simultaneous sign-ups cannot both win.
func (s *Store) Register(name, pw string) (*User, error) {
	if !usernameRE.MatchString(name) {
		return nil, errUser("Usernames are 3 to 20 letters, digits, hyphens or underscores.")
	}
	if strings.EqualFold(name, "system") {
		return nil, errUser("That username is reserved.")
	}
	if err := s.room(); err != nil {
		return nil, err
	}
	h, err := hashPassword(pw)
	if err != nil {
		return nil, err
	}
	_, err = s.db.Exec(`INSERT INTO users(username,pw,role,created)
		SELECT ?,?,CASE WHEN EXISTS(SELECT 1 FROM users) THEN 'user' ELSE 'admin' END,?`, name, h, now())
	if err != nil {
		if strings.Contains(err.Error(), "UNIQUE") {
			return nil, errUser("That username is taken.")
		}
		return nil, err
	}
	return s.UserByName(name)
}

const userCols = `users.id, users.username, users.role, users.banned, users.created`

func scanUser(r interface{ Scan(...any) error }) (*User, error) {
	u := &User{}
	err := r.Scan(&u.ID, &u.Username, &u.Role, &u.Banned, &u.Created)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	return u, nil
}

func (s *Store) UserByName(name string) (*User, error) {
	return scanUser(s.db.QueryRow(`SELECT `+userCols+` FROM users WHERE username=?`, name))
}

func (s *Store) UserByID(id int64) (*User, error) {
	return scanUser(s.db.QueryRow(`SELECT `+userCols+` FROM users WHERE id=?`, id))
}

// dummyHash makes a login for an unknown name cost as much as a real one.
var dummyHash, _ = bcrypt.GenerateFromPassword([]byte("no such user"), 11)

func (s *Store) Login(name, pw string) (*User, error) {
	bad := errUser("Wrong username or password.")
	var h string
	err := s.db.QueryRow(`SELECT pw FROM users WHERE username=?`, name).Scan(&h)
	if errors.Is(err, sql.ErrNoRows) {
		bcrypt.CompareHashAndPassword(dummyHash, []byte(pw))
		return nil, bad
	}
	if err != nil {
		return nil, err
	}
	if bcrypt.CompareHashAndPassword([]byte(h), []byte(pw)) != nil {
		return nil, bad
	}
	u, err := s.UserByName(name)
	if err != nil {
		return nil, err
	}
	if u == nil {
		return nil, bad
	}
	if u.Banned {
		return nil, errUser("This account is banned.")
	}
	return u, nil
}

// SetPassword also signs the account out everywhere.
func (s *Store) SetPassword(id int64, pw string) error {
	h, err := hashPassword(pw)
	if err != nil {
		return err
	}
	if _, err := s.db.Exec(`UPDATE users SET pw=? WHERE id=?`, h, id); err != nil {
		return err
	}
	return s.EndSessions(id)
}

func (s *Store) EndSessions(id int64) error {
	_, err := s.db.Exec(`DELETE FROM sessions WHERE user_id=?`, id)
	return err
}

const sessionLife = 30 * 24 * 3600

func (s *Store) NewSession(id int64, site string) (string, error) {
	t := randomToken()
	_, err := s.db.Exec(`INSERT INTO sessions VALUES(?,?,?,?)`, hashToken(t), id, site, now()+sessionLife)
	return t, err
}

func (s *Store) SessionUser(token, site string) (*User, error) {
	return scanUser(s.db.QueryRow(`SELECT `+userCols+` FROM sessions JOIN users ON users.id=user_id
		WHERE token=? AND site=? AND expires>? AND banned=0`, hashToken(token), site, now()))
}

func (s *Store) EndSession(token string) {
	s.db.Exec(`DELETE FROM sessions WHERE token=?`, hashToken(token))
}

func (s *Store) NewDevice(uid int64, name string) (string, error) {
	t := randomToken()
	_, err := s.db.Exec(`INSERT INTO devices(user_id,name,token,created,seen) VALUES(?,?,?,?,?)`, uid, name, hashToken(t), now(), now())
	return t, err
}

func (s *Store) DeviceUser(token string) (*User, int64, error) {
	var dev int64
	err := s.db.QueryRow(`SELECT id FROM devices WHERE token=?`, hashToken(token)).Scan(&dev)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, 0, nil
	}
	if err != nil {
		return nil, 0, err
	}
	u, err := scanUser(s.db.QueryRow(`SELECT `+userCols+` FROM devices JOIN users ON users.id=user_id WHERE devices.id=? AND banned=0`, dev))
	if u != nil {
		s.db.Exec(`UPDATE devices SET seen=? WHERE id=?`, now(), dev)
	}
	return u, dev, err
}

func (s *Store) Devices(uid int64) ([]Device, error) {
	return list(s, func(r *sql.Rows, d *Device) error { return r.Scan(&d.ID, &d.Name, &d.Created, &d.Seen) },
		`SELECT id,name,created,seen FROM devices WHERE user_id=? ORDER BY id`, uid)
}

// builtin names are served by the central server itself.
var builtin = map[string]bool{"whois.hi": true, "forum.hi": true, "accounts.hi": true, "search.hi": true, "img.hi": true, "hosehbo.hi": true}

// reservedLabels are kept back on every TLD because they invite impersonation.
// The administrator can still assign them.
var reservedLabels = map[string]bool{"whois": true, "forum": true, "search": true, "img": true, "hosehbo": true, "accounts": true, "account": true,
	"admin": true, "login": true, "support": true, "www": true, "hi": true, "central": true}

const maxDomains = 25

const domainCols = `SELECT name,username,owner_id,suspended,domains.created,
	EXISTS(SELECT 1 FROM homepages h WHERE h.domain=domains.name AND h.owner_id=domains.owner_id) FROM domains JOIN users ON users.id=owner_id `

func scanDomain(r *sql.Rows, d *Domain) error {
	return r.Scan(&d.Name, &d.Owner, &d.OwnerID, &d.Suspended, &d.Created, &d.Page)
}

func (s *Store) Domains(where string, args ...any) ([]Domain, error) {
	return list(s, scanDomain, domainCols+where, args...)
}

func (s *Store) Domain(name string) (*Domain, error) {
	d, err := s.Domains(`WHERE name=?`, name)
	if err != nil || len(d) == 0 {
		return nil, err
	}
	return &d[0], nil
}

// Route returns the owner of a domain that may currently be served.
func (s *Store) Route(name string) (int64, error) {
	var id int64
	err := s.db.QueryRow(`SELECT owner_id FROM domains JOIN users ON users.id=owner_id WHERE name=? AND suspended=0 AND banned=0`, name).Scan(&id)
	if errors.Is(err, sql.ErrNoRows) {
		return 0, nil
	}
	return id, err
}

func (s *Store) Check(name string, u *User) (proto.Check, error) {
	c := proto.Check{Domain: name}
	d, err := s.Domain(name)
	switch {
	case err != nil:
		return c, err
	case d != nil && d.OwnerID == u.ID:
		c.Yours = true
		if d.Suspended {
			c.Reason = "suspended by the administrator"
		}
	case d != nil:
		c.Reason = "already owned by " + d.Owner
	case reservedLabels[strings.SplitN(name, ".", 2)[0]]:
		c.Reason = "reserved"
	default:
		c.Available = true
	}
	return c, nil
}

// Claim gives an unowned domain to u. Claiming one you already own is fine.
func (s *Store) Claim(name string, u *User) error {
	c, err := s.Check(name, u)
	if err != nil {
		return err
	}
	if c.Yours {
		return nil
	}
	if !c.Available {
		return errUser(name + " is not available: " + c.Reason)
	}
	if err := s.room(); err != nil {
		return err
	}
	res, err := s.db.Exec(`INSERT INTO domains(name,owner_id,created) SELECT ?,?,?
		WHERE (SELECT count(*) FROM domains WHERE owner_id=?)<? ON CONFLICT DO NOTHING`, name, u.ID, now(), u.ID, maxDomains)
	if err != nil {
		return err
	}
	if n, _ := res.RowsAffected(); n == 0 {
		return errUser("You have reached the domain limit, or someone else just took that name.")
	}
	return nil
}

// Release gives up a domain. Suspended ones stay put, or a suspension could be
// dodged by releasing and claiming again.
func (s *Store) Release(name string, uid int64) error {
	res, err := s.db.Exec(`DELETE FROM domains WHERE name=? AND owner_id=? AND suspended=0`, name, uid)
	if err != nil {
		return err
	}
	if n, _ := res.RowsAffected(); n == 0 {
		return errUser("You do not own that domain, or it is suspended.")
	}
	return nil
}

func (s *Store) Audit(actor *User, action string) {
	s.db.Exec(`INSERT INTO audit(actor,action,at) VALUES(?,?,?)`, actor.Username, action, now())
}

func (s *Store) Users(where string, args ...any) ([]User, error) {
	return list(s, func(r *sql.Rows, u *User) error { return r.Scan(&u.ID, &u.Username, &u.Role, &u.Banned, &u.Created) },
		`SELECT `+userCols+` FROM users `+where, args...)
}

type LogLine struct {
	Actor, Action string
	At            int64
}

func (s *Store) AuditLog() ([]LogLine, error) {
	return list(s, func(r *sql.Rows, l *LogLine) error { return r.Scan(&l.Actor, &l.Action, &l.At) },
		`SELECT actor,action,at FROM audit ORDER BY id DESC LIMIT 50`)
}

// Announcement scopes: global ones run on every built-in site, forum ones only
// on forum.hi.
const (
	scopeGlobal = "global"
	scopeForum  = "forum"
)

const maxAnnouncements = 5 // per scope

type Announcement struct {
	ID                  int64
	Scope, Body, Author string
	Created             int64
}

func (s *Store) Announcements(scope string) ([]Announcement, error) {
	return list(s, func(r *sql.Rows, a *Announcement) error {
		return r.Scan(&a.ID, &a.Scope, &a.Body, &a.Author, &a.Created)
	}, `SELECT id,scope,body,author,created FROM announcements WHERE scope=? ORDER BY id DESC`, scope)
}

// loadTLDs puts the stored endings into use, storing the defaults the first time.
func (s *Store) loadTLDs() error {
	l, err := list(s, func(r *sql.Rows, t *string) error { return r.Scan(t) }, `SELECT name FROM tlds ORDER BY rowid`)
	if err != nil {
		return err
	}
	if len(l) == 0 {
		l = proto.DefaultTLDs
		for _, t := range l {
			if _, err := s.db.Exec(`INSERT INTO tlds VALUES(?)`, t); err != nil {
				return err
			}
		}
	}
	proto.SetTLDs(l)
	return nil
}

func (s *Store) AddTLD(t string) error {
	if err := proto.CheckTLD(t); err != nil {
		return errUser("Cannot add it: " + err.Error() + ".")
	}
	if len(proto.TLDs()) >= 100 {
		return errUser("There are already 100 endings.")
	}
	if _, err := s.db.Exec(`INSERT OR IGNORE INTO tlds VALUES(?)`, t); err != nil {
		return err
	}
	return s.loadTLDs()
}

// RemoveTLD only works while no domain uses the ending.
func (s *Store) RemoveTLD(t string) error {
	if t == "hi" {
		return errUser(".hi is needed by the network itself.")
	}
	res, err := s.db.Exec(`DELETE FROM tlds WHERE name=?1 AND NOT EXISTS(SELECT 1 FROM domains WHERE name LIKE '%.'||?1)`, t)
	if err != nil {
		return err
	}
	if n, _ := res.RowsAffected(); n == 0 {
		return errUser("Domains still use ." + t + ", or it is not on the list.")
	}
	return s.loadTLDs()
}
