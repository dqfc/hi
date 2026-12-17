// hi-host serves folders of this computer as websites, each on its own port.
// Its window is GTK 4 on Linux and plain Win32 on Windows.
package main

import (
	"runtime"

	"hi/internal/hosting"
)

const (
	title = "hi host"
	hint  = "Sites are online while this window is open, on this computer only. To give one a hi:// domain, add its port in hi proxy."
)

// Both toolkits need their window to stay on the main thread.
func init() { runtime.LockOSThread() }

func main() {
	gui(func() (*hosting.Host, error) {
		path, err := hosting.DefaultPath()
		if err != nil {
			return nil, err
		}
		return hosting.Open(path)
	})
}
