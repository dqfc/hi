// hi-proxy publishes ports on this computer as hi:// domains.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"os/signal"
	"runtime"
	"strconv"
	"syscall"
	"time"

	"hi/internal/proto"
	"hi/internal/proxyapp"
)

const usage = `hi-proxy publishes ports on this computer as hi:// domains.

  hi-proxy                      run, and open the control page
  hi-proxy run                  run without opening a browser
  hi-proxy open                 open the control page of a running hi-proxy
  hi-proxy link                 link this app to your hi account
  hi-proxy unlink               undo that
  hi-proxy check hello.hi       see whether a domain is available
  hi-proxy add 8821 hello.hi    claim a domain and forward it to a port
  hi-proxy remove hello.hi      stop forwarding (you keep the domain)
  hi-proxy release hello.hi     stop forwarding and give the domain up
  hi-proxy list                 show what is forwarded
  hi-proxy server HOST:PORT     use another central server

Changes made from the command line reach a running hi-proxy within seconds.

Options:
`

func openBrowser(u string) {
	var c *exec.Cmd
	if runtime.GOOS == "windows" {
		c = exec.Command("rundll32", "url.dll,FileProtocolHandler", u)
	} else {
		c = exec.Command("xdg-open", u)
	}
	if c.Start() == nil {
		go c.Wait()
	}
}

func main() {
	path, _ := proxyapp.DefaultPath()
	cfg := flag.String("config", path, "settings file")
	ui := flag.String("ui", "127.0.0.1:8478", "address of the control page")
	flag.Usage = func() {
		fmt.Fprint(os.Stderr, usage)
		flag.PrintDefaults()
	}
	flag.Parse()
	log.SetFlags(log.Ltime)
	if err := run(*cfg, *ui, flag.Args()); err != nil {
		fmt.Fprintln(os.Stderr, "hi-proxy:", err)
		if flag.NArg() == 0 && runtime.GOOS == "windows" {
			time.Sleep(10 * time.Second) // keep a double-clicked window readable
		}
		os.Exit(1)
	}
}

func run(cfg, ui string, args []string) error {
	s, err := proxyapp.OpenConfig(cfg)
	if err != nil {
		return err
	}
	c, _ := s.Watch()
	page := "http://" + ui + "/?key=" + c.UIKey
	cmd := ""
	if len(args) > 0 {
		cmd, args = args[0], args[1:]
	}
	need := map[string]int{"check": 1, "add": 2, "remove": 1, "release": 1, "server": 1}[cmd]
	if len(args) != need {
		return errors.New("wrong number of arguments; see hi-proxy -h")
	}
	switch cmd {
	case "", "run":
		return serve(s, ui, page, cmd == "")
	case "open":
		fmt.Println(page)
		openBrowser(page)
		return nil
	case "link":
		l, err := proxyapp.StartLink(s)
		if err != nil {
			return err
		}
		fmt.Printf("In the hi browser, open %s and enter this code:\n\n    %s\n\nWaiting...\n", l.URL, l.Code)
		if err := proxyapp.FinishLink(context.Background(), s, l); err != nil {
			return err
		}
		c, _ := s.Watch()
		fmt.Println("Linked to", c.Username+".")
		return nil
	case "unlink":
		return proxyapp.Unlink(s)
	case "check":
		name, err := proto.ParseDomain(args[0])
		if err != nil {
			return err
		}
		var k proto.Check
		if err := proxyapp.API(c, "GET", "check", url.Values{"domain": {name}}, &k); err != nil {
			return err
		}
		switch {
		case k.Yours:
			fmt.Println(name, "is yours")
		case k.Available:
			fmt.Println(name, "is available")
		default:
			fmt.Println(name, "is not available:", k.Reason)
		}
		return nil
	case "add":
		port, err := strconv.Atoi(args[0])
		if err != nil {
			return errors.New("the port comes first, then the domain")
		}
		if err := proxyapp.AddForward(s, port, args[1]); err != nil {
			return err
		}
		fmt.Printf("hi://%s now forwards to port %d while hi-proxy is running.\n", args[1], port)
		return nil
	case "remove":
		return proxyapp.RemoveForward(s, args[0])
	case "release":
		if err := proxyapp.API(c, "POST", "release", url.Values{"domain": {args[0]}}, nil); err != nil {
			return err
		}
		proxyapp.RemoveForward(s, args[0]) // it may not have been forwarded
		return nil
	case "list":
		if c.Username == "" {
			fmt.Println("Not linked to an account.")
		} else {
			fmt.Println("Linked to", c.Username)
		}
		for _, f := range c.Forwards {
			state := ""
			if f.Paused {
				state = " (paused)"
			}
			fmt.Printf("%6d  hi://%s%s\n", f.Port, f.Domain, state)
		}
		return nil
	case "server":
		if _, _, err := net.SplitHostPort(args[0]); err != nil {
			return errors.New("write the server as HOST:PORT")
		}
		// The token belongs to the old server, so it must not be sent to this one.
		return s.Update(func(c *proxyapp.Config) error {
			c.Server, c.Token, c.Username = args[0], "", ""
			return nil
		})
	}
	return fmt.Errorf("unknown command %q; see hi-proxy -h", cmd)
}

func serve(s *proxyapp.ConfigStore, ui, page string, open bool) error {
	if h, _, _ := net.SplitHostPort(ui); h != "127.0.0.1" && h != "localhost" {
		return errors.New("the control page may only listen on 127.0.0.1")
	}
	ln, err := net.Listen("tcp", ui)
	if err != nil {
		if open {
			openBrowser(page)
		}
		return fmt.Errorf("the control page cannot start, so hi-proxy is probably running already: %w", err)
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	go s.Poll()
	e := proxyapp.NewEngine(s)
	srv := &http.Server{Handler: proxyapp.NewUI(s, e), ReadHeaderTimeout: 10 * time.Second}
	go srv.Serve(ln)
	fmt.Println("hi-proxy is running. Control page:", page)
	if open {
		openBrowser(page)
	}
	e.Run(ctx)
	return nil
}
