//go:build windows

// Small Win32 front end for Ikemen_GO_charcheck.exe.
// Pick the chars folder, press Start, watch progress. No dependencies beyond the standard library.
package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync/atomic"
	"syscall"
	"unsafe"
)

const (
	wsOverlapped  = 0x00000000
	wsCaption     = 0x00C00000
	wsSysMenu     = 0x00080000
	wsMinimizeBox = 0x00020000
	wsChild       = 0x40000000
	wsVisible     = 0x10000000
	wsBorder      = 0x00800000
	wsTabStop     = 0x00010000
	esAutoHScroll = 0x0080

	wmDestroy = 0x0002
	wmCommand = 0x0111
	wmTimer   = 0x0113
	wmSetFont = 0x0030

	swShow         = 5
	colorBtnFace   = 15
	defaultGuiFont = 17
	idcArrow       = 32512

	idEdit   = 101
	idBrowse = 102
	idStart  = 103
	idStop   = 104
	idLogs   = 105
	idStatus = 106

	timerID = 1

	exeName = "Ikemen_GO_charcheck.exe"
)

var (
	user32   = syscall.NewLazyDLL("user32.dll")
	kernel32 = syscall.NewLazyDLL("kernel32.dll")
	gdi32    = syscall.NewLazyDLL("gdi32.dll")
	shell32  = syscall.NewLazyDLL("shell32.dll")
	ole32    = syscall.NewLazyDLL("ole32.dll")

	pRegisterClassEx     = user32.NewProc("RegisterClassExW")
	pCreateWindowEx      = user32.NewProc("CreateWindowExW")
	pDefWindowProc       = user32.NewProc("DefWindowProcW")
	pGetMessage          = user32.NewProc("GetMessageW")
	pTranslateMessage    = user32.NewProc("TranslateMessage")
	pDispatchMessage     = user32.NewProc("DispatchMessageW")
	pPostQuitMessage     = user32.NewProc("PostQuitMessage")
	pShowWindow          = user32.NewProc("ShowWindow")
	pSendMessage         = user32.NewProc("SendMessageW")
	pSetWindowText       = user32.NewProc("SetWindowTextW")
	pGetWindowText       = user32.NewProc("GetWindowTextW")
	pGetWindowTextLength = user32.NewProc("GetWindowTextLengthW")
	pMessageBox          = user32.NewProc("MessageBoxW")
	pSetTimer            = user32.NewProc("SetTimer")
	pKillTimer           = user32.NewProc("KillTimer")
	pEnableWindow        = user32.NewProc("EnableWindow")
	pLoadCursor          = user32.NewProc("LoadCursorW")
	pAdjustWindowRectEx  = user32.NewProc("AdjustWindowRectEx")
	pGetModuleHandle     = kernel32.NewProc("GetModuleHandleW")
	pGetStockObject      = gdi32.NewProc("GetStockObject")
	pBrowseForFolder     = shell32.NewProc("SHBrowseForFolderW")
	pPathFromIDList      = shell32.NewProc("SHGetPathFromIDListW")
	pShellExecute        = shell32.NewProc("ShellExecuteW")
	pCoInitializeEx      = ole32.NewProc("CoInitializeEx")
	pCoTaskMemFree       = ole32.NewProc("CoTaskMemFree")
)

type wndClassEx struct {
	size       uint32
	style      uint32
	wndProc    uintptr
	clsExtra   int32
	wndExtra   int32
	instance   uintptr
	icon       uintptr
	cursor     uintptr
	background uintptr
	menuName   *uint16
	className  *uint16
	iconSm     uintptr
}

type point struct{ x, y int32 }

type msg struct {
	hwnd    uintptr
	message uint32
	wParam  uintptr
	lParam  uintptr
	time    uint32
	pt      point
}

type rect struct{ left, top, right, bottom int32 }

type browseInfo struct {
	owner       uintptr
	root        uintptr
	displayName *uint16
	title       *uint16
	flags       uint32
	fn          uintptr
	lParam      uintptr
	image       int32
}

var (
	hwndMain, hwndEdit, hwndStart, hwndStop, hwndStatus uintptr
	hwndBrowse, hwndLogs                                uintptr

	exeDir     string
	running    atomic.Bool
	child      *exec.Cmd
	lastTxt    string
	wasRunning bool
)

func u16(s string) *uint16 {
	p, _ := syscall.UTF16PtrFromString(s)
	return p
}

func setText(h uintptr, s string) {
	pSetWindowText.Call(h, uintptr(unsafe.Pointer(u16(s))))
}

