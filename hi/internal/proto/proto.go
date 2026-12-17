// Package proto holds what the central server and the proxy app must agree on.
//
// hi:// is HTTP/1.1 carried over TLS to one central server:
//
//   - Browsers send ordinary HTTP proxy requests ("GET http://hello.hi/ ...").
//   - Proxy apps send "GET /_hi/tunnel" with "Upgrade: hi-tunnel" and a bearer
//     token. After the 101 both sides speak yamux. The app opens one control
//     stream and sends a TunnelSet line whenever its domains change; the server
//     answers each with a TunnelReply line. The server opens one stream per HTTP
//     connection, starting with a line naming the domain, then raw HTTP/1.1.
package proto

import (
	"bufio"
	"crypto/tls"
	"crypto/x509"
	_ "embed"
	"errors"
	"io"
	"net"
	"regexp"
	"slices"
	"strings"
	"sync/atomic"
)

const (
	DefaultServer = "64.181.238.236:8477"
	UpgradeName   = "hi-tunnel"
	APIPrefix     = "/_hi/"
)

// DefaultTLDs are the endings a new central server starts with. After that the
// administrator manages the list; proxy apps and browsers fetch it.
var DefaultTLDs = []string{"hi", "wd", "qqq"}

var tlds atomic.Pointer[[]string]

func init() { SetTLDs(DefaultTLDs) }

// TLDs returns the endings currently in use.
func TLDs() []string { return *tlds.Load() }

func SetTLDs(l []string) {
	if len(l) > 0 {
		l = slices.Clone(l)
		tlds.Store(&l)
	}
}

// TLDText is the list as it reads in a sentence: ".hi, .wd or .qqq".
func TLDText() string {
	l := TLDs()
	if len(l) == 1 {
		return "." + l[0]
	}
	return "." + strings.Join(l[:len(l)-1], ", .") + " or ." + l[len(l)-1]
}

// Endings of the public internet, from data.iana.org. They must never become hi
// endings: every browser would then send those sites to the central server. The
// browser checks against the same file.
//
//go:embed iana-tlds.txt
var ianaTLDs string

var (
	tldRE      = regexp.MustCompile(`^[a-z][a-z0-9]{0,15}$`)
	specialTLD = []string{"local", "localhost", "onion", "internal", "test", "invalid", "example", "home", "corp", "lan", "mail", "arpa", "alt"}
)

// CheckTLD says whether an ending may be added to the hi network.
func CheckTLD(t string) error {
	if !tldRE.MatchString(t) {
		return errors.New("an ending is 1 to 16 letters and digits, starting with a letter")
	}
	if slices.Contains(specialTLD, t) || slices.Contains(strings.Fields(ianaTLDs), t) {
		return errors.New("." + t + " belongs to the normal internet and cannot be used")
	}
	return nil
}

type TLDList struct {
	TLDs []string `json:"tlds"`
}

// CAPEM is the public certificate of the authority that signs the central
// server. cmd/hi-keygen writes it. Its private key is never in the source tree.
//
//go:embed ca.pem
var CAPEM []byte

type TunnelSet struct {
	Domains []string `json:"domains"`
}

// TunnelReply maps each requested domain to "" when live, or to a reason.
type TunnelReply struct {
	Results map[string]string `json:"results"`
	TLDs    []string          `json:"tlds,omitempty"`
}

type LinkStart struct {
	Code string `json:"code"`
	Poll string `json:"poll"`
	URL  string `json:"url"`
}

type LinkPoll struct {
	Status   string `json:"status"` // pending, linked, expired
	Token    string `json:"token,omitempty"`
	Username string `json:"username,omitempty"`
}

type Check struct {
	Domain    string `json:"domain"`
	Available bool   `json:"available"`
	Yours     bool   `json:"yours"`
	Reason    string `json:"reason,omitempty"`
}

type Me struct {
	Username string   `json:"username"`
	Domains  []string `json:"domains"`
}

// SignedIn tells a site who logged in with a hi account. The ID never changes.
type SignedIn struct {
	ID       string `json:"id"`
	Username string `json:"username"`
}

type Error struct {
	Error string `json:"error"`
}

var label = regexp.MustCompile(`^[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?$`)

// IsHiHost reports whether host is under one of our TLDs.
func IsHiHost(host string) bool {
	i := strings.LastIndexByte(host, '.')
	return i >= 0 && slices.Contains(TLDs(), host[i+1:])
}

// CleanHost lowercases a host and strips any port and trailing dot.
func CleanHost(h string) string {
	if x, _, err := net.SplitHostPort(h); err == nil {
		h = x
	}
	return strings.TrimSuffix(strings.ToLower(strings.TrimSpace(h)), ".")
}

// ParseDomain validates a registrable name such as hello.hi. It accepts a
// pasted hi:// address too.
func ParseDomain(s string) (string, error) {
	s, err := ParseName(s)
	if err == nil && !IsHiHost(s) {
		return "", errors.New("the name must end in " + TLDText())
	}
	return s, err
}

// ParseName checks the form of a name but not its ending. Proxy apps use it, so
// that the central server alone decides which endings exist.
func ParseName(s string) (string, error) {
	s = strings.ToLower(strings.TrimSpace(s))
	s = strings.TrimSuffix(strings.TrimPrefix(s, "hi://"), "/")
	if !strings.Contains(s, ".") {
		return "", errors.New("write the whole name, for example hello.hi")
	}
	i := strings.IndexByte(s, '.')
	if i != strings.LastIndexByte(s, '.') {
		return "", errors.New("subdomains are not supported")
	}
	if !label.MatchString(s[:i]) || !tldRE.MatchString(s[i+1:]) {
		return "", errors.New("use only letters, digits and inner hyphens, up to 63 characters")
	}
	return s, nil
}

// ClientTLS trusts the hi authority and nothing else.
func ClientTLS(addr string) (*tls.Config, error) {
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(CAPEM) {
		return nil, errors.New("the embedded hi certificate is invalid")
	}
	host, _, err := net.SplitHostPort(addr)
	if err != nil {
		return nil, err
	}
	return &tls.Config{RootCAs: pool, ServerName: host, MinVersion: tls.VersionTLS12}, nil
}

// BufConn is a connection whose first bytes may already sit in a reader.
type BufConn struct {
	net.Conn
	R *bufio.Reader
}

func (c BufConn) Read(p []byte) (int, error) { return c.R.Read(p) }

// ReadLine reads a short newline-terminated line a byte at a time, so that
// nothing after the newline is consumed.
func ReadLine(r io.Reader, max int) (string, error) {
	var out []byte
	b := make([]byte, 1)
	for len(out) < max {
		if _, err := io.ReadFull(r, b); err != nil {
			return "", err
		}
		if b[0] == '\n' {
			return string(out), nil
		}
		out = append(out, b[0])
	}
	return "", errors.New("line too long")
}
