package main

import (
	"fmt"
	"os"
	"strconv"
	"strings"
	"unsafe"

	"golang.org/x/sys/windows"

	"hi/internal/hosting"
)

var (
	user32   = windows.NewLazySystemDLL("user32.dll")
	gdi32    = windows.NewLazySystemDLL("gdi32.dll")
	kernel32 = windows.NewLazySystemDLL("kernel32.dll")
	shell32  = windows.NewLazySystemDLL("shell32.dll")
	ole32    = windows.NewLazySystemDLL("ole32.dll")
	comctl32 = windows.NewLazySystemDLL("comctl32.dll")

	createWindowEx       = user32.NewProc("CreateWindowExW")
	defWindowProc        = user32.NewProc("DefWindowProcW")
	destroyWindow        = user32.NewProc("DestroyWindow")
	dispatchMessage      = user32.NewProc("DispatchMessageW")
	enableWindow         = user32.NewProc("EnableWindow")
	findWindow           = user32.NewProc("FindWindowW")
	getClientRect        = user32.NewProc("GetClientRect")
	getDC                = user32.NewProc("GetDC")
	getMessage           = user32.NewProc("GetMessageW")
	getWindowText        = user32.NewProc("GetWindowTextW")
	getWindowTextLength  = user32.NewProc("GetWindowTextLengthW")
	isDialogMessage      = user32.NewProc("IsDialogMessageW")
	loadCursor           = user32.NewProc("LoadCursorW")
	loadIcon             = user32.NewProc("LoadIconW")
	messageBox           = user32.NewProc("MessageBoxW")
	moveWindow           = user32.NewProc("MoveWindow")
	postQuitMessage      = user32.NewProc("PostQuitMessage")
	registerClassEx      = user32.NewProc("RegisterClassExW")
	releaseDC            = user32.NewProc("ReleaseDC")
	sendMessage          = user32.NewProc("SendMessageW")
	setFocus             = user32.NewProc("SetFocus")
	setForegroundWindow  = user32.NewProc("SetForegroundWindow")
	setProcessDPIAware   = user32.NewProc("SetProcessDPIAware")
	setWindowText        = user32.NewProc("SetWindowTextW")
	showWindow           = user32.NewProc("ShowWindow")
	systemParametersInfo = user32.NewProc("SystemParametersInfoW")
	translateMessage     = user32.NewProc("TranslateMessage")

	createFontIndirect = gdi32.NewProc("CreateFontIndirectW")
	getDeviceCaps      = gdi32.NewProc("GetDeviceCaps")

	activateActCtx  = kernel32.NewProc("ActivateActCtx")
	createActCtx    = kernel32.NewProc("CreateActCtxW")
	createMutex     = kernel32.NewProc("CreateMutexW")
	getModuleHandle = kernel32.NewProc("GetModuleHandleW")
	coTaskMemFree   = ole32.NewProc("CoTaskMemFree")
	oleInitialize   = ole32.NewProc("OleInitialize")
	initCommonCtrls = comctl32.NewProc("InitCommonControlsEx")
	browseForFolder = shell32.NewProc("SHBrowseForFolderW")
	pathFromIDList  = shell32.NewProc("SHGetPathFromIDListW")
	shellExecute    = shell32.NewProc("ShellExecuteW")
)

const (
	wsChild, wsVisible, wsTabStop = 0x40000000, 0x10000000, 0x00010000
	wsOverlapped, wsClipChildren  = 0x00CF0000, 0x02000000
	wsExClientEdge                = 0x200

	wmDestroy, wmSize, wmSetFocus, wmClose = 0x2, 0x5, 0x7, 0x10
	wmSetFont, wmNotify, wmCommand         = 0x30, 0x4E, 0x111
	wmGetMinMaxInfo                        = 0x24

	esAutoHScroll = 0x80

	lvmDeleteAll, lvmGetNext, lvmSetColWidth                      = 0x1009, 0x100C, 0x101E
	lvmSetItemState, lvmSetExStyle                                = 0x102B, 0x1036
	lvmInsertItem, lvmInsertCol, lvmSetText                       = 0x104D, 0x1061, 0x1074
	lvnItemChanged, nmDblClk                                      = -101, -3
	lvisFocusedSelected                                           = 3
	swShow, swRestore                                             = 5, 9
	mbIconError, mbIconWarning                                    = 0x10, 0x30
	bifReturnOnlyFSDirs, bifNewDialogStyle                        = 1, 0x40
	errorAlreadyExists                                            = windows.ERROR_ALREADY_EXISTS
	idAdd, idBrowse, idOpen, idToggle, idRemove, idLog, idScripts = 1, 101, 102, 103, 104, 107, 108
)