func getText(h uintptr) string {
	n, _, _ := pGetWindowTextLength.Call(h)
	if n == 0 {
		return ""
	}
	buf := make([]uint16, n+1)
	pGetWindowText.Call(h, uintptr(unsafe.Pointer(&buf[0])), n+1)
	return syscall.UTF16ToString(buf)
}

func messageBox(text, title string, flags uintptr) {
	pMessageBox.Call(hwndMain, uintptr(unsafe.Pointer(u16(text))), uintptr(unsafe.Pointer(u16(title))), flags)
}

func makeChild(class, text string, style uintptr, x, y, w, h int, id uintptr) uintptr {
	hw, _, _ := pCreateWindowEx.Call(0,
		uintptr(unsafe.Pointer(u16(class))), uintptr(unsafe.Pointer(u16(text))),
		wsChild|wsVisible|style,
		uintptr(x), uintptr(y), uintptr(w), uintptr(h),
		hwndMain, id, 0, 0)
	font, _, _ := pGetStockObject.Call(defaultGuiFont)
	pSendMessage.Call(hw, wmSetFont, font, 1)
	return hw
}

func browse() {
	pCoInitializeEx.Call(0, 2) // apartment threaded, needed for the new-style dialog
	display := make([]uint16, 260)
	bi := browseInfo{
		owner:       hwndMain,
		displayName: &display[0],
		title:       u16("チェックするキャラフォルダを選んでください"),
		flags:       0x1 | 0x40, // folders only, new dialog style
	}
	pidl, _, _ := pBrowseForFolder.Call(uintptr(unsafe.Pointer(&bi)))
	if pidl == 0 {
		return
	}
	path := make([]uint16, 520)
	pPathFromIDList.Call(pidl, uintptr(unsafe.Pointer(&path[0])))
	pCoTaskMemFree.Call(pidl)
	setText(hwndEdit, syscall.UTF16ToString(path))
}

func killTree() {
	if child != nil && child.Process != nil {
		k := exec.Command("taskkill", "/T", "/F", "/PID", strconv.Itoa(child.Process.Pid))
		k.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: 0x08000000}
		k.Run()
	}
}

func setRunningUI(on bool) {
	b := func(v bool) uintptr {
		if v {
			return 1
		}
		return 0
	}
	pEnableWindow.Call(hwndStart, b(!on))
	pEnableWindow.Call(hwndBrowse, b(!on))
	pEnableWindow.Call(hwndEdit, b(!on))
	pEnableWindow.Call(hwndStop, b(on))
}

func start() {
	dir := strings.TrimSpace(getText(hwndEdit))
	dir = strings.Trim(dir, "\"")
	if st, err := os.Stat(dir); err != nil || !st.IsDir() {
		messageBox("キャラフォルダが見つかりません。\r\n「参照」でフォルダを選んでください。", "チェック開始できません", 0x10)
		return
	}
	exe := filepath.Join(exeDir, exeName)
	if _, err := os.Stat(exe); err != nil {
		messageBox(exeName+" が、このツールと同じフォルダにありません。\r\n同じフォルダに置いてください。", "チェック開始できません", 0x10)
		return
	}
	os.Remove(filepath.Join(exeDir, "check_logs", "progress.txt"))
	cmd := exec.Command(exe, "-checkchars", dir, "-checkquiet")
	cmd.Dir = exeDir
	// No HideWindow here: a hidden startup state can leave the game's OpenGL window without a proper context.
	cmd.SysProcAttr = &syscall.SysProcAttr{CreationFlags: 0x08000000}
	if err := cmd.Start(); err != nil {
		messageBox("起動に失敗しました。\r\n"+err.Error(), "エラー", 0x10)
		return
	}
	child = cmd
	running.Store(true)
	wasRunning = true
	setRunningUI(true)
	lastTxt = ""
	setText(hwndStatus, "準備中... (キャラの一覧を作っています)")
	go func() {
		cmd.Wait()
		running.Store(false)
	}()
}

func readProgress() string {
	data, err := os.ReadFile(filepath.Join(exeDir, "check_logs", "progress.txt"))
	if err != nil {
		return ""
	}
	s := strings.TrimPrefix(string(data), "\xEF\xBB\xBF")
	s = strings.ReplaceAll(s, "\r\n", "\n")
	s = strings.TrimSpace(s)
	return strings.ReplaceAll(s, "\n", "\r\n")
}

