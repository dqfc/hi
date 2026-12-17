package hosting

import (
	"bufio"
	"bytes"
	"crypto/md5"
	"crypto/sha1"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"errors"
	"fmt"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"

	"golang.org/x/crypto/bcrypt"
)

// Passwords and the Require, Order, Allow and Deny of .htaccess files.

// require is one Require line or a group of them.
type require struct {
	kind  string // all, any, none; granted, denied, valid-user, user, ip
	not   bool
	parts []*require
	users []string
	nets  []netip.Prefix
}

// hostRules are Order, Allow and Deny of Apache 2.2.
type hostRules struct {
	allowLast   bool // Order deny,allow
	allow, deny hostList
}

type hostList struct {
	all  bool
	nets []netip.Prefix
}

func (l hostList) has(ip netip.Addr) bool { return l.all || within(l.nets, ip) }

// within is false for a visitor whose address is not known.
func within(nets []netip.Prefix, ip netip.Addr) bool {
	return ip.IsValid() && slices.ContainsFunc(nets, func(n netip.Prefix) bool { return n.Contains(ip) })
}

// parseNet reads 10.1.2.3, 10.1.0.0/16, 10.1.0.0/255.255.0.0, 10.1 and IPv6.
func parseNet(s string) (netip.Prefix, bool) {
	if n, err := netip.ParsePrefix(s); err == nil {
		return n.Masked(), true
	}
	if a, err := netip.ParseAddr(s); err == nil {
		return netip.PrefixFrom(a, a.BitLen()), true
	}
	if a, m, ok := strings.Cut(s, "/"); ok {
		addr, err1 := netip.ParseAddr(a)
		mask, err2 := netip.ParseAddr(m)
		if err1 != nil || err2 != nil || !addr.Is4() || !mask.Is4() {
			return netip.Prefix{}, false
		}
		bits := 0
		for _, b := range mask.As4() {
			for ; b&0x80 != 0; b <<= 1 {
				bits++
			}
		}
		n := netip.PrefixFrom(addr, bits).Masked()
		var back [4]byte
		for i := range bits {
			back[i/8] |= 0x80 >> (i % 8)
		}
		return n, back == mask.As4()
	}
	if parts := strings.Split(strings.TrimSuffix(s, "."), "."); len(parts) < 4 {
		a, err := netip.ParseAddr(strings.Join(parts, ".") + strings.Repeat(".0", 4-len(parts)))
		if err == nil {
			return netip.PrefixFrom(a, 8*len(parts)), true
		}
	}
	return netip.Prefix{}, false
}