type rect struct{ left, top, right, bottom int32 }

type msg struct {
	hwnd    uintptr
	message uint32
	wp, lp  uintptr
	time    uint32
	x, y    int32
	private uint32
}

type wndClassEx struct {
	size, style            uint32
	proc                   uintptr
	clsExtra, wndExtra     int32
	instance, icon, cursor uintptr
	background             uintptr
	menu, class            *uint16
	iconSm                 uintptr
}

type lvColumn struct {
	mask                       uint32
	fmt, cx                    int32
	text                       *uint16
	textMax, sub, image, order int32
	min, def, ideal            int32
}

type lvItem struct {
	mask             uint32
	item, sub        int32
	state, stateMask uint32
	text             *uint16
	textMax, image   int32
	param            uintptr
	indent, groupID  int32
	columns          uint32
	colPtr, colFmt   uintptr
	group            int32
}

type nmhdr struct {
	from, id uintptr
	code     int32
}

type logFont struct {
	height, width, escapement, orientation, weight int32
	flags                                          [8]byte
	face                                           [32]uint16
}

type nonClientMetrics struct {
	size                                         uint32
	border, scrollW, scrollH, captionW, captionH int32
	caption                                      logFont
	smCaptionW, smCaptionH                       int32
	smCaption                                    logFont
	menuW, menuH                                 int32
	menu, status, message                        logFont
	padded                                       int32
}

type actCtx struct {
	size, flags uint32
	source      *uint16
	arch, lang  uint16
	directory   *uint16
	resource    uintptr
	application *uint16
	module      uintptr
}

type browseInfo struct {
	owner, root  uintptr
	display      *uint16
	title        *uint16
	flags        uint32
	callback, lp uintptr
	image        int32
}

type minMaxInfo struct{ reserved, maxSize, maxPos, minTrack, maxTrack struct{ x, y int32 } }

var (
	host                                                   *hosting.Host
	shown                                                  []hosting.Status // the rows of the list
	win, list, folder, port                                uintptr
	openB, toggleB, removeB, addB, browseB, logB, scriptsB uintptr
	folderL, portL, hintL                                  uintptr
	inst, font                                             uintptr
	dpi                                                    = 96
)

func str(s string) *uint16 {
	p, err := windows.UTF16PtrFromString(s)
	if err != nil {
		p, _ = windows.UTF16PtrFromString("?")
	}
	return p
}

func ptr[T any](p *T) uintptr { return uintptr(unsafe.Pointer(p)) }

// at reads a structure that Windows passed as a message parameter.
func at[T any](lp uintptr) *T { return *(**T)(unsafe.Pointer(&lp)) }

func px(n int) int { return n * dpi / 96 }

func box(text string, icon uintptr) {
	messageBox.Call(win, ptr(str(text)), ptr(str(title)), icon)
}

