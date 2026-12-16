// hi-server is the central server of the hi network.
package main

import (
	"context"
	"crypto/tls"
	"errors"
	"flag"
	"log"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"hi/internal/server"
)

func main() {
	addr := flag.String("listen", ":8477", "address to listen on")
	cert := flag.String("cert", "/etc/hi/server.pem", "server certificate")
	key := flag.String("key", "/etc/hi/server-key.pem", "server private key")
	data := flag.String("data", "/var/lib/hi", "data directory")
	flag.Parse()
	log.SetFlags(0) // journald adds timestamps

	pair, err := tls.LoadX509KeyPair(*cert, *key)
	if err != nil {
		log.Fatalf("certificate: %v", err)
	}
	if err := os.MkdirAll(*data, 0o700); err != nil {
		log.Fatal(err)
	}
	st, err := server.OpenStore(filepath.Join(*data, "hi.db"))
	if err != nil {
		log.Fatalf("database: %v", err)
	}
	s, err := server.New(st)
	if err != nil {
		log.Fatal(err)
	}
	h := s.HTTPServer(*addr, pair)
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	go func() {
		<-ctx.Done()
		c, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		h.Shutdown(c)
	}()
	log.Printf("hi central server listening on %s", *addr)
	if err := h.ListenAndServeTLS("", ""); !errors.Is(err, http.ErrServerClosed) {
		log.Fatal(err)
	}
}