func (p *htParser) accessDirective(d string, args []string) error {
	s := p.cur
	if len(args) == 0 {
		return errors.New(d + " needs an argument")
	}
	lower := strings.ToLower(args[0])
	switch d {
	case "authtype":
		if lower != "basic" && lower != "none" {
			return errors.New("hi-host only supports AuthType Basic")
		}
		s.authType = &lower
		return nil
	case "authname":
		name := strings.Join(args, " ")
		s.authName = &name
		return nil
	case "authuserfile":
		s.authFile = &args[0]
		return nil
	case "satisfy":
		any := lower == "any"
		if !any && lower != "all" {
			return errors.New("Satisfy needs Any or All")
		}
		s.satisfyAny = &any
		return nil
	case "require":
		r := &require{}
		if lower == "not" && len(args) > 1 {
			r.not, args = true, args[1:]
			lower = strings.ToLower(args[0])
		}
		r.kind = lower
		rest := args[1:]
		switch lower {
		case "valid-user":
		case "all":
			if len(rest) != 1 || !strings.EqualFold(rest[0], "granted") && !strings.EqualFold(rest[0], "denied") {
				return errors.New("write Require all granted or Require all denied")
			}
			r.kind = strings.ToLower(rest[0])
		case "user":
			if r.users = rest; len(rest) == 0 {
				return errors.New("Require user needs a name")
			}
		case "local":
			r.kind, rest = "ip", []string{"127.0.0.0/8", "::1"}
			fallthrough
		case "ip":
			for _, a := range rest {
				n, ok := parseNet(a)
				if !ok {
					return errors.New("not an address: " + a)
				}
				r.nets = append(r.nets, n)
			}
			p.noteAddresses()
		default:
			return errors.New("hi-host does not support Require " + args[0])
		}
		if s.require == nil {
			s.require = &require{kind: "any"}
		}
		s.require.parts = append(s.require.parts, r)
		return nil
	}

	if s.hosts == nil {
		s.hosts = &hostRules{allowLast: true}
	}
	if d == "order" {
		switch strings.ReplaceAll(strings.ToLower(strings.Join(args, "")), " ", "") {
		case "deny,allow":
			s.hosts.allowLast = true
		case "allow,deny", "mutual-failure":
			s.hosts.allowLast = false
		default:
			return errors.New("write Order deny,allow or Order allow,deny")
		}
		return nil
	}
	if lower != "from" || len(args) < 2 {
		return errors.New(d + " needs from and who")
	}
	list := &s.hosts.allow
	if d == "deny" {
		list = &s.hosts.deny
	}
	for _, a := range args[1:] {
		n, ok := parseNet(a)
		switch {
		case strings.EqualFold(a, "all"):
			list.all = true
		case ok:
			list.nets = append(list.nets, n)
			p.noteAddresses()
		case d == "deny":
			return errors.New("hi-host cannot tell who " + a + " is")
		default:
			p.note("Allow from %s lets nobody in: hi-host does not look up names", a)
		}
	}
	return nil
}

func (p *htParser) noteAddresses() {
	const n = "rules about addresses cannot recognise visitors from the hi network, whose address is unknown"
	if !slices.Contains(p.h.notes, n) {
		p.h.notes = append(p.h.notes, n)
	}
}

func (h *hostRules) allows(ip netip.Addr) bool {
	if h == nil {
		return true
	}
	if h.allowLast {
		return !h.deny.has(ip) || h.allow.has(ip)
	}
	return h.allow.has(ip) && !h.deny.has(ip)
}

// allows says whether a visitor passes. With anyone set, every rule about users
// passes: it tells whether a password would help.
func (r *require) allows(ip netip.Addr, user string, anyone bool) bool {
	part := func(q *require) bool { return q.allows(ip, user, anyone) }
	var ok bool
	switch r.kind {
	case "any":
		// Lines with "not" can only take away, never let in.
		some := false
		for _, q := range r.parts {
			if q.not || q.kind == "none" {
				if !part(q) {
					return false
				}
			} else if part(q) {
				some = true
			}
		}
		return some
	case "all":
		return !slices.ContainsFunc(r.parts, func(q *require) bool { return !part(q) })
	case "none":
		return !slices.ContainsFunc(r.parts, part)
	case "granted":
		ok = true
	case "ip":
		ok = within(r.nets, ip)
	case "valid-user":
		ok = user != "" || anyone
	case "user":
		if anyone {
			return true
		}
		ok = user != "" && slices.Contains(r.users, user)
	}
	return ok != r.not
}

// check returns 0 if the visitor may open the file, or else the error, with the
// user who logged in, if any.
func (s *site) check(c *section, r *http.Request) (status int, user, why string, err error) {
	ip := clientAddr(r)
	hostOK := c.hosts.allows(ip)
	any := c.satisfyAny != nil && *c.satisfyAny && c.require != nil
	if !hostOK && !any {
		return 403, "", "Deny or Order in .htaccess forbids this", nil
	}
	if c.require == nil || any && hostOK || c.require.allows(ip, "", false) {
		return 0, "", "", nil
	}
	if !c.require.allows(ip, "", true) {
		return 403, "", "Require in .htaccess forbids this", nil
	}
	if c.authType == nil || *c.authType != "basic" || c.authFile == nil {
		return 500, "", "", errors.New(".htaccess asks for a user, but lacks AuthType Basic or AuthUserFile")
	}
	name, password, sent := r.BasicAuth()
	if !sent {
		return 401, "", "a password is needed", nil
	}
	ok, err := s.login(*c.authFile, name, password)
	if err != nil {
		return 500, "", "", err
	}
	if !ok {
		return 401, "", "wrong user or password: " + quote(name), nil
	}
	if !c.require.allows(ip, name, false) {
		return 401, name, "this user may not open it: " + quote(name), nil
	}
	return 0, name, "", nil
}

