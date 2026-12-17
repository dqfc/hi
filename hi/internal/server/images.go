package server

import (
	"database/sql"
	"errors"
	"fmt"
	"html/template"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"

	"crypto/rand"
)

// ---- img.hi: pictures for the forum and for homepages ----

const (
	maxUpload     = 20 << 20
	maxUserImages = 300
	imagesPerPage = 12
)

// Images keeps the files in one folder; the database knows who owns them.
type Images struct {
	dir   string
	max   int64         // bytes of all files together
	slots chan struct{} // limits how many uploads are worked on at once
}

func OpenImages(dir string, max int64) (*Images, error) {
	return &Images{dir, max, make(chan struct{}, 2)}, os.MkdirAll(dir, 0o700)
}

type Image struct {
	ID, Ext, Owner string
	OwnerID        int64
	Size, Was      int64
	W, H           int
	Created        int64
}

func (i Image) File() string { return i.ID + "." + i.Ext }

func kb(n int64) string {
	if n >= 1000000 {
		return fmt.Sprintf("%.1f MB", float64(n)/1e6)
	}
	return fmt.Sprintf("%d KB", (n+999)/1000)
}

func (s *Store) images(where string, args ...any) ([]Image, error) {
	return list(s, func(r *sql.Rows, i *Image) error {
		return r.Scan(&i.ID, &i.Ext, &i.Owner, &i.OwnerID, &i.Size, &i.Was, &i.W, &i.H, &i.Created)
	}, `SELECT images.id,ext,username,owner_id,size,was,w,h,images.created FROM images JOIN users ON users.id=owner_id `+where, args...)
}

const imageIDChars = "abcdefghijkmnpqrstuvwxyz23456789" // 32, without look-alikes

func newImageID() string {
	b := make([]byte, 10)
	rand.Read(b)
	for i := range b {
		b[i] = imageIDChars[b[i]%32]
	}
	return string(b)
}

var (
	imageFileRE = regexp.MustCompile(`^[a-z0-9]{10}(?:\.(?:jpg|png|gif))?$`)
	imageURLRE  = regexp.MustCompile(`^(?i:(?:hi|https?)://img\.hi)/(?:i/)?([a-z0-9]{10})(\.(?:jpg|png|gif))?$`)
)

// hostedImage recognises the address of a picture on img.hi, or of its page. The
// source has no scheme, because web views in the mobile apps load hi as http.
func hostedImage(u string) (src, about string, ok bool) {
	m := imageURLRE.FindStringSubmatch(u)
	if m == nil {
		return "", "", false
	}
	return "//img.hi/" + m[1] + m[2], "hi://img.hi/i/" + m[1], true
}

func imageTag(src, about string) template.HTML {
	// Both consist of checked characters only.
	return template.HTML(`<a href="` + about + `"><img class="pic" src="` + src + `" alt="[picture]" border="0"></a>`)
}

// saveImage stores the picture and returns its ID.
func (s *Server) saveImage(u *User, p *picture, was int) (string, error) {
	if err := s.st.room(); err != nil {
		return "", err
	}
	id := newImageID()
	path := filepath.Join(s.im.dir, id+"."+p.ext)
	if err := os.WriteFile(path, p.data, 0o600); err != nil {
		os.Remove(path)
		return "", err
	}
	// One statement, so that simultaneous uploads cannot exceed the limits.
	res, err := s.st.db.Exec(`INSERT INTO images(id,ext,owner_id,size,was,w,h,created) SELECT ?1,?2,?3,?4,?5,?6,?7,?8
		WHERE (SELECT count(*) FROM images WHERE owner_id=?3)<?9 AND (SELECT coalesce(sum(size),0) FROM images)+?4<=?10`,
		id, p.ext, u.ID, len(p.data), was, p.w, p.h, now(), maxUserImages, s.im.max)
	if err == nil {
		if n, _ := res.RowsAffected(); n == 0 {
			err = errUser(fmt.Sprintf("There is no room for this picture. You can have up to %d; delete some old ones. If you have fewer, the server is full.", maxUserImages))
		}
	}
	if err != nil {
		os.Remove(path)
		return "", err
	}
	return id, nil
}

// serveImage answers requests for the file itself, with or without extension.
func (s *Server) serveImage(w http.ResponseWriter, r *http.Request) {
	name := r.PathValue("file")
	if !imageFileRE.MatchString(name) {
		s.notFound(w, r)
		return
	}
	names := []string{name}
	if !strings.Contains(name, ".") {
		names = []string{name + ".jpg", name + ".png", name + ".gif"}
	}
	for _, n := range names {
		f, err := os.Open(filepath.Join(s.im.dir, n))
		if err != nil {
			continue
		}
		defer f.Close()
		fi, err := f.Stat()
		if err != nil {
			continue
		}
		h := w.Header()
		h.Set("Content-Type", map[string]string{"jpg": "image/jpeg", "png": "image/png", "gif": "image/gif"}[n[11:]])
		h.Set("X-Content-Type-Options", "nosniff")
		h.Set("Content-Security-Policy", "default-src 'none'")
		h.Set("Cache-Control", "public, max-age=3600")
		http.ServeContent(w, r, "", fi.ModTime(), f)
		return
	}
	s.notFound(w, r)
}

