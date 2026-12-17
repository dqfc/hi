package server

import (
	"context"
	"crypto/subtle"
	"database/sql"
	"embed"
	"errors"
	"fmt"
	"html/template"
	"io"
	"log"
	"mime/multipart"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"syscall"
	"time"
	"unicode/utf8"
)

// ---- hosehbo.hi: Ho Seh Bo, the video site ----

const (
	videoSite     = "hosehbo.hi"
	maxVideoFile  = 500 << 20 // bytes of an upload
	maxUserVideos = 50
	maxWaiting    = 3       // videos of one member that are not converted yet
	keepFree      = 3 << 30 // bytes of disk space that uploads leave alone
	videosPerPage = 10
)

// Videos keeps the files in one folder: ID.in until converted, then ID.mp4, ID.webm
// and ID.jpg.
type Videos struct {
	dir  string
	max  int64 // bytes of all converted files together
	conv *converter
	wake chan struct{}

	mu        sync.Mutex
	uploading map[int64]bool // members who are sending a file
}

func OpenVideos(dir, home string, max int64) (*Videos, error) {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, err
	}
	old, _ := filepath.Glob(filepath.Join(dir, "*.part")) // broken off uploads
	for _, f := range old {
		os.Remove(f)
	}
	return &Videos{dir: dir, max: max, conv: findConverter(home), wake: make(chan struct{}, 1), uploading: map[int64]bool{}}, nil
}

func (v *Videos) free() int64 {
	var st syscall.Statfs_t
	if syscall.Statfs(v.dir, &st) != nil {
		return 0
	}
	return int64(st.Bavail) * st.Bsize
}

func (v *Videos) path(id, ext string) string { return filepath.Join(v.dir, id+"."+ext) }

func (v *Videos) remove(id string) {
	for _, ext := range []string{"in", "mp4", "webm", "jpg"} {
		if err := os.Remove(v.path(id, ext)); err != nil && !errors.Is(err, os.ErrNotExist) {
			log.Printf("video: %v", err)
		}
	}
}

type Video struct {
	ID, Title, About, Owner string
	State, Problem          string // state: wait, ready or failed
	OwnerID                 int64
	Size, Was, Seconds      int64
	W, H                    int
	Views, Created          int64
}

func (v Video) Ready() bool { return v.State == "ready" }

func (v Video) Length() string { return fmt.Sprintf("%d:%02d", v.Seconds/60, v.Seconds%60) }

func (s *Store) videos(where string, args ...any) ([]Video, error) {
	return list(s, func(r *sql.Rows, v *Video) error {
		return r.Scan(&v.ID, &v.Title, &v.About, &v.Owner, &v.State, &v.Problem, &v.OwnerID, &v.Size, &v.Was, &v.Seconds, &v.W, &v.H, &v.Views, &v.Created)
	}, `SELECT videos.id,title,about,username,state,problem,owner_id,size,was,seconds,w,h,views,videos.created
		FROM videos JOIN users ON users.id=owner_id `+where, args...)
}

var (
	videoFileRE = regexp.MustCompile(`^([a-z0-9]{10})\.(mp4|webm|jpg)$`)
	videoURLRE  = regexp.MustCompile(`^(?i:(?:hi|https?)://hosehbo\.hi)/(?:v/)?([a-z0-9]{10})(?:\.(?:mp4|webm))?$`)
)

// hostedVideo returns a player if u is the address of a video on hosehbo.hi.
func hostedVideo(u string) (template.HTML, bool) {
	m := videoURLRE.FindStringSubmatch(u)
	if m == nil {
		return "", false
	}
	return player("//"+videoSite+"/"+m[1], "none") + template.HTML(`<br><a class="s" href="hi://`+videoSite+`/v/`+m[1]+`">Watch on Ho Seh Bo</a>`), true
}

// player shows the video whose files start with base, which must be checked.
func player(base, preload string) template.HTML {
	return template.HTML(`<video class="vid" controls preload="` + preload + `" poster="` + base + `.jpg"><source src="` + base + `.mp4" type="video/mp4"><source src="` +
		base + `.webm" type="video/webm">Your browser cannot play videos.</video>`)
}

