package main

import (
	"encoding/binary"
	"errors"
	"fmt"
	"strings"
	"syscall"
	"unsafe"
)

func ptr(v *uint16) uintptr { return uintptr(unsafe.Pointer(v)) }
func str(v string) *uint16  { x, _ := syscall.UTF16PtrFromString(v); return x }

var setup = syscall.NewLazyDLL("setupapi.dll")
var hid = syscall.NewLazyDLL("hid.dll")
var kernel = syscall.NewLazyDLL("kernel32.dll")
var user = syscall.NewLazyDLL("user32.dll")

type guid [16]byte
type iface struct {
	Size     uint32
	Class    guid
	Flags    uint32
	Reserved uintptr
}

var errMissing = errors.New("Windows 尚未识别 CodexLink 控制接口")

func openData() (syscall.Handle, error) {
	var id guid
	getGuid := hid.NewProc("HidD_GetHidGuid")
	if getGuid.Find() != nil {
		return 0, errMissing
	}
	getGuid.Call(uintptr(unsafe.Pointer(&id)))
	dev, _, e := setup.NewProc("SetupDiGetClassDevsW").Call(uintptr(unsafe.Pointer(&id)), 0, 0, 18)
	if dev == ^uintptr(0) {
		return 0, e
	}
	defer setup.NewProc("SetupDiDestroyDeviceInfoList").Call(dev)
	var selected syscall.Handle
	for i := 0; ; i++ {
		var d iface
		d.Size = uint32(unsafe.Sizeof(d))
		ok, _, _ := setup.NewProc("SetupDiEnumDeviceInterfaces").Call(dev, 0, uintptr(unsafe.Pointer(&id)), uintptr(i), uintptr(unsafe.Pointer(&d)))
		if ok == 0 {
			break
		}
		var detail [2048]uint16
		detail[0] = 6
		if unsafe.Sizeof(uintptr(0)) == 8 {
			detail[0] = 8
		}
		ok, _, _ = setup.NewProc("SetupDiGetDeviceInterfaceDetailW").Call(dev, uintptr(unsafe.Pointer(&d)), uintptr(unsafe.Pointer(&detail[0])), 4096, 0, 0)
		if ok == 0 {
			continue
		}
		path := syscall.UTF16ToString(detail[2:])
		if !strings.Contains(strings.ToLower(path), "vid_18d1&pid_") {
			continue
		}
		fd, e := syscall.CreateFile(str(path), syscall.GENERIC_READ|syscall.GENERIC_WRITE, 3, nil, syscall.OPEN_EXISTING, syscall.FILE_FLAG_OVERLAPPED, 0)
		if e != nil {
			continue
		}
		var pp uintptr
		ok, _, _ = hid.NewProc("HidD_GetPreparsedData").Call(uintptr(fd), uintptr(unsafe.Pointer(&pp)))
		if ok == 0 {
			syscall.CloseHandle(fd)
			continue
		}
		var caps [64]uint16
		status, _, _ := hid.NewProc("HidP_GetCaps").Call(pp, uintptr(unsafe.Pointer(&caps[0])))
		hid.NewProc("HidD_FreePreparsedData").Call(pp)
		if status != 0x110000 || caps[0] != 1 || caps[1] != 0xffca || caps[2] != 513 || caps[3] != 513 {
			syscall.CloseHandle(fd)
			continue
		}
		if selected != 0 {
			syscall.CloseHandle(selected)
			syscall.CloseHandle(fd)
			return 0, fmt.Errorf("请仅连接一台 CodexLink")
		}
		selected = fd
	}
	if selected == 0 {
		return 0, errMissing
	}
	return selected, nil
}

type transport struct {
	fd     syscall.Handle
	seq    uint32
	ticket string
}

func (t *transport) io(data []byte, write bool) error {
	event, _, e := kernel.NewProc("CreateEventW").Call(0, 1, 0, 0)
	if event == 0 {
		return e
	}
	defer syscall.CloseHandle(syscall.Handle(event))
	ov := syscall.Overlapped{HEvent: syscall.Handle(event)}
	var n uint32
	var err error
	if write {
		err = syscall.WriteFile(t.fd, data, &n, &ov)
	} else {
		err = syscall.ReadFile(t.fd, data, &n, &ov)
	}
	if err != nil && err != syscall.ERROR_IO_PENDING {
		return err
	}
	if err != nil {
		result, _ := syscall.WaitForSingleObject(ov.HEvent, 4000)
		if result != syscall.WAIT_OBJECT_0 {
			kernel.NewProc("CancelIoEx").Call(uintptr(t.fd), uintptr(unsafe.Pointer(&ov)))
			kernel.NewProc("GetOverlappedResult").Call(uintptr(t.fd), uintptr(unsafe.Pointer(&ov)), uintptr(unsafe.Pointer(&n)), 1)
			return fmt.Errorf("USB 传输超时")
		}
		ok, _, e := kernel.NewProc("GetOverlappedResult").Call(uintptr(t.fd), uintptr(unsafe.Pointer(&ov)), uintptr(unsafe.Pointer(&n)), 0)
		if ok == 0 {
			return e
		}
	}
	if int(n) != len(data) {
		return fmt.Errorf("USB 报告长度无效")
	}
	return nil
}
func (t *transport) round(op byte, data []byte) (byte, []byte, error) {
	if op != 10 {
		data = append([]byte(t.ticket), data...)
	}
	if len(data) > 502 {
		return 0, nil, fmt.Errorf("消息过长")
	}
	b := make([]byte, 513)
	copy(b[1:], "CL")
	b[3] = 1
	b[4] = op
	t.seq++
	binary.LittleEndian.PutUint32(b[5:], t.seq)
	binary.LittleEndian.PutUint16(b[9:], uint16(len(data)))
	copy(b[11:], data)
	if e := t.io(b, true); e != nil {
		return 0, nil, e
	}
	if e := t.io(b, false); e != nil {
		return 0, nil, e
	}
	n := int(binary.LittleEndian.Uint16(b[9:]))
	if n > 502 || string(b[1:3]) != "CL" || b[3] != 1 || binary.LittleEndian.Uint32(b[5:]) != t.seq {
		return 0, nil, fmt.Errorf("USB 响应无效")
	}
	return b[4], b[11 : 11+n], nil
}
