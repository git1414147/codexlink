package main

import (
	"fmt"
	"github.com/ebitengine/purego"
	"unsafe"
)

type macUSB struct {
	dev, manager uintptr
	set, get     func(uintptr, int32, uintptr, *byte, int) int32
	close        func(uintptr, uint32) int32
	release      func(uintptr)
}

func openUSB() (usbIO, error) {
	cf, e := purego.Dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", purego.RTLD_LAZY)
	if e != nil {
		return nil, e
	}
	io, e := purego.Dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", purego.RTLD_LAZY)
	if e != nil {
		return nil, e
	}
	var create func(uintptr, uint32) uintptr
	var match func(uintptr, uintptr)
	var devices func(uintptr) uintptr
	var count func(uintptr) int
	var values func(uintptr, *uintptr)
	var prop func(uintptr, uintptr) uintptr
	var str func(uintptr, string, uint32) uintptr
	var number func(uintptr, int32, *int32) bool
	var open func(uintptr, uint32) int32
	var retain func(uintptr) uintptr
	m := &macUSB{}
	for _, v := range []struct {
		f   interface{}
		lib uintptr
		n   string
	}{
		{&create, io, "IOHIDManagerCreate"}, {&match, io, "IOHIDManagerSetDeviceMatching"}, {&devices, io, "IOHIDManagerCopyDevices"},
		{&count, cf, "CFSetGetCount"}, {&values, cf, "CFSetGetValues"}, {&prop, io, "IOHIDDeviceGetProperty"}, {&str, cf, "CFStringCreateWithCString"},
		{&number, cf, "CFNumberGetValue"}, {&open, io, "IOHIDDeviceOpen"}, {&m.close, io, "IOHIDDeviceClose"}, {&retain, cf, "CFRetain"},
		{&m.release, cf, "CFRelease"}, {&m.set, io, "IOHIDDeviceSetReport"}, {&m.get, io, "IOHIDDeviceGetReport"}} {
		if v.n != "IOHIDDeviceGetReport" {
			purego.RegisterLibFunc(v.f, v.lib, v.n)
		}
	}
	m.manager = create(0, 0)
	match(m.manager, 0)
	set := devices(m.manager)
	if set == 0 {
		m.release(m.manager)
		return nil, fmt.Errorf("找不到 USB 设备")
	}
	defer m.release(set)
	ids := make([]uintptr, count(set))
	if len(ids) > 0 {
		values(set, &ids[0])
	}
	attr := func(d uintptr, name string) int32 {
		k := str(0, name, 0x08000100)
		defer m.release(k)
		n := prop(d, k)
		var val int32
		if n != 0 {
			number(n, 3, &val)
		}
		return val
	}
	for _, d := range ids {
		if attr(d, "VendorID") == 0x18d1 && attr(d, "PrimaryUsagePage") == 0xffca && attr(d, "PrimaryUsage") == 1 && open(d, 0) == 0 {
			m.dev = retain(d)
			break
		}
	}
	if m.dev == 0 {
		m.release(m.manager)
		return nil, fmt.Errorf("找不到可访问的 CodexLink USB 接口")
	}
	purego.RegisterLibFunc(&macGet, io, "IOHIDDeviceGetReport")
	return m, nil
}

var macGet func(uintptr, int32, uintptr, *byte, *int) int32

func (m *macUSB) Close() error { m.close(m.dev, 0); m.release(m.dev); m.release(m.manager); return nil }
func (m *macUSB) exchange(b []byte) ([]byte, error) {
	if m.set(m.dev, 2, 0, &b[0], len(b)) != 0 {
		return nil, fmt.Errorf("USB 写入失败")
	}
	out := make([]byte, 512)
	n := len(out)
	if macGet(m.dev, 2, 0, &out[0], &n) != 0 || n != 512 {
		return nil, fmt.Errorf("USB 读取失败")
	}
	return out, nil
}

var _ unsafe.Pointer
