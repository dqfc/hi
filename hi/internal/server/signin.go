package server

import (
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"net/http"
	"net/url"
	"regexp"
	"strconv"
	"strings"
	"time"

	"hi/internal/proto"
)

// Sign-in with a hi account for any site on the hi network. It is a small part of
// OAuth 2 with PKCE, without registration, secrets or access tokens:
//
//  1. The site sends the browser to hi://accounts.hi/signin with
//     client_id       its own domain, such as hello.hi
//     redirect_uri    an address on that domain
//     state           a random text, which it also keeps in a cookie
//     code_challenge  base64url(sha256(verifier)), where verifier is another one
//  2. If the person agrees, the browser returns to redirect_uri with code and state.
//  3. The site's program sends code, client_id and code_verifier with
//     POST /_hi/signin to the central server and gets proto.SignedIn.
//
// A domain needs no secret, because the central server itself routes it: the code
// can only arrive at the site that the person was asked about.

var challengeRE = regexp.MustCompile(`^[A-Za-z0-9_-]{43}$`)

// signInRequest checks what a site asks for. It returns the domain, its owner and
// the address to return to, with state but without a code.
func (s *Server) signInRequest(r *http.Request) (*Domain, *url.URL, error) {
	bad := func(what string) (*Domain, *url.URL, error) {
		return nil, nil, errUser("The site asked for a sign-in in a wrong way: " + what)
	}
	name, err := proto.ParseDomain(r.FormValue("client_id"))
	if err != nil || builtin[name] {
		return bad("client_id must be its own domain.")
	}
	d, err := s.st.Domain(name)
	if err != nil {
		return nil, nil, err
	}
	if d == nil || d.Suspended {
		return bad("the domain " + name + " is not registered or suspended.")
	}
	u, err := url.Parse(r.FormValue("redirect_uri"))
	if err != nil || u.Scheme != "hi" && u.Scheme != "http" || u.User != nil || u.Opaque != "" || u.Port() != "" ||
		proto.CleanHost(u.Host) != name || strings.ContainsAny(r.FormValue("redirect_uri"), "\\#\r\n") {
		return bad("redirect_uri must be an address on " + name + ".")
	}
	state := r.FormValue("state")
	if len(state) < 16 || len(state) > 200 {
		return bad("state must be 16 to 200 characters long.")
	}
	if !challengeRE.MatchString(r.FormValue("code_challenge")) {
		return bad("code_challenge is missing or not made with SHA-256.")
	}
	if m := r.FormValue("code_challenge_method"); m != "" && m != "S256" {
		return bad("code_challenge_method must be S256.")
	}
	to := &url.URL{Scheme: "hi", Host: name, Path: "/" + strings.TrimLeft(u.Path, "/")}
	q := u.Query()
	q.Set("state", state)
	to.RawQuery = q.Encode()
	return d, to, nil
}

func (s *Server) signInRoutes(m *http.ServeMux) {
	m.HandleFunc("GET /signin", s.get(func(w http.ResponseWriter, r *http.Request) error {
		// Before asking for a password, so that nobody types one for a broken request.
		d, to, err := s.signInRequest(r)
		if err != nil {
			return err
		}
		return s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
			no := *to
			q := no.Query()
			q.Set("error", "access_denied")
			no.RawQuery = q.Encode()
			s.render(w, r, 200, "signin", page{Title: "Log in to " + d.Name, User: u, D: map[string]string{
				"Site": d.Name, "Owner": d.Owner, "Back": r.FormValue("redirect_uri"), "State": r.FormValue("state"),
				"Challenge": r.FormValue("code_challenge"), "No": "http://" + strings.TrimPrefix(no.String(), "hi://")}})
			return nil
		})(w, r)
	}))
	m.HandleFunc("POST /signin", s.form(s.member(func(w http.ResponseWriter, r *http.Request, u *User) error {
		d, to, err := s.signInRequest(r)
		if err != nil {
			return err
		}
		if !s.lim.allow("signin "+u.Username, 60, 10*time.Minute) {
			return errSlow
		}
		code := randomToken()
		s.mu.Lock()
		s.prune()
		s.codes[hashToken(code)] = authCode{user: u.ID, site: d.Name, challenge: r.FormValue("code_challenge"), expires: time.Now().Add(2 * time.Minute)}
		s.mu.Unlock()
		q := to.Query()
		q.Set("code", code)
		to.RawQuery = q.Encode()
		redirect(w, to.String())
		return nil
	})))
}

// signInFinish answers the program of a site: whose code is this?
func (s *Server) signInFinish(w http.ResponseWriter, r *http.Request) {
	if !s.lim.allow("finish "+ip(r), 600, 10*time.Minute) {
		jsonError(w, 429, string(errSlow))
		return
	}
	key := hashToken(r.PostFormValue("code"))
	s.mu.Lock()
	s.prune()
	a, ok := s.codes[key]
	if ok && a.challenge != "" {
		delete(s.codes, key) // good for one try only
	}
	s.mu.Unlock()
	sum := sha256.Sum256([]byte(r.PostFormValue("code_verifier")))
	challenge := base64.RawURLEncoding.EncodeToString(sum[:])
	// Codes of the built-in sites have no challenge and are not valid here.
	if !ok || a.challenge == "" || a.site != proto.CleanHost(r.PostFormValue("client_id")) ||
		subtle.ConstantTimeCompare([]byte(challenge), []byte(a.challenge)) != 1 {
		jsonError(w, 400, "this sign-in has expired or belongs to another site")
		return
	}
	u, err := s.st.UserByID(a.user)
	if err != nil {
		jsonError(w, 500, "server error")
		return
	}
	if u == nil || u.Banned {
		jsonError(w, 403, "this account cannot be used")
		return
	}
	jsonOut(w, 200, proto.SignedIn{ID: strconv.FormatInt(u.ID, 10), Username: u.Username})
}
