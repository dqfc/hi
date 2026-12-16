// hi-keygen creates the hi certificate authority and the central server's key.
//
//	go run ./cmd/hi-keygen -secrets ../secrets -ip 64.181.238.236
//
// If the authority already exists it is reused and only the server certificate
// is reissued, so apps and browsers already shipped keep working.
package main

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"flag"
	"log"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"time"
)

func must[T any](v T, err error) T {
	if err != nil {
		log.Fatal(err)
	}
	return v
}

func write(path, kind string, der []byte, mode os.FileMode) {
	b := pem.EncodeToMemory(&pem.Block{Type: kind, Bytes: der})
	if err := os.WriteFile(path, b, mode); err != nil {
		log.Fatal(err)
	}
}

func read(path string) []byte {
	p, _ := pem.Decode(must(os.ReadFile(path)))
	if p == nil {
		log.Fatalf("%s is not PEM", path)
	}
	return p.Bytes
}

func serial() *big.Int { return must(rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 120))) }

func main() {
	dir := flag.String("secrets", "../secrets", "where private keys are kept")
	pub := flag.String("pub", "internal/proto/ca.pem", "where the public CA certificate is embedded from")
	ip := flag.String("ip", "64.181.238.236", "address of the central server")
	flag.Parse()
	addr := net.ParseIP(*ip).To4()
	if addr == nil {
		log.Fatal("-ip must be an IPv4 address")
	}
	if err := os.MkdirAll(*dir, 0o700); err != nil {
		log.Fatal(err)
	}
	caCrt, caKey := filepath.Join(*dir, "ca.pem"), filepath.Join(*dir, "ca-key.pem")
	now := time.Now().Add(-24 * time.Hour)
	if _, err := os.Stat(caKey); os.IsNotExist(err) {
		key := must(ecdsa.GenerateKey(elliptic.P256(), rand.Reader))
		mask := net.CIDRMask(32, 32)
		t := &x509.Certificate{
			SerialNumber: serial(), Subject: pkix.Name{CommonName: "hi network root"},
			NotBefore: now, NotAfter: now.AddDate(20, 0, 0),
			IsCA: true, BasicConstraintsValid: true, MaxPathLenZero: true,
			KeyUsage: x509.KeyUsageCertSign | x509.KeyUsageCRLSign,
			// Browsers are told to trust this authority, so it must be unable to
			// vouch for anything except the central server itself.
			PermittedDNSDomainsCritical: true,
			PermittedDNSDomains:         []string{"localhost"},
			PermittedIPRanges:           []*net.IPNet{{IP: addr, Mask: mask}, {IP: net.IPv4(127, 0, 0, 1).To4(), Mask: mask}},
		}
		write(caCrt, "CERTIFICATE", must(x509.CreateCertificate(rand.Reader, t, t, &key.PublicKey, key)), 0o644)
		write(caKey, "EC PRIVATE KEY", must(x509.MarshalECPrivateKey(key)), 0o600)
		log.Print("created a new authority")
	}
	ca := must(x509.ParseCertificate(read(caCrt)))
	ck := must(x509.ParseECPrivateKey(read(caKey)))
	key := must(ecdsa.GenerateKey(elliptic.P256(), rand.Reader))
	t := &x509.Certificate{
		SerialNumber: serial(), Subject: pkix.Name{CommonName: "hi central server"},
		NotBefore: now, NotAfter: now.AddDate(10, 0, 0),
		KeyUsage: x509.KeyUsageDigitalSignature, ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		BasicConstraintsValid: true,
		DNSNames:              []string{"localhost"}, IPAddresses: []net.IP{addr, net.IPv4(127, 0, 0, 1).To4()},
	}
	write(filepath.Join(*dir, "server.pem"), "CERTIFICATE", must(x509.CreateCertificate(rand.Reader, t, ca, &key.PublicKey, ck)), 0o644)
	write(filepath.Join(*dir, "server-key.pem"), "EC PRIVATE KEY", must(x509.MarshalECPrivateKey(key)), 0o600)
	if err := os.WriteFile(*pub, must(os.ReadFile(caCrt)), 0o644); err != nil {
		log.Fatal(err)
	}
	log.Printf("wrote server certificate for %s", addr)
}