// convertVideos works through the waiting videos one at a time. A video that was
// interrupted by a restart is still waiting and starts again.
func (s *Server) convertVideos() {
	for {
		vs, err := s.st.videos(`WHERE state='wait' ORDER BY videos.created, videos.id LIMIT 1`)
		if err != nil {
			log.Printf("video: %v", err)
		}
		if len(vs) == 0 || s.vid.conv == nil {
			select {
			case <-s.vid.wake:
			case <-time.After(time.Minute):
			}
			continue
		}
		s.convertVideo(vs[0])
	}
}

func (s *Server) convertVideo(v Video) {
	i, err := s.vid.conv.convert(context.Background(), s.vid.path(v.ID, "in"), s.vid.path(v.ID, "")[:len(s.vid.path(v.ID, ""))-1])
	var size int64
	if err == nil {
		for _, ext := range []string{"mp4", "webm", "jpg"} {
			if fi, e := os.Stat(s.vid.path(v.ID, ext)); e != nil {
				err = e
			} else {
				size += fi.Size()
			}
		}
	}
	var res sql.Result
	if err == nil {
		res, err = s.st.db.Exec(`UPDATE videos SET state='ready',size=?1,seconds=?2,w=?3,h=?4 WHERE id=?5
			AND (SELECT coalesce(sum(size),0) FROM videos)+?1<=?6`, size, int64(i.seconds+0.5), i.w, i.h, v.ID, s.vid.max)
		if err == nil {
			if n, _ := res.RowsAffected(); n == 0 {
				err = errUser("The server has no room for more videos.") // or it was deleted meanwhile
			}
		}
	}
	if err != nil {
		log.Printf("video %s: %v", v.ID, err)
		why := errUser("This video could not be converted.")
		errors.As(err, &why)
		s.vid.remove(v.ID)
		if _, err := s.st.db.Exec(`UPDATE videos SET state='failed',problem=? WHERE id=?`, string(why), v.ID); err != nil {
			log.Printf("video: %v", err)
			time.Sleep(time.Minute)
		}
		return
	}
	os.Remove(s.vid.path(v.ID, "in"))
}

//go:embed clip/test.*
var testClip embed.FS