func gui(open func() (*hosting.Host, error)) {
	class := str("hi-host")
	if _, _, err := createMutex.Call(0, 0, ptr(str(`Local\hi-host`))); err == errorAlreadyExists {
		if w, _, _ := findWindow.Call(ptr(class), 0); w != 0 {
			showWindow.Call(w, swRestore)
			setForegroundWindow.Call(w)
		}
		return
	}
	setProcessDPIAware.Call()
	oleInitialize.Call(0)
	modernControls()
	initCommonCtrls.Call(ptr(&[2]uint32{8, 1})) // ICC_LISTVIEW_CLASSES

	var err error
	if host, err = open(); err != nil {
		box(err.Error(), mbIconError)
		os.Exit(1)
	}

	dc, _, _ := getDC.Call(0)
	if n, _, _ := getDeviceCaps.Call(dc, 88); n != 0 { // LOGPIXELSX
		dpi = int(n)
	}
	releaseDC.Call(0, dc)

	inst, _, _ = getModuleHandle.Call(0)
	icon, _, _ := loadIcon.Call(0, 32512)
	cursor, _, _ := loadCursor.Call(0, 32512)
	wc := wndClassEx{proc: windows.NewCallback(wndProc), instance: inst, icon: icon, cursor: cursor,
		background: 16, class: class} // COLOR_BTNFACE + 1
	wc.size = uint32(unsafe.Sizeof(wc))
	registerClassEx.Call(ptr(&wc))
	const useDefault = 0x80000000
	win, _, err = createWindowEx.Call(0, ptr(class), ptr(str(title)), wsOverlapped|wsClipChildren,
		useDefault, useDefault, uintptr(px(720)), uintptr(px(420)), 0, 0, inst, 0)
	if win == 0 {
		box("The window cannot be opened: "+err.Error(), mbIconError)
		os.Exit(1)
	}

	// Made in the order of the Tab key.
	ncm := nonClientMetrics{}
	ncm.size = uint32(unsafe.Sizeof(ncm))
	if ok, _, _ := systemParametersInfo.Call(0x29, uintptr(ncm.size), ptr(&ncm), 0); ok != 0 {
		font, _, _ = createFontIndirect.Call(ptr(&ncm.message))
	}
	control := func(class, text string, ex, style, id uintptr) uintptr {
		return newControl(win, class, text, ex, style, id)
	}
	const number, defButton = 0x2000, 1
	list = control("SysListView32", "Sites", wsExClientEdge, wsTabStop|0xD, 100) // report, one selection, always shown
	openB = control("BUTTON", "&Open in browser", 0, wsTabStop, idOpen)
	toggleB = control("BUTTON", "&Stop", 0, wsTabStop, idToggle)
	removeB = control("BUTTON", "&Remove", 0, wsTabStop, idRemove)
	scriptsB = control("BUTTON", "Allow s&cripts", 0, wsTabStop, idScripts)
	logB = control("BUTTON", "Show &log", 0, wsTabStop, idLog)
	folderL = control("STATIC", "&Folder", 0, 0, 0)
	folder = control("EDIT", "", wsExClientEdge, wsTabStop|esAutoHScroll, 105)
	browseB = control("BUTTON", "&Browse...", 0, wsTabStop, idBrowse)
	portL = control("STATIC", "&Port", 0, 0, 0)
	port = control("EDIT", strconv.Itoa(host.NextPort()), wsExClientEdge, wsTabStop|esAutoHScroll|number, 106)
	addB = control("BUTTON", "&Add", 0, wsTabStop|defButton, idAdd)
	hintL = control("STATIC", hint, 0, 0, 0)

	sendMessage.Call(list, lvmSetExStyle, 0x20, 0x20) // select whole rows
	for i, name := range []string{"Folder", "Address", "State"} {
		col := lvColumn{mask: 6, cx: 100, text: str(name)} // width and text
		sendMessage.Call(list, lvmInsertCol, uintptr(i), ptr(&col))
	}
	layout()
	refresh(0)
	showWindow.Call(win, swShow)
	setFocus.Call(folder)

	var m msg
	for {
		if r, _, _ := getMessage.Call(ptr(&m), 0, 0, 0); int32(r) <= 0 {
			return
		}
		r, _, _ := isDialogMessage.Call(win, ptr(&m))
		if r == 0 && logWin != 0 {
			r, _, _ = isDialogMessage.Call(logWin, ptr(&m))
		}
		if r == 0 {
			translateMessage.Call(ptr(&m))
			dispatchMessage.Call(ptr(&m))
		}
	}
}

