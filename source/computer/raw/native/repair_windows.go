package main

import (
	"crypto/sha256"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
	"unsafe"
)

type devinfo struct {
	Size     uint32
	Class    guid
	Instance uint32
	Reserved uintptr
}

var cfgmgr = syscall.NewLazyDLL("cfgmgr32.dll")

func inspect(broken func(uintptr, *devinfo) error) (bool, error) {
	dev, _, e := setup.NewProc("SetupDiGetClassDevsW").Call(0, ptr(str("USB")), 0, 6)
	if dev == ^uintptr(0) {
		return false, e
	}
	defer setup.NewProc("SetupDiDestroyDeviceInfoList").Call(dev)
	for i := 0; ; i++ {
		var d devinfo
		d.Size = uint32(unsafe.Sizeof(d))
		p := uintptr(unsafe.Pointer(&d))
		ok, _, _ := setup.NewProc("SetupDiEnumDeviceInfo").Call(dev, uintptr(i), p)
		if ok == 0 {
			break
		}
		var id [512]uint16
		ok, _, _ = setup.NewProc("SetupDiGetDeviceInstanceIdW").Call(dev, p, uintptr(unsafe.Pointer(&id[0])), 512, 0)
		name := strings.ToUpper(syscall.UTF16ToString(id[:]))
		if ok == 0 || !strings.HasPrefix(name, "USB\\VID_18D1&PID_") || !strings.Contains(name, "&MI_") {
			continue
		}
		matched := false
		for _, pid := range []string{"4EE4", "D004", "4D04", "4EE2"} {
			if strings.HasPrefix(name, "USB\\VID_18D1&PID_"+pid+"&") {
				matched = true
			}
		}
		if !matched {
			continue
		}
		var ids [2048]uint16
		ok, _, _ = setup.NewProc("SetupDiGetDeviceRegistryPropertyW").Call(dev, p, 2, 0, uintptr(unsafe.Pointer(&ids[0])), 4096, 0)
		if ok == 0 {
			continue
		}
		hidClass := false
		for pos := 0; pos < len(ids) && ids[pos] != 0; {
			end := pos
			for end < len(ids) && ids[end] != 0 {
				end++
			}
			if strings.HasPrefix(strings.ToLower(syscall.UTF16ToString(ids[pos:end])), "usb\\class_03") {
				hidClass = true
			}
			pos = end + 1
		}
		if !hidClass {
			continue
		}
		var state, problem uint32
		rc, _, _ := cfgmgr.NewProc("CM_Get_DevNode_Status").Call(uintptr(unsafe.Pointer(&state)), uintptr(unsafe.Pointer(&problem)), uintptr(d.Instance), 0)
		if rc == 0 && state&0x400 != 0 && (problem == 28 || problem == 31 || problem == 39 || problem == 37) {
			if broken != nil {
				return true, broken(dev, &d)
			}
			return true, nil
		}
	}
	return false, nil
}
func systemDir() string {
	var buf [512]uint16
	kernel.NewProc("GetSystemWindowsDirectoryW").Call(uintptr(unsafe.Pointer(&buf[0])), 512)
	win := syscall.UTF16ToString(buf[:])
	d := filepath.Join(win, "Sysnative")
	if _, e := os.Stat(filepath.Join(d, "pnputil.exe")); e == nil {
		return d
	}
	return filepath.Join(win, "System32")
}
func regValue(name string) (string, uint32) {
	var h syscall.Handle
	const key = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"
	if syscall.RegOpenKeyEx(syscall.HKEY_LOCAL_MACHINE, str(key), 0, 0x20119, &h) != nil {
		return "", 0
	}
	defer syscall.RegCloseKey(h)
	var typ, n uint32
	n = 256
	var v [128]uint16
	if syscall.RegQueryValueEx(h, str(name), nil, &typ, (*byte)(unsafe.Pointer(&v[0])), &n) != nil {
		return "", 0
	}
	if typ == 4 {
		return "", uint32(v[0]) | uint32(v[1])<<16
	}
	return syscall.UTF16ToString(v[:]), 0
}
func matchingPack() bool {
	build, _ := regValue("CurrentBuildNumber")
	_, ubr := regValue("UBR")
	arch := os.Getenv("PROCESSOR_ARCHITEW6432")
	if arch == "" {
		arch = os.Getenv("PROCESSOR_ARCHITECTURE")
	}
	return build == packBuild && ubr == packUBR && strings.EqualFold(arch, packArch)
}
func elevated(tool, args string) error {
	type launch struct {
		Size, Mask              uint32
		Window                  uintptr
		Verb, File, Params, Dir *uint16
		Show                    int32
		Instance, IdList        uintptr
		Class                   *uint16
		ClassKey                uintptr
		Hotkey                  uint32
		Icon, Process           uintptr
	}
	x := launch{Mask: 0x40, Verb: str("runas"), File: str(filepath.Join(systemDir(), tool)), Params: str(args), Show: 0}
	x.Size = uint32(unsafe.Sizeof(x))
	ok, _, e := syscall.NewLazyDLL("shell32.dll").NewProc("ShellExecuteExW").Call(uintptr(unsafe.Pointer(&x)))
	if ok == 0 {
		return fmt.Errorf("未完成驱动修复授权：%v", e)
	}
	defer syscall.CloseHandle(syscall.Handle(x.Process))
	r, e := syscall.WaitForSingleObject(syscall.Handle(x.Process), 120000)
	if e != nil || r != 0 {
		return fmt.Errorf("驱动修复超时")
	}
	var exit uint32
	if e = syscall.GetExitCodeProcess(syscall.Handle(x.Process), &exit); e != nil || (exit != 0 && exit != 3010) {
		return fmt.Errorf("Windows 未能安装匹配的驱动（%d）", exit)
	}
	return nil
}
func ensureHID(exe string) error {
	for i := 0; i < 8; i++ {
		fd, e := openData()
		if e == nil {
			syscall.CloseHandle(fd)
			return nil
		}
		time.Sleep(250 * time.Millisecond)
	}
	needed, e := inspect(nil)
	if e != nil {
		return e
	}
	if !needed {
		return fmt.Errorf("未识别到可用的 CodexLink 控制接口。请保持 USB 连接并重新打开控制盘")
	}
	dir := systemDir()
	var inf string
	if matchingPack() {
		cab := filepath.Join(filepath.Dir(exe), "HID.CAB")
		b, e := os.ReadFile(cab)
		if e == nil && fmt.Sprintf("%x", sha256.Sum256(b)) == packHash {
			tmp, e := os.MkdirTemp("", "CodexLink-HID-")
			if e != nil {
				return e
			}
			defer os.RemoveAll(tmp)
			cmd := exec.Command(filepath.Join(dir, "expand.exe"), "-F:*", cab, tmp)
			cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
			if cmd.Run() == nil {
				inf = filepath.Join(tmp, "input.inf")
			}
		}
	}
	if inf == "" {
		// Use only this system's current inbox INF and its own signed driver store.
		orig := filepath.Join(filepath.Dir(dir), "INF", "input.inf")
		if _, e := os.Stat(orig); e == nil {
			inf = orig
		} else {
			candidates, _ := filepath.Glob(filepath.Join(dir, "DriverStore", "FileRepository", "input.inf_*", "input.inf"))
			if len(candidates) == 1 {
				inf = candidates[0]
			}
		}
	}
	if inf == "" {
		return fmt.Errorf("本机没有匹配的 HID 驱动源。请使用与此 Windows 构建和架构匹配的系统安装介质修复 USB HID")
	}
	// Windows performs signature checks and shows UAC itself. The control client stays unprivileged.
	if e = elevated("pnputil.exe", "-i -a "+syscall.EscapeArg(inf)); e != nil {
		return e
	}
	for i := 0; i < 20; i++ {
		fd, e := openData()
		if e == nil {
			syscall.CloseHandle(fd)
			return nil
		}
		time.Sleep(250 * time.Millisecond)
	}
	return fmt.Errorf("Windows 已处理驱动安装，但尚未识别控制接口。请重新插入 USB，有重启提示时先重启电脑")
}
