package main

import (
	"strings"
	"unsafe"

	"golang.org/x/sys/windows"

	"hi/internal/hosting"
)

var (
	getScrollInfo  = user32.NewProc("GetScrollInfo")
	invalidateRect = user32.NewProc("InvalidateRect")
	killTimer      = user32.NewProc("KillTimer")
	setTimer       = user32.NewProc("SetTimer")

	// The log window and its controls; logWin is 0 while it is closed.
	logWin, logText, logFilter, logFilterL, logClear uintptr

	logClass bool // whether the window class is registered
	logNext  uint64
	logLines int // how many the box holds
)

const (
	wmTimer, wmSetRedraw                = 0x113, 0xB
	emGetSel, emSetSel, emLineScroll    = 0xB0, 0xB1, 0xB6
	emReplaceSel, emLimitText, emFirst  = 0xC2, 0xC5, 0xCE
	enChange                            = 0x300
	idLogFilter, idLogClear, idLogTimer = 201, 202, 1
)

type scrollInfo struct {
	size, mask    uint32
	min, max      int32
	page          uint32
	pos, trackPos int32
}

func showLog() {
	if logWin != 0 {
		showWindow.Call(logWin, swRestore)
		setForegroundWindow.Call(logWin)
		return
	}
	class := str("hi-host-log")
	if !logClass {
		icon, _, _ := loadIcon.Call(0, 32512)
		cursor, _, _ := loadCursor.Call(0, 32512)
		wc := wndClassEx{proc: windows.NewCallback(logProc), instance: inst, icon: icon, cursor: cursor,
			background: 16, class: class}
		wc.size = uint32(unsafe.Sizeof(wc))
		registerClassEx.Call(ptr(&wc))
		logClass = true
	}
	const useDefault = 0x80000000
	w, _, err := createWindowEx.Call(0, ptr(class), ptr(str("hi host log")), wsOverlapped|wsClipChildren,
		useDefault, useDefault, uintptr(px(860)), uintptr(px(420)), 0, 0, inst, 0)
	if w == 0 {
		box("The log cannot be opened: "+err.Error(), mbIconError)
		return
	}
	logFilterL = newControl(w, "STATIC", "&Filter", 0, 0, 0)
	logFilter = newControl(w, "EDIT", "", wsExClientEdge, wsTabStop|esAutoHScroll, idLogFilter)
	logClear = newControl(w, "BUTTON", "&Clear", 0, wsTabStop, idLogClear)
	// Read-only, many lines, both scroll bars, and a selection that stays visible.
	logText = newControl(w, "EDIT", "", wsExClientEdge, wsTabStop|0x00300000|0x800|0x100|0x40|0x4|esAutoHScroll, 0)
	sendMessage.Call(logText, emLimitText, 0, 0) // the largest size there is
	logWin = w
	logLayout()
	logRestart()
	setTimer.Call(w, idLogTimer, 500, 0)
	showWindow.Call(w, swShow)
	setFocus.Call(logFilter)
}

func logLayout() {
	var r rect
	getClientRect.Call(logWin, ptr(&r))
	w, h := int(r.right), int(r.bottom)
	m, g, bh := px(12), px(8), px(26)
	move(logFilterL, m, m+px(5), px(44), bh-px(5))
	move(logFilter, m+px(44), m+px(1), w-2*m-px(44)-g-px(80), bh-px(2))
	move(logClear, w-m-px(80), m, px(80), bh)
	move(logText, m, m+bh+g, w-2*m, h-2*m-bh-g)
}

func logRestart() {
	logNext, logLines = 0, 0
	setWindowText.Call(logText, ptr(str("")))
	logUpdate()
}

func logUpdate() {
	lines, next := host.Log.Since(logNext, textOf(logFilter))
	logNext = next
	if len(lines) == 0 {
		return
	}
	if logLines+len(lines) > 2*hosting.LogSize { // drop what is too old
		logLines = 0
		setWindowText.Call(logText, ptr(str("")))
		lines, logNext = host.Log.Since(0, textOf(logFilter))
	}
	logLines += len(lines)

	// Follow the newest line, unless someone scrolled up or selected text.
	var from, to uint32
	sendMessage.Call(logText, emGetSel, ptr(&from), ptr(&to))
	first, _, _ := sendMessage.Call(logText, emFirst, 0, 0)
	si := scrollInfo{mask: 7}
	si.size = uint32(unsafe.Sizeof(si))
	getScrollInfo.Call(logText, 1, ptr(&si)) // vertical
	follow := from == to && int(si.pos)+int(si.page) >= int(si.max)

	sendMessage.Call(logText, wmSetRedraw, 0, 0)
	end, _, _ := getWindowTextLength.Call(logText)
	sendMessage.Call(logText, emSetSel, end, end)
	sendMessage.Call(logText, emReplaceSel, 0, ptr(str(strings.Join(lines, "\r\n")+"\r\n")))
	if !follow {
		sendMessage.Call(logText, emSetSel, uintptr(from), uintptr(to))
		now, _, _ := sendMessage.Call(logText, emFirst, 0, 0)
		sendMessage.Call(logText, emLineScroll, 0, first-now)
	}
	sendMessage.Call(logText, wmSetRedraw, 1, 0)
	invalidateRect.Call(logText, 0, 1)
}

func logProc(h uintptr, m uint32, wp, lp uintptr) uintptr {
	if logWin != 0 {
		switch m {
		case wmSize:
			if wp != 1 { // not when minimized
				logLayout()
			}
			return 0
		case wmTimer:
			logUpdate()
			return 0
		case wmSetFocus:
			setFocus.Call(logFilter)
			return 0
		case wmCommand:
			switch id, event := wp&0xFFFF, wp>>16&0xFFFF; {
			case id == idLogFilter && event == enChange:
				logRestart()
			case id == idLogClear && event == 0:
				host.Log.Clear()
				logRestart()
			}
			return 0
		case wmDestroy:
			killTimer.Call(h, idLogTimer)
			logWin = 0
			return 0
		}
	}
	r, _, _ := defWindowProc.Call(h, uintptr(m), wp, lp)
	return r
}