// known remembers passwords that were right, since checking them is slow on
// purpose and browsers send them with every picture.
var known sync.Map

func (s *site) login(file, user, password string) (bool, error) {
	if !filepath.IsAbs(file) {
		file = filepath.Join(s.dir, file)
	}
	b, err := os.ReadFile(file)
	if err != nil {
		return false, fmt.Errorf("AuthUserFile cannot be read: %w", err)
	}
	lines := bufio.NewScanner(bytes.NewReader(bytes.TrimPrefix(b, []byte("\ufeff"))))
	for lines.Scan() {
		name, hash, ok := strings.Cut(strings.TrimSpace(lines.Text()), ":")
		if !ok || name != user || name == "" || name[0] == '#' {
			continue
		}
		hash, _, _ = strings.Cut(hash, ":")
		key := sha256.Sum256([]byte(hash + "\x00" + password))
		if _, ok := known.Load(key); ok {
			return true, nil
		}
		ok, err := rightPassword(hash, password)
		if ok {
			known.Store(key, true)
		}
		return ok, err
	}
	return false, lines.Err()
}

func rightPassword(hash, password string) (bool, error) {
	same := func(a string) bool { return subtle.ConstantTimeCompare([]byte(a), []byte(hash)) == 1 }
	switch {
	case strings.HasPrefix(hash, "$2"):
		return bcrypt.CompareHashAndPassword([]byte(hash), []byte(password)) == nil, nil
	case strings.HasPrefix(hash, "$apr1$"):
		salt, _, _ := strings.Cut(hash[6:], "$")
		return same(apr1(password, salt)), nil
	case strings.HasPrefix(hash, "{SHA}"):
		sum := sha1.Sum([]byte(password))
		return same("{SHA}" + base64.StdEncoding.EncodeToString(sum[:])), nil
	}
	return false, errors.New("a password in AuthUserFile is of a kind hi-host does not know; make it with htpasswd -B")
}

// apr1 is the MD5 format that htpasswd writes unless told otherwise.
func apr1(password, salt string) string {
	if len(salt) > 8 {
		salt = salt[:8]
	}
	pw := []byte(password)
	alt := md5.Sum([]byte(password + salt + password))
	h := md5.New()
	h.Write([]byte(password + "$apr1$" + salt))
	for n := len(pw); n > 0; n -= 16 {
		h.Write(alt[:min(n, 16)])
	}
	for n := len(pw); n > 0; n >>= 1 {
		if n&1 != 0 {
			h.Write([]byte{0})
		} else {
			h.Write(pw[:1])
		}
	}
	sum := h.Sum(nil)
	for i := range 1000 {
		h.Reset()
		if i&1 != 0 {
			h.Write(pw)
		} else {
			h.Write(sum)
		}
		if i%3 != 0 {
			h.Write([]byte(salt))
		}
		if i%7 != 0 {
			h.Write(pw)
		}
		if i&1 != 0 {
			h.Write(sum)
		} else {
			h.Write(pw)
		}
		sum = h.Sum(nil)
	}
	const digits = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	out := []byte("$apr1$" + salt + "$")
	put := func(v uint32, n int) {
		for ; n > 0; n-- {
			out = append(out, digits[v&63])
			v >>= 6
		}
	}
	for i := range 5 {
		c := i + 12
		if i == 4 {
			c = 5
		}
		put(uint32(sum[i])<<16|uint32(sum[i+6])<<8|uint32(sum[c]), 4)
	}
	put(uint32(sum[11]), 2)
	return string(out)
}