// modernControls turns on the themed controls with the manifest inside
// shell32.dll, so that hi-host needs no resource file of its own. Without it
// the controls only look older.
func modernControls() {
	dir, err := windows.GetSystemDirectory()
	if err != nil {
		return
	}
	// The directory, the resource and the whole process: flags 4, 8 and 16.
	c := actCtx{flags: 4 | 8 | 16, source: str("shell32.dll"), directory: str(dir), resource: 124}
	c.size = uint32(unsafe.Sizeof(c))
	h, _, _ := createActCtx.Call(ptr(&c))
	if h != 0 && h != ^uintptr(0) {
		var cookie uintptr
		activateActCtx.Call(h, ptr(&cookie))
	}
}

func newControl(parent uintptr, class, text string, ex, style, id uintptr) uintptr {
	h, _, _ := createWindowEx.Call(ex, ptr(str(class)), ptr(str(text)), wsChild|wsVisible|style,
		0, 0, 0, 0, parent, id, inst, 0)
	sendMessage.Call(h, wmSetFont, font, 1)
	return h
}

func move(h uintptr, x, y, w, height int) {
	moveWindow.Call(h, uintptr(x), uintptr(y), uintptr(max(w, 0)), uintptr(max(height, 0)), 1)
}

func layout() {
	var r rect
	getClientRect.Call(win, ptr(&r))
	w, h := int(r.right), int(r.bottom)
	m, g, bh := px(12), px(8), px(26) // margin, gap, height of a row
	hintH := px(34)
	formY := h - m - hintH - g - bh
	buttonY := formY - px(14) - bh
	move(list, m, m, w-2*m, buttonY-g-m)
	x := m
	for _, b := range []struct {
		h uintptr
		w int
	}{{openB, px(120)}, {toggleB, px(80)}, {removeB, px(80)}, {scriptsB, px(100)}} {
		move(b.h, x, buttonY, b.w, bh)
		x += b.w + g
	}
	move(logB, w-m-px(80), buttonY, px(80), bh)
	label := px(5) // brings the text level with the boxes
	move(folderL, m, formY+label, px(44), bh-label)
	right := w - m - px(80)
	move(addB, right, formY, px(80), bh)
	right -= g + px(60)
	move(port, right, formY+px(1), px(60), bh-px(2))
	right -= px(34)
	move(portL, right, formY+label, px(34), bh-label)
	right -= g + px(80)
	move(browseB, right, formY, px(80), bh)
	move(folder, m+px(44), formY+px(1), right-g-m-px(44), bh-px(2))
	move(hintL, m, h-m-hintH, w-2*m, hintH)

	inner := w - 2*m - px(24) // leaves space for a scroll bar
	address := px(160)
	state := (inner - address) * 2 / 5
	for i, cx := range []int{inner - address - state, address, state} {
		sendMessage.Call(list, lvmSetColWidth, uintptr(i), uintptr(cx))
	}
}

// selected returns the chosen row, or -1.
func selected() int {
	i, _, _ := sendMessage.Call(list, lvmGetNext, ^uintptr(0), 2)
	if n := int(int32(i)); n < len(shown) {
		return n
	}
	return -1
}

// refresh fills the list again and selects the row sel if there is one.
func refresh(sel int) {
	sendMessage.Call(list, lvmDeleteAll, 0, 0)
	shown = host.Sites()
	for i, s := range shown {
		for col, text := range []string{s.Dir, strings.TrimSuffix(s.URL(), "/"), s.State} {
			it := lvItem{mask: 1, item: int32(i), sub: int32(col), text: str(text)}
			if col == 0 {
				sendMessage.Call(list, lvmInsertItem, 0, ptr(&it))
			} else {
				sendMessage.Call(list, lvmSetText, uintptr(i), ptr(&it))
			}
		}
	}
	if sel = min(sel, len(shown)-1); sel >= 0 {
		it := lvItem{state: lvisFocusedSelected, stateMask: lvisFocusedSelected}
		sendMessage.Call(list, lvmSetItemState, uintptr(sel), ptr(&it))
	}
	buttons()
}

