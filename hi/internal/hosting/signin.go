package hosting

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strings"
	"time"

	"hi/internal/proto"
)

// Logging in to JavaScript pages with an account of accounts.hi. The steps are
// described in internal/server/signin.go.

const (
	signInPath   = "/.hi/signin" // answered by hi-host itself
	userCookie   = "hi_user"
	signInCookie = "hi_signin"
	userLife     = 7 * 24 * time.Hour
	signInLife   = 15 * time.Minute
)

// signed is the content of both cookies. Only this site can make it.
type signed struct {
	Kind     string `json:"k"`
	Host     string `json:"h"`
	Expires  int64  `json:"e"`
	ID       string `json:"i,omitempty"`
	Name     string `json:"n,omitempty"`
	State    string `json:"s,omitempty"`
	Verifier string `json:"v,omitempty"`
	To       string `json:"t,omitempty"`
}

func mac(key []byte, text string) string {
	h := hmac.New(sha256.New, key)
	h.Write([]byte(text))
	return base64.RawURLEncoding.EncodeToString(h.Sum(nil))
}

func setSigned(h http.Header, key []byte, r *http.Request, v signed, life time.Duration) {
	v.Host, v.Expires = strings.ToLower(hostOf(r)), time.Now().Add(life).Unix()
	b, _ := json.Marshal(v)
	text := base64.RawURLEncoding.EncodeToString(b)
	setCookie(h, v.Kind, text+"."+mac(key, text), int(life/time.Second))
}

func setCookie(h http.Header, name, value string, age int) {
	c := http.Cookie{Name: name, Value: value, Path: "/", MaxAge: age, HttpOnly: true, SameSite: http.SameSiteLaxMode}
	h.Add("Set-Cookie", c.String())
}

func getSigned(key []byte, r *http.Request, kind string) (signed, bool) {
	var v signed
	c, err := r.Cookie(kind)
	if err != nil {
		return v, false
	}
	text, sum, _ := strings.Cut(c.Value, ".")
	if !hmac.Equal([]byte(sum), []byte(mac(key, text))) {
		return v, false
	}
	b, err := base64.RawURLEncoding.DecodeString(text)
	if err != nil || json.Unmarshal(b, &v) != nil {
		return v, false
	}
	return v, v.Kind == kind && v.Host == strings.ToLower(hostOf(r)) && time.Now().Unix() < v.Expires
}

// startSignIn returns the address of accounts.hi that asks the visitor.
func startSignIn(h http.Header, key []byte, r *http.Request, to string) (string, error) {
	if !fromHi(r) {
		return "", errors.New("logging in with a hi account needs the hi domain of this site. Open it as hi://... in the hi browser, not by its port")
	}
	v := signed{Kind: signInCookie, State: randomID(), Verifier: randomID(), To: to}
	setSigned(h, key, r, v, signInLife)
	sum := sha256.Sum256([]byte(v.Verifier))
	host := strings.ToLower(hostOf(r))
	return "hi://accounts.hi/signin?" + url.Values{
		"client_id": {host}, "redirect_uri": {"hi://" + host + signInPath}, "state": {v.State},
		"code_challenge": {base64.RawURLEncoding.EncodeToString(sum[:])}, "code_challenge_method": {"S256"},
	}.Encode(), nil
}

// askServer exchanges a code for the account. Tests replace it.
var askServer = func(form url.Values) (proto.SignedIn, error) {
	var who proto.SignedIn
	tc, err := proto.ClientTLS(proto.DefaultServer)
	if err != nil {
		return who, err
	}
	c := &http.Client{Timeout: 15 * time.Second, Transport: &http.Transport{TLSClientConfig: tc, DisableKeepAlives: true}}
	res, err := c.PostForm("https://"+proto.DefaultServer+proto.APIPrefix+"signin", form)
	if err != nil {
		return who, fmt.Errorf("cannot reach the central server: %w", err)
	}
	defer res.Body.Close()
	body := io.LimitReader(res.Body, 64<<10)
	if res.StatusCode != 200 {
		var e proto.Error
		if json.NewDecoder(body).Decode(&e) != nil || e.Error == "" {
			e.Error = "the central server answered " + res.Status
		}
		return who, errors.New(e.Error)
	}
	if err = json.NewDecoder(body).Decode(&who); err == nil && (who.ID == "" || who.Username == "") {
		err = errors.New("the central server did not name an account")
	}
	return who, err
}

// finishSignIn answers signInPath, where accounts.hi sends the visitor back to.
func (s *site) finishSignIn(w *response, r *http.Request) {
	fail := func(status int, why string) {
		w.reason = why
		w.page = "<html>\r\n<head><title>Log in</title></head>\r\n<body>\r\n<center><h1>You are not logged in</h1>" +
			"<p>The login was cancelled or took too long.</p><p><a href=\"/\">Back to the site</a></p></center>\r\n<hr><center>hi-host</center>\r\n</body>\r\n</html>\r\n"
		w.pageType = "text/html; charset=utf-8"
		w.WriteHeader(status)
	}
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Referrer-Policy", "no-referrer")
	key, err := s.data.key()
	if err != nil {
		fail(500, err.Error())
		return
	}
	q := r.URL.Query()
	v, ok := getSigned(key, r, signInCookie)
	if !ok || !hmac.Equal([]byte(v.State), []byte(q.Get("state"))) {
		fail(400, "this login was not started here, or too long ago")
		return
	}
	setCookie(w.Header(), signInCookie, "", -1)
	if q.Get("code") == "" {
		fail(403, "the visitor did not agree to log in")
		return
	}
	who, err := askServer(url.Values{"code": {q.Get("code")}, "client_id": {v.Host}, "code_verifier": {v.Verifier}})
	if err != nil {
		fail(502, err.Error())
		return
	}
	w.user = who.Username
	setSigned(w.Header(), key, r, signed{Kind: userCookie, ID: who.ID, Name: who.Username}, userLife)
	w.Header().Set("Location", v.To)
	w.WriteHeader(http.StatusSeeOther)
}

// localPath keeps redirects after a login on this site.
func localPath(to string) bool {
	return strings.HasPrefix(to, "/") && !strings.HasPrefix(to, "//") && !strings.ContainsAny(to, "\\\r\n\t")
}
