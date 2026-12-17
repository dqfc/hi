package main

/*
#cgo pkg-config: gtk4
#cgo CFLAGS: -DGDK_VERSION_MIN_REQUIRED=GDK_VERSION_4_0 -DGDK_VERSION_MAX_ALLOWED=GDK_VERSION_4_0
#include <stdlib.h>
#include "gui_linux.h"
*/
import "C"

import (
	"os"
	"strings"
	"unsafe"

	"hi/internal/hosting"
)

var (
	open func() (*hosting.Host, error)
	host *hosting.Host
)

func gui(f func() (*hosting.Host, error)) {
	open = f
	t, h := C.CString(title), C.CString(hint)
	os.Exit(int(C.ui_run(t, h)))
}

// cError returns nil for success. The C side frees the text.
func cError(err error) *C.char {
	if err == nil {
		return nil
	}
	return C.CString(err.Error())
}

// hostOpen is called once, only in the first hi-host that runs.
//
//export hostOpen
func hostOpen() *C.char {
	var err error
	host, err = open()
	return cError(err)
}

//export hostAdd
func hostAdd(dir *C.char, port C.int) *C.char {
	return cError(host.Add(C.GoString(dir), int(port)))
}

//export hostRemove
func hostRemove(port C.int) *C.char { return cError(host.Remove(int(port))) }

//export hostSetRunning
func hostSetRunning(port, on C.int) *C.char {
	return cError(host.SetRunning(int(port), on != 0))
}

//export hostSetScripts
func hostSetScripts(port, on C.int) *C.char {
	return cError(host.SetScripts(int(port), on != 0))
}

//export hostNextPort
func hostNextPort() C.int { return C.int(host.NextPort()) }

//export hostList
func hostList() {
	for _, s := range host.Sites() {
		dir, url, state := C.CString(s.Dir), C.CString(s.URL()), C.CString(s.State)
		on := C.int(0)
		if s.Running {
			on = 1
		}
		scripts := C.int(0)
		if s.Scripts {
			scripts = 1
		}
		C.ui_row(dir, url, state, C.int(s.Port), on, scripts)
		C.free(unsafe.Pointer(dir))
		C.free(unsafe.Pointer(url))
		C.free(unsafe.Pointer(state))
	}
}

// hostLog returns the requests after *next that contain filter, one per line, or
// nil if there are none. The C side frees the text.
//
//export hostLog
func hostLog(next *C.ulonglong, filter *C.char) *C.char {
	lines, n := host.Log.Since(uint64(*next), C.GoString(filter))
	*next = C.ulonglong(n)
	if len(lines) == 0 {
		return nil
	}
	return C.CString(strings.Join(lines, "\n") + "\n")
}

//export hostClearLog
func hostClearLog() { host.Log.Clear() }