func (s *Server) videoRoutes() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("/", s.notFound)
	s.linkedSignIn(m, videoSite)

	m.HandleFunc("GET /{file}", func(w http.ResponseWriter, r *http.Request) {
		f := videoFileRE.FindStringSubmatch(r.PathValue("file"))
		if f == nil {
			s.notFound(w, r)
			return
		}
		h := w.Header()
		h.Set("Content-Type", map[string]string{"mp4": "video/mp4", "webm": "video/webm", "jpg": "image/jpeg"}[f[2]])
		h.Set("X-Content-Type-Options", "nosniff")
		h.Set("Content-Security-Policy", "default-src 'none'; media-src 'self'")
		h.Set("Cache-Control", "public, max-age=3600")
		if f[1] == "testtestte" { // the clip on the test page
			http.ServeFileFS(w, r, testClip, "clip/test."+f[2])
			return
		}
		file, err := os.Open(s.vid.path(f[1], f[2]))
		if err != nil {
			h.Del("Cache-Control")
			s.notFound(w, r)
			return
		}
		defer file.Close()
		fi, err := file.Stat()
		if err != nil {
			s.fail(w, r, err)
			return
		}
		http.ServeContent(w, r, "", fi.ModTime(), file)
	})

	// show lists videos: everyone's, or those of one member.
	show := func(w http.ResponseWriter, r *http.Request, title, notice string, mine bool, where string, args ...any) error {
		var n int64
		if err := s.st.db.QueryRow(`SELECT count(*) FROM videos JOIN users ON users.id=owner_id `+where, args...).Scan(&n); err != nil {
			return err
		}
		cur, prev, after := pager(r, n, videosPerPage)
		vs, err := s.st.videos(where+` ORDER BY videos.created DESC, videos.id LIMIT ? OFFSET ?`, append(args, videosPerPage, (cur-1)*videosPerPage)...)
		if err != nil {
			return err
		}
		s.render(w, r, 200, "videos", page{Title: title, Notice: notice, Images: hostedCSP,
			D: map[string]any{"Videos": vs, "Mine": mine, "Q": strings.TrimSpace(r.FormValue("q")), "Prev": prev, "Next": after}})
		return nil
	}
	m.HandleFunc("GET /{$}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		q := strings.TrimSpace(r.FormValue("q"))
		title := "Newest videos"
		if q != "" {
			title = "Videos about " + clip(q, 60)
		}
		like := "%" + strings.NewReplacer(`\`, `\\`, `%`, `\%`, `_`, `\_`).Replace(q) + "%"
		return show(w, r, title, "", false, `WHERE state='ready' AND banned=0 AND (title LIKE ?1 ESCAPE '\' OR about LIKE ?1 ESCAPE '\' OR username LIKE ?1 ESCAPE '\')`, like)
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
		return show(w, r, "Videos by "+u.Username, "", false, `WHERE state='ready' AND banned=0 AND owner_id=?`, u.ID)
	}))
	m.HandleFunc("GET /mine", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		return show(w, r, "My videos", "", true, `WHERE owner_id=?`, u.ID)
	})))
	m.HandleFunc("GET /test", func(w http.ResponseWriter, r *http.Request) {
		s.render(w, r, 200, "videotest", page{Title: "Playback test", Images: hostedCSP, D: player("/testtestte", "auto")})
	})

	m.HandleFunc("GET /v/{id}", s.get(func(w http.ResponseWriter, r *http.Request) error {
		vs, err := s.st.videos(`WHERE videos.id=?`, r.PathValue("id"))
		if err != nil {
			return err
		}
		u := s.user(r)
		if len(vs) == 0 || !vs[0].Ready() && (u == nil || u.ID != vs[0].OwnerID && !u.Mod()) {
			s.notFound(w, r)
			return nil
		}
		v := vs[0]
		d := map[string]any{"V": v, "Mine": u != nil && (u.ID == v.OwnerID || u.Mod())}
		if v.Ready() {
			d["Player"] = player("/"+v.ID, "metadata")
			// The crawler of search.hi, which has no address, is not a viewer.
			if r.RemoteAddr != "" && s.lim.allow("view "+v.ID+" "+ip(r), 1, time.Hour) {
				if _, err := s.st.db.Exec(`UPDATE videos SET views=views+1 WHERE id=?`, v.ID); err != nil {
					return err
				}
			}
		} else if v.State == "wait" {
			var ahead int64
			if err := s.st.db.QueryRow(`SELECT count(*) FROM videos WHERE state='wait' AND (created,id)<(?,?)`, v.Created, v.ID).Scan(&ahead); err != nil {
				return err
			}
			d["Ahead"] = ahead
		}
		s.render(w, r, 200, "video", page{Title: v.Title, User: u, Images: hostedCSP, Refresh: v.State == "wait", D: d})
		return nil
	}))

	form := func(w http.ResponseWriter, r *http.Request, u *User, status int, problem string) {
		if problem == "" && s.vid.conv == nil {
			problem = "Videos cannot be converted at the moment, because ffmpeg is missing on the central server."
		}
		s.render(w, r, status, "upload", page{Title: "Upload a video", User: u, Problem: problem,
			D: map[string]any{"MaxMB": maxVideoFile >> 20, "Minutes": int(maxVideoTime.Minutes()), "Max": maxUserVideos, "Out": maxVideoSize / 1000000}})
	}
	m.HandleFunc("GET /upload", s.get(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		form(w, r, u, 200, "")
		return nil
	})))
	m.HandleFunc("POST /upload", func(w http.ResponseWriter, r *http.Request) {
		u := s.user(r)
		if u == nil {
			io.CopyN(io.Discard, r.Body, 100<<20) // browsers show no answer before they have sent everything
			s.message(w, 403, videoSite, "Please log in", "You have been logged out. Log in and upload the video again.")
			return
		}
		id, err := s.receiveVideo(w, r, u)
		if e := errUser(""); errors.As(err, &e) {
			io.Copy(io.Discard, r.Body)
			form(w, r, u, 400, string(e))
		} else if err != nil {
			s.fail(w, r, err)
		} else {
			redirect(w, "/v/"+id)
		}
	})
	m.HandleFunc("POST /delete", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		vs, err := s.st.videos(`WHERE videos.id=?`, r.FormValue("id"))
		if err != nil {
			return err
		}
		if len(vs) == 0 || vs[0].OwnerID != u.ID && !u.Mod() {
			return errUser("You cannot delete that video.")
		}
		v := vs[0]
		if _, err := s.st.db.Exec(`DELETE FROM videos WHERE id=?`, v.ID); err != nil {
			return err
		}
		s.vid.remove(v.ID)
		if v.OwnerID != u.ID {
			s.st.Audit(u, "Deleted video "+v.ID+" of "+v.Owner+" ("+v.Title+").")
		}
		return show(w, r, "My videos", "The video was deleted.", true, `WHERE owner_id=?`, u.ID)
	})))
	return m
}