func onTimer() {
	txt := readProgress()
	if !running.Load() {
		if wasRunning {
			wasRunning = false
			setRunningUI(false)
			if txt == "" {
				txt = "終了しました。"
			}
			setText(hwndStatus, txt)
		}
		return
	}
	if txt != "" && txt != lastTxt {
		lastTxt = txt
		setText(hwndStatus, txt)
	}
}

func openLogs() {
	dir := filepath.Join(exeDir, "check_logs")
	os.MkdirAll(dir, 0755)
	pShellExecute.Call(hwndMain, uintptr(unsafe.Pointer(u16("open"))), uintptr(unsafe.Pointer(u16(dir))), 0, 0, swShow)
}

func wndProc(hwnd, m, wp, lp uintptr) uintptr {
	switch m {
	case wmCommand:
		switch wp & 0xFFFF {
		case idBrowse:
			browse()
		case idStart:
			start()
		case idStop:
			if running.Load() {
				killTree()
				lastTxt = "stopped"
				setText(hwndStatus, "中断しました。途中までのログは check_logs に残っています。")
			}
		case idLogs:
			openLogs()
		}
		return 0
	case wmTimer:
		onTimer()
		return 0
	case wmDestroy:
		if running.Load() {
			killTree()
		}
		pPostQuitMessage.Call(0)
		return 0
	}
	r, _, _ := pDefWindowProc.Call(hwnd, m, wp, lp)
	return r
}

func init() {
	// A Win32 window must be created and pumped on the same OS thread.
	runtime.LockOSThread()
}

func main() {
	if exe, err := os.Executable(); err == nil {
		exeDir = filepath.Dir(exe)
	} else {
		exeDir, _ = os.Getwd()
	}

	inst, _, _ := pGetModuleHandle.Call(0)
	cursor, _, _ := pLoadCursor.Call(0, idcArrow)
	className := u16("CharCheckGui")
	wc := wndClassEx{
		wndProc:    syscall.NewCallback(wndProc),
		instance:   inst,
		cursor:     cursor,
		background: colorBtnFace + 1,
		className:  className,
	}
	wc.size = uint32(unsafe.Sizeof(wc))
	pRegisterClassEx.Call(uintptr(unsafe.Pointer(&wc)))

	style := uintptr(wsOverlapped | wsCaption | wsSysMenu | wsMinimizeBox)
	rc := rect{0, 0, 560, 300}
	pAdjustWindowRectEx.Call(uintptr(unsafe.Pointer(&rc)), style, 0, 0)
	hwndMain, _, _ = pCreateWindowEx.Call(0,
		uintptr(unsafe.Pointer(className)), uintptr(unsafe.Pointer(u16("Ikemen GO キャラ読み込みチェッカー"))),
		style, 200, 200, uintptr(rc.right-rc.left), uintptr(rc.bottom-rc.top),
		0, 0, inst, 0)

	makeChild("STATIC", "キャラフォルダ:", 0, 12, 14, 300, 18, 0)
	hwndEdit = makeChild("EDIT", "", wsBorder|wsTabStop|esAutoHScroll, 12, 36, 430, 24, idEdit)
	hwndBrowse = makeChild("BUTTON", "参照...", wsTabStop, 452, 35, 96, 26, idBrowse)
	hwndStart = makeChild("BUTTON", "チェック開始", wsTabStop, 12, 76, 130, 32, idStart)
	hwndStop = makeChild("BUTTON", "中断", wsTabStop, 150, 76, 100, 32, idStop)
	hwndLogs = makeChild("BUTTON", "ログフォルダを開く", wsTabStop, 258, 76, 150, 32, idLogs)
	hwndStatus = makeChild("STATIC", "キャラフォルダを選んで「チェック開始」を押してください。", wsBorder, 12, 124, 536, 164, idStatus)
	pEnableWindow.Call(hwndStop, 0)

	if st, err := os.Stat(filepath.Join(exeDir, "chars")); err == nil && st.IsDir() {
		setText(hwndEdit, filepath.Join(exeDir, "chars"))
	}

	pSetTimer.Call(hwndMain, timerID, 500, 0)
	pShowWindow.Call(hwndMain, swShow)

	var m msg
	for {
		r, _, _ := pGetMessage.Call(uintptr(unsafe.Pointer(&m)), 0, 0, 0)
		if int32(r) <= 0 {
			break
		}
		pTranslateMessage.Call(uintptr(unsafe.Pointer(&m)))
		pDispatchMessage.Call(uintptr(unsafe.Pointer(&m)))
	}
}