func (s *Server) imageRoutes() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("/", s.notFound)
	s.linkedSignIn(m, "img.hi")
	m.HandleFunc("GET /{file}", s.serveImage)

	// home shows the upload form and the pictures of u, or of everyone.
	home := func(w http.ResponseWriter, r *http.Request, u *User, all bool, status int, notice, problem string) error {
		d := map[string]any{"MaxMB": maxUpload >> 20, "All": all, "MaxImages": maxUserImages}
		title := "Image hosting"
		if u != nil {
			where, args := `WHERE owner_id=?`, []any{u.ID}
			if all {
				title, where, args = "All images", `WHERE 1`, nil
			}
			var n, size int64
			if err := s.st.db.QueryRow(`SELECT count(*),coalesce(sum(size),0) FROM images `+where, args...).Scan(&n, &size); err != nil {
				return err
			}
			cur, prev, after := pager(r, n, imagesPerPage)
			is, err := s.st.images(where+` ORDER BY images.created DESC, images.id LIMIT ? OFFSET ?`, append(args, imagesPerPage, (cur-1)*imagesPerPage)...)
			if err != nil {
				return err
			}
			d["Images"], d["Count"], d["Size"], d["Room"], d["Prev"], d["Next"] = is, n, size, s.im.max, prev, after
		}
		s.render(w, r, status, "images", page{Title: title, User: u, Notice: notice, Problem: problem, Images: hostedCSP, D: d})
		return nil
	}
	m.HandleFunc("GET /{$}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		return home(w, r, s.user(r), false, 200, "", "")
	}))
	m.HandleFunc("GET /all", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		if !u.Mod() {
			s.message(w, 403, "img.hi", "Moderators only", "Your account cannot open this page.")
			return nil
		}
		return home(w, r, u, true, 200, "", "")
	})))
	m.HandleFunc("GET /i/{id}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		is, err := s.st.images(`WHERE images.id=?`, r.PathValue("id"))
		if err != nil {
			return err
		}
		if len(is) == 0 {
			s.notFound(w, r)
			return nil
		}
		u := s.user(r)
		notice := ""
		if r.FormValue("new") != "" {
			notice = "Your picture is online."
		}
		s.render(w, r, 200, "image", page{Title: "Picture by " + is[0].Owner, User: u, Notice: notice, Images: hostedCSP,
			D: map[string]any{"I": is[0], "Mine": u != nil && (u.ID == is[0].OwnerID || u.Mod())}})
		return nil
	}))
	m.HandleFunc("POST /upload", func(w http.ResponseWriter, r *http.Request) {
		// Sign-in and size come first, so that strangers cannot make the server
		// take in large files. The rest of the body is read and dropped, because
		// browsers show no answer while they are still sending.
		u := s.user(r)
		if u == nil || r.ContentLength > maxUpload+64<<10 {
			io.Copy(io.Discard, io.LimitReader(r.Body, 100<<20))
			if u == nil {
				s.message(w, 403, "img.hi", "Please log in", "You have been logged out. Log in and upload the picture again.")
			} else if err := home(w, r, u, false, 400, "", fmt.Sprintf("That file is larger than %d MB.", maxUpload>>20)); err != nil {
				s.fail(w, r, err)
			}
			return
		}
		s.form(func(w http.ResponseWriter, r *http.Request) error {
			id, err := s.upload(r, u)
			if e, ok := err.(errUser); ok {
				return home(w, r, u, false, 400, "", string(e))
			} else if err != nil {
				return err
			}
			redirect(w, "/i/"+id+"?new=1")
			return nil
		})(w, r)
	})
	m.HandleFunc("POST /delete", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		is, err := s.st.images(`WHERE images.id=?`, r.FormValue("id"))
		if err != nil {
			return err
		}
		if len(is) == 0 || is[0].OwnerID != u.ID && !u.Mod() {
			return errUser("You cannot delete that picture.")
		}
		i := is[0]
		if err := os.Remove(filepath.Join(s.im.dir, i.File())); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
		if _, err := s.st.db.Exec(`DELETE FROM images WHERE id=?`, i.ID); err != nil {
			return err
		}
		if i.OwnerID != u.ID {
			s.st.Audit(u, "Deleted picture "+i.File()+" of "+i.Owner+".")
		}
		return home(w, r, u, r.FormValue("all") != "" && u.Mod(), 200, "The picture was deleted.", "")
	})))
	return m
}

func (s *Server) upload(r *http.Request, u *User) (string, error) {
	f, _, err := r.FormFile("file")
	if err != nil {
		return "", errUser("Choose a picture first.")
	}
	defer f.Close()
	if !s.lim.allow("image "+u.Username, 30, 10*time.Minute) {
		return "", errUser("You are uploading too quickly. Wait a few minutes.")
	}
	b, err := io.ReadAll(f)
	if err != nil {
		return "", err
	}
	if len(b) == 0 {
		return "", errUser("Choose a picture first.")
	}
	p, err := func() (*picture, error) {
		s.im.slots <- struct{}{}
		defer func() { <-s.im.slots }()
		return shrink(b)
	}()
	if err != nil {
		return "", err
	}
	return s.saveImage(u, p, len(b))
}