func buttons() {
	i := selected()
	enable := func(h uintptr, on bool) {
		v := uintptr(0)
		if on {
			v = 1
		}
		enableWindow.Call(h, v)
	}
	running := i >= 0 && shown[i].Running
	enable(openB, running)
	enable(toggleB, i >= 0)
	enable(removeB, i >= 0)
	enable(scriptsB, i >= 0)
	scripts := "Allow s&cripts"
	if i >= 0 && shown[i].Scripts {
		scripts = "Stop s&cripts"
	}
	setWindowText.Call(scriptsB, ptr(str(scripts)))
	text := "&Start"
	if running {
		text = "&Stop"
	}
	setWindowText.Call(toggleB, ptr(str(text)))
}

func textOf(h uintptr) string {
	n, _, _ := getWindowTextLength.Call(h)
	b := make([]uint16, n+1)
	getWindowText.Call(h, ptr(&b[0]), n+1)
	return windows.UTF16ToString(b)
}

func browse() {
	b := browseInfo{owner: win, title: str("Choose the folder of the site"), flags: bifReturnOnlyFSDirs | bifNewDialogStyle}
	name := make([]uint16, windows.MAX_PATH)
	b.display = &name[0]
	id, _, _ := browseForFolder.Call(ptr(&b))
	if id == 0 {
		return
	}
	defer coTaskMemFree.Call(id)
	path := make([]uint16, windows.MAX_PATH)
	if ok, _, _ := pathFromIDList.Call(id, ptr(&path[0])); ok != 0 {
		setWindowText.Call(folder, ptr(&path[0]))
	}
}

func command(id int) {
	i := selected()
	var err error
	switch id {
	case idBrowse:
		browse()
		return
	case idAdd:
		n, _ := strconv.Atoi(strings.TrimSpace(textOf(port)))
		if err = host.Add(strings.Trim(strings.TrimSpace(textOf(folder)), `"`), n); err == nil {
			setWindowText.Call(folder, ptr(str("")))
			setWindowText.Call(port, ptr(str(strconv.Itoa(host.NextPort()))))
			i = len(host.Sites()) - 1
		}
	case idLog:
		showLog()
		return
	case idOpen:
		if i >= 0 && shown[i].Running {
			shellExecute.Call(win, ptr(str("open")), ptr(str(shown[i].URL())), 0, 0, swShow)
		}
		return
	case idToggle:
		if i >= 0 {
			err = host.SetRunning(shown[i].Port, !shown[i].Running)
		}
	case idScripts:
		if i >= 0 {
			err = host.SetScripts(shown[i].Port, !shown[i].Scripts)
		}
	case idRemove:
		if i >= 0 {
			err = host.Remove(shown[i].Port)
		}
	default:
		return
	}
	refresh(i)
	if err != nil {
		box(fmt.Sprint(err), mbIconWarning)
	}
}

func wndProc(h uintptr, m uint32, wp, lp uintptr) uintptr {
	switch m {
	case wmSize:
		if hintL != 0 && wp != 1 { // not when minimized
			layout()
		}
		return 0
	case wmGetMinMaxInfo:
		i := at[minMaxInfo](lp)
		i.minTrack.x, i.minTrack.y = int32(px(560)), int32(px(300))
		return 0
	case wmSetFocus:
		setFocus.Call(folder)
		return 0
	case wmCommand:
		if wp>>16&0xFFFF == 0 { // a click
			command(int(wp & 0xFFFF))
		}
		return 0
	case wmNotify:
		if n := at[nmhdr](lp); n.from == list && list != 0 {
			switch n.code {
			case lvnItemChanged:
				buttons()
			case nmDblClk:
				command(idOpen)
			}
		}
		return 0
	case wmClose:
		destroyWindow.Call(h)
		return 0
	case wmDestroy:
		postQuitMessage.Call(0)
		return 0
	}
	r, _, _ := defWindowProc.Call(h, uintptr(m), wp, lp)
	return r
}
