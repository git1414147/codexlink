package main

import (
	"bytes"
	"compress/gzip"
	"crypto/rand"
	"crypto/sha256"
	"fmt"
	"io"
	"math/big"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

func popup(message string, style uintptr) uintptr {
	r, _, _ := user.NewProc("MessageBoxW").Call(0, ptr(str(message)), ptr(str("CodexLink · USB 电脑控制")), style)
	return r
}

type helper struct {
	p      *exec.Cmd
	job    syscall.Handle
	input  io.WriteCloser
	out    chan []byte
	cancel chan struct{}
	once   sync.Once
}

func (h *helper) close() {
	h.once.Do(func() { syscall.CloseHandle(h.job); close(h.cancel); h.input.Close(); h.p.Wait() })
}
func startTerminal() (*helper, error) {
	if len(terminal) == 0 {
		return nil, fmt.Errorf("此版本仅支持屏幕")
	}
	path, _ := filepath.Abs("terminal.exe")
	if _, e := os.Stat(path); os.IsNotExist(e) {
		z, e := gzip.NewReader(bytes.NewReader(terminal))
		if e != nil {
			return nil, e
		}
		f, e := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0700)
		if e != nil {
			return nil, e
		}
		_, e = io.Copy(f, z)
		f.Close()
		z.Close()
		if e != nil {
			return nil, e
		}
	}
	p := exec.Command(path)
	p.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	in, e := p.StdinPipe()
	if e != nil {
		return nil, e
	}
	out, e := p.StdoutPipe()
	if e != nil {
		return nil, e
	}
	job, _, e := kernel.NewProc("CreateJobObjectW").Call(0, 0)
	if job == 0 {
		return nil, e
	}
	// 32-bit JOBOBJECT_EXTENDED_LIMIT_INFORMATION.
	var info [112]byte
	info[17] = 0x20
	ok, _, e := kernel.NewProc("SetInformationJobObject").Call(job, 9, uintptr(unsafe.Pointer(&info[0])), 112)
	if ok == 0 {
		syscall.CloseHandle(syscall.Handle(job))
		return nil, e
	}
	if e = p.Start(); e != nil {
		syscall.CloseHandle(syscall.Handle(job))
		return nil, e
	}
	proc, e := syscall.OpenProcess(0x101|0x400, false, uint32(p.Process.Pid))
	if e == nil {
		ok, _, e = kernel.NewProc("AssignProcessToJobObject").Call(job, uintptr(proc))
		syscall.CloseHandle(proc)
	} else {
		ok = 0
	}
	if ok == 0 {
		p.Process.Kill()
		p.Wait()
		syscall.CloseHandle(syscall.Handle(job))
		return nil, e
	}
	h := &helper{p: p, job: syscall.Handle(job), input: in, out: make(chan []byte, 8), cancel: make(chan struct{})}
	go func() {
		defer close(h.out)
		for {
			buf := make([]byte, 470)
			n, e := out.Read(buf)
			if n > 0 {
				select {
				case h.out <- buf[:n]:
				case <-h.cancel:
					return
				}
			}
			if e != nil {
				return
			}
		}
	}()
	return h, nil
}
func operate(cfg []string, code string, stop <-chan struct{}, update func(string)) error {
	fd, e := openData()
	if e != nil {
		return e
	}
	defer syscall.CloseHandle(fd)
	t := transport{fd: fd, ticket: cfg[0]}
	hello := []byte(fmt.Sprintf("%s %x", cfg[0], sha256.Sum256([]byte(cfg[0]+code))))
	for {
		select {
		case <-stop:
			return nil
		default:
		}
		op, b, e := t.round(10, hello)
		if e != nil {
			return e
		}
		if op == 0 {
			return fmt.Errorf("配对窗口已结束")
		}
		if op == 20 && string(b) == code {
			break
		}
		time.Sleep(160 * time.Millisecond)
	}
	op, b, e := t.round(16, nil)
	if e != nil {
		return e
	}
	update("已通过 USB 连接 · " + os.Getenv("USERNAME") + "\r\n关闭此窗口即可断开。")
	var h *helper
	defer func() {
		if h != nil {
			h.close()
		}
	}()
	for op != 0 && e == nil {
		select {
		case <-stop:
			t.round(19, nil)
			return nil
		default:
		}
		switch op {
		case 27:
			if h != nil {
				h.close()
			}
			h, e = startTerminal()
			if e != nil {
				return e
			}
		case 26:
			if h != nil {
				h.close()
				h = nil
			}
		case 25:
			if h != nil {
				if _, e = h.input.Write(b); e != nil {
					return e
				}
			}
		case 21:
			data, err := desktop(string(b))
			if err != nil {
				op, b, e = t.round(14, []byte(err.Error()))
				continue
			}
			for len(data) > 0 {
				select {
				case <-stop:
					t.round(19, nil)
					return nil
				default:
				}
				n := len(data)
				if n > 470 {
					n = 470
				}
				r, _, err := t.round(12, data[:n])
				if err != nil {
					return err
				}
				if r == 0 {
					return nil
				}
				data = data[n:]
			}
			op, b, e = t.round(13, nil)
			continue
		}
		var payload []byte
		next := byte(11)
		if h != nil {
			select {
			case chunk, ok := <-h.out:
				if ok {
					next = 15
					payload = chunk
				} else {
					h.close()
					h = nil
					next = 17
				}
			case <-time.After(4 * time.Millisecond):
			}
		} else {
			time.Sleep(75 * time.Millisecond)
		}
		op, b, e = t.round(next, payload)
	}
	return e
}

