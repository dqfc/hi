// hi-server is the central server of the hi network.
//
// It is portable: the certificate, key, database and log all live in the folder
// that holds the program, and nothing is written anywhere else.
package main

import (
	"context"
	"crypto/tls"
	"errors"
	"flag"
	"io"
	"log"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"sync"
	"syscall"
	"time"

	"hi/internal/server"
)

func main() {
	exe, err := os.Executable()
	if err != nil {
		log.Fatal(err)
	}
	if exe, err = filepath.EvalSymlinks(exe); err != nil {
		log.Fatal(err)
	}
	home := filepath.Dir(exe)
	addr := flag.String("listen", ":8477", "address to listen on")
	cert := flag.String("cert", filepath.Join(home, "server.pem"), "server certificate")
	key := flag.String("key", filepath.Join(home, "server-key.pem"), "server private key")
	data := flag.String("data", filepath.Join(home, "data"), "folder for the database and log")
	maxMB := flag.Int64("max-db", 200, "stop accepting sign-ups, domains and posts when the database reaches this many MB")
	maxIx := flag.Int64("max-index", 50, "largest size of the search index in MB")
	maxIm := flag.Int64("max-images", 2000, "largest size of all pictures on img.hi together in MB")
	maxVid := flag.Int64("max-videos", 4000, "largest size of all videos on hosehbo.hi together in MB")
	flag.Parse()

	pair, err := tls.LoadX509KeyPair(*cert, *key)
	if err != nil {
		log.Fatalf("certificate: %v", err)
	}
	if err := os.MkdirAll(*data, 0o700); err != nil {
		log.Fatal(err)
	}
	lf, err := openLog(filepath.Join(*data, "hi.log"))
	if err != nil {
		log.Fatal(err)
	}
	// Once logging works, stderr gets a copy only if someone is watching.
	if fi, err := os.Stderr.Stat(); err == nil && fi.Mode()&os.ModeCharDevice != 0 {
		log.SetOutput(io.MultiWriter(os.Stderr, lf))
	} else {
		log.SetOutput(lf)
	}
	st, err := server.OpenStore(filepath.Join(*data, "hi.db"), *maxMB<<20)
	if err != nil {
		log.Fatalf("database: %v", err)
	}
	ix, err := server.OpenIndex(filepath.Join(*data, "search.db"), *maxIx<<20)
	if err != nil {
		log.Fatalf("search index: %v", err)
	}
	im, err := server.OpenImages(filepath.Join(*data, "img"), *maxIm<<20)
	if err != nil {
		log.Fatalf("image folder: %v", err)
	}
	vid, err := server.OpenVideos(filepath.Join(*data, "video"), home, *maxVid<<20)
	if err != nil {
		log.Fatalf("video folder: %v", err)
	}
	s, err := server.New(st, ix, im, vid)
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
		os.Stderr.WriteString(err.Error() + "\n")
		log.Fatal(err)
	}
}

// logFile keeps at most two files of maxLog bytes: the current and the previous.
type logFile struct {
	mu   sync.Mutex
	path string
	f    *os.File
	size int64
}

const maxLog = 1 << 20

func openLog(path string) (*logFile, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		return nil, err
	}
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	return &logFile{path: path, f: f, size: st.Size()}, nil
}

func (l *logFile) Write(p []byte) (int, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.size+int64(len(p)) > maxLog {
		l.f.Close()
		os.Rename(l.path, l.path+".old")
		f, err := os.OpenFile(l.path, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o600)
		if err != nil {
			return 0, err
		}
		l.f, l.size = f, 0
	}
	n, err := l.f.Write(p)
	l.size += int64(n)
	return n, err
}