// receiveVideo stores an upload straight on disk and queues it. The form sends its
// text fields before the file, so they are checked before anything large arrives.
func (s *Server) receiveVideo(w http.ResponseWriter, r *http.Request, u *User) (string, error) {
	if s.vid.conv == nil {
		return "", errUser("Videos cannot be converted at the moment, because ffmpeg is missing on the central server.")
	}
	tooBig := errUser(fmt.Sprintf("That file is larger than %d MB.", maxVideoFile>>20))
	if r.ContentLength > maxVideoFile+1<<20 {
		return "", tooBig
	}
	s.vid.mu.Lock()
	busy := s.vid.uploading[u.ID]
	s.vid.uploading[u.ID] = true
	count := len(s.vid.uploading)
	s.vid.mu.Unlock()
	if busy {
		return "", errUser("You are already uploading a video. Wait until it has finished.")
	}
	defer func() {
		s.vid.mu.Lock()
		delete(s.vid.uploading, u.ID)
		s.vid.mu.Unlock()
	}()
	if s.vid.free() < keepFree+int64(count)*maxVideoFile {
		return "", errUser("The server has no room for more videos. Please tell the administrator.")
	}
	if err := s.st.room(); err != nil {
		return "", err
	}
	http.NewResponseController(w).SetReadDeadline(time.Now().Add(2 * time.Hour))
	mr, err := r.MultipartReader()
	if err != nil {
		return "", errUser("Choose a video first.")
	}
	text := map[string]string{}
	var part *multipart.Part
	for {
		if part, err = mr.NextPart(); err != nil {
			return "", errUser("Choose a video first.")
		}
		if part.FormName() == "file" {
			break
		}
		b, err := io.ReadAll(io.LimitReader(part, 16<<10))
		if err != nil {
			return "", err
		}
		text[part.FormName()] = strings.TrimSpace(strings.ReplaceAll(string(b), "\r\n", "\n"))
	}
	if c, err := r.Cookie("csrf"); err != nil || len(c.Value) != 64 || subtle.ConstantTimeCompare([]byte(c.Value), []byte(text["csrf"])) != 1 {
		return "", errUser("The form has expired. Please try again.")
	}
	title, about := strings.Join(strings.Fields(text["title"]), " "), text["about"]
	if title == "" {
		name := filepath.Base(part.FileName())
		title = clip(strings.TrimSuffix(name, filepath.Ext(name)), 100)
	}
	if title == "" || title == "." || !utf8.ValidString(title+about) {
		return "", errUser("Give the video a title and choose a file.")
	}
	if utf8.RuneCountInString(title) > 100 || utf8.RuneCountInString(about) > 1000 {
		return "", errUser("The title can have 100 characters and the description 1000.")
	}
	var n, waiting int64
	if err := s.st.db.QueryRow(`SELECT count(*),coalesce(sum(state='wait'),0) FROM videos WHERE owner_id=?`, u.ID).Scan(&n, &waiting); err != nil {
		return "", err
	}
	if n >= maxUserVideos {
		return "", errUser(fmt.Sprintf("You already have %d videos. Delete one first.", maxUserVideos))
	}
	if waiting >= maxWaiting {
		return "", errUser("Wait until your other videos have been converted.")
	}
	if !s.lim.allow("video "+u.Username, 10, time.Hour) {
		return "", errUser("You are uploading too quickly. Wait an hour.")
	}

	id := newImageID()
	tmp := s.vid.path(id, "part")
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0o600)
	if err != nil {
		return "", err
	}
	defer os.Remove(tmp) // gone already if all went well
	size, err := io.Copy(f, io.LimitReader(part, maxVideoFile+1))
	if e := f.Close(); err == nil {
		err = e
	}
	if err != nil {
		return "", err
	}
	if size > maxVideoFile {
		return "", tooBig
	}
	if size == 0 {
		return "", errUser("Choose a video first.")
	}
	if err := os.Rename(tmp, s.vid.path(id, "in")); err != nil {
		return "", err
	}
	if _, err := s.st.db.Exec(`INSERT INTO videos(id,owner_id,title,about,was,created) VALUES(?,?,?,?,?,?)`, id, u.ID, title, about, size, now()); err != nil {
		s.vid.remove(id)
		return "", err
	}
	select {
	case s.vid.wake <- struct{}{}:
	default:
	}
	return id, nil
}