type wndClass struct {
	Style                         uint32
	Proc                          uintptr
	ClassExtra, WndExtra          int32
	Instance, Icon, Cursor, Brush uintptr
	Menu, Class                   *uint16
}
type msg struct {
	Window  uintptr
	Msg     uint32
	W, L    uintptr
	Time    uint32
	X, Y    int32
	Private uint32
}

func approved(cfg []string) error {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	user.NewProc("SetProcessDPIAware").Call()
	scope := "当前账户的终端和主屏幕"
	if len(terminal) == 0 {
		scope = "当前主屏幕"
	}
	if popup("允许 CodexLink 通过 USB 查看并操作"+scope+"？", 0x124) != 6 {
		return nil
	}
	n, e := rand.Int(rand.Reader, big.NewInt(1000000))
	if e != nil {
		return e
	}
	code := fmt.Sprintf("%06d", n.Int64())
	stop := make(chan struct{})
	done := make(chan struct{})
	updates := make(chan string, 2)
	var label uintptr
	var closed bool
	proc := syscall.NewCallback(func(w uintptr, m uint32, a, b uintptr) uintptr {
		switch m {
		case 0x10, 0x111:
			if !closed {
				closed = true
				close(stop)
				user.NewProc("DestroyWindow").Call(w)
			}
			return 0
		case 2:
			user.NewProc("PostQuitMessage").Call(0)
			return 0
		case 0x8001:
			select {
			case text := <-updates:
				user.NewProc("SetWindowTextW").Call(label, ptr(str(text)))
			default:
			}
			return 0
		}
		r, _, _ := user.NewProc("DefWindowProcW").Call(w, uintptr(m), a, b)
		return r
	})
	instance, _, _ := kernel.NewProc("GetModuleHandleW").Call(0)
	cls := str("CodexLinkUSBControl")
	wc := wndClass{Proc: proc, Instance: instance, Brush: 16, Class: cls}
	if v, _, e := user.NewProc("RegisterClassW").Call(uintptr(unsafe.Pointer(&wc))); v == 0 {
		return e
	}
	create := user.NewProc("CreateWindowExW")
	win, _, e := create.Call(0, ptr(cls), ptr(str("CodexLink · USB 电脑控制")), 0x10CA0000, 0x80000000, 0x80000000, 470, 180, 0, 0, instance, 0)
	if win == 0 {
		return e
	}
	label, _, _ = create.Call(0, ptr(str("STATIC")), ptr(str("请在管理页输入配对码    "+code+"\r\n\r\n等待确认中。")), 0x50000000, 20, 15, 420, 68, win, 0, instance, 0)
	create.Call(0, ptr(str("BUTTON")), ptr(str("关闭")), 0x50010000, 332, 87, 94, 30, win, 1, instance, 0)
	post := func(s string) {
		select {
		case updates <- s:
			user.NewProc("PostMessageW").Call(win, 0x8001, 0, 0)
		case <-stop:
		}
	}
	go func() {
		defer close(done)
		e := operate(cfg, code, stop, post)
		s := "USB 会话已结束，可以关闭此窗口。"
		if e != nil {
			s += "\r\n" + e.Error()
		}
		post(s)
	}()
	var m msg
	for {
		v, _, _ := user.NewProc("GetMessageW").Call(uintptr(unsafe.Pointer(&m)), 0, 0, 0)
		if int32(v) <= 0 {
			break
		}
		user.NewProc("TranslateMessage").Call(uintptr(unsafe.Pointer(&m)))
		user.NewProc("DispatchMessageW").Call(uintptr(unsafe.Pointer(&m)))
	}
	select {
	case <-done:
	case <-time.After(5 * time.Second):
	}
	return nil
}
func copyFile(src, dst string) error {
	in, e := os.Open(src)
	if e != nil {
		return e
	}
	defer in.Close()
	out, e := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if e != nil {
		return e
	}
	_, e = io.Copy(out, in)
	ce := out.Close()
	if e == nil {
		return ce
	}
	return e
}
func mainApp() error {
	exe, e := os.Executable()
	if e != nil {
		return e
	}
	dir := filepath.Dir(exe)
	if len(os.Args) == 2 && os.Args[1] == "--check" {
		fd, e := openData()
		if e != nil {
			return e
		}
		syscall.CloseHandle(fd)
		return nil
	}
	if len(os.Args) == 1 {
		// Only an actual CodexLink HID device with a driver problem warrants elevation.
		if e = ensureHID(exe); e != nil {
			return e
		}
		tmp, e := os.MkdirTemp("", "CodexLink-")
		if e != nil {
			return e
		}
		defer func() {
			for _, n := range []string{"CodexLink.exe", "PAIR.CFG", "terminal.exe"} {
				os.Remove(filepath.Join(tmp, n))
			}
			os.Remove(tmp)
		}()
		local := filepath.Join(tmp, "CodexLink.exe")
		if e = copyFile(exe, local); e != nil {
			return e
		}
		if e = copyFile(filepath.Join(dir, "PAIR.CFG"), filepath.Join(tmp, "PAIR.CFG")); e != nil {
			return e
		}
		p := exec.Command(local, "--session")
		p.Dir = tmp
		return p.Run()
	}
	if len(os.Args) != 2 || os.Args[1] != "--session" {
		return fmt.Errorf("参数无效")
	}
	b, e := os.ReadFile(filepath.Join(dir, "PAIR.CFG"))
	if e != nil {
		return e
	}
	cfg := strings.Split(strings.TrimSpace(string(b)), "\n")
	if len(cfg) != 4 || len(cfg[0]) != 32 {
		return fmt.Errorf("控制盘配对信息无效")
	}
	return approved(cfg)
}
func main() {
	if e := mainApp(); e != nil {
		if len(os.Args) == 2 && os.Args[1] == "--check" {
			os.Exit(1)
		}
		popup(e.Error(), 0x10)
		os.Exit(1)
	}
}
