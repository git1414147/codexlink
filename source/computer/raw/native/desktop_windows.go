package main

import (
	"bytes"
	"fmt"
	"image"
	"image/jpeg"
	"strconv"
	"strings"
	"syscall"
	"unicode/utf16"
	"unsafe"
)

var gdi = syscall.NewLazyDLL("gdi32.dll")

func dimensions() (int, int) {
	w, _, _ := user.NewProc("GetSystemMetrics").Call(0)
	h, _, _ := user.NewProc("GetSystemMetrics").Call(1)
	return int(w), int(h)
}

type bitmapInfo struct {
	Size                   uint32
	W, H                   int32
	Planes, Bits           uint16
	Compression, ImageSize uint32
	X, Y                   int32
	Used, Important        uint32
	Color                  uint32
}

func screen() ([]byte, error) {
	w, h := dimensions()
	if w < 1 || h < 1 || w*h > 40000000 {
		return nil, fmt.Errorf("主屏尺寸无效")
	}
	root, _, _ := user.NewProc("GetDC").Call(0)
	if root == 0 {
		return nil, fmt.Errorf("无法读取当前桌面")
	}
	defer user.NewProc("ReleaseDC").Call(0, root)
	dc, _, _ := gdi.NewProc("CreateCompatibleDC").Call(root)
	if dc == 0 {
		return nil, fmt.Errorf("无法创建画布")
	}
	defer gdi.NewProc("DeleteDC").Call(dc)
	bitmap, _, _ := gdi.NewProc("CreateCompatibleBitmap").Call(root, uintptr(w), uintptr(h))
	if bitmap == 0 {
		return nil, fmt.Errorf("无法创建截图")
	}
	defer gdi.NewProc("DeleteObject").Call(bitmap)
	old, _, _ := gdi.NewProc("SelectObject").Call(dc, bitmap)
	copied, _, _ := gdi.NewProc("BitBlt").Call(dc, 0, 0, uintptr(w), uintptr(h), root, 0, 0, 0x40cc0020)
	gdi.NewProc("SelectObject").Call(dc, old)
	if copied == 0 {
		return nil, fmt.Errorf("当前桌面不可读取")
	}
	dst := image.NewRGBA(image.Rect(0, 0, w, h))
	info := bitmapInfo{Size: 40, W: int32(w), H: int32(-h), Planes: 1, Bits: 32}
	n, _, _ := gdi.NewProc("GetDIBits").Call(root, bitmap, 0, uintptr(h), uintptr(unsafe.Pointer(&dst.Pix[0])), uintptr(unsafe.Pointer(&info)), 0)
	if int(n) != h {
		return nil, fmt.Errorf("屏幕读取不完整")
	}
	for i := 0; i < len(dst.Pix); i += 4 {
		dst.Pix[i], dst.Pix[i+2] = dst.Pix[i+2], dst.Pix[i]
		dst.Pix[i+3] = 255
	}
	var out bytes.Buffer
	e := jpeg.Encode(&out, dst, &jpeg.Options{Quality: 65})
	return out.Bytes(), e
}
func vk(key uint16, unicode bool) error {
	// Both Windows builds target x86. INPUT consists of a 4-byte type and a 24-byte union.
	type input struct {
		Type     uint32
		VK, Scan uint16
		Flags    uint32
		Time     uint32
		Extra    uintptr
		Pad      [8]byte
	}
	pair := [2]input{{Type: 1}, {Type: 1, Flags: 2}}
	for i := range pair {
		if unicode {
			pair[i].Scan = key
			pair[i].Flags |= 4
		} else {
			pair[i].VK = key
		}
	}
	ok, _, _ := user.NewProc("SendInput").Call(2, uintptr(unsafe.Pointer(&pair[0])), unsafe.Sizeof(pair[0]))
	if ok != 2 {
		return fmt.Errorf("当前窗口拒绝输入")
	}
	return nil
}
func desktop(cmd string) ([]byte, error) {
	if cmd == "screen" {
		return screen()
	}
	if strings.HasPrefix(cmd, "text ") {
		for _, c := range utf16.Encode([]rune(cmd[5:])) {
			if e := vk(c, true); e != nil {
				return nil, e
			}
		}
		return nil, nil
	}
	a := strings.Fields(cmd)
	if len(a) == 2 && a[0] == "key" {
		keys := map[string]uint16{"ENTER": 13, "TAB": 9, "ESC": 27, "BACKSPACE": 8, "DELETE": 46, "LEFT": 37, "UP": 38, "RIGHT": 39, "DOWN": 40, "HOME": 36, "END": 35, "PGUP": 33, "PGDN": 34, "F5": 116}
		if k, ok := keys[strings.ToUpper(a[1])]; ok {
			return nil, vk(k, false)
		}
	}
	if len(a) == 3 && a[0] == "click" {
		x, e := strconv.Atoi(a[1])
		y, e2 := strconv.Atoi(a[2])
		w, h := dimensions()
		if e != nil || e2 != nil || x < 0 || y < 0 || x >= w || y >= h {
			return nil, fmt.Errorf("坐标超出主屏范围")
		}
		ok, _, _ := user.NewProc("SetCursorPos").Call(uintptr(x), uintptr(y))
		if ok == 0 {
			return nil, fmt.Errorf("当前桌面不可控制")
		}
		user.NewProc("mouse_event").Call(2, 0, 0, 0, 0)
		user.NewProc("mouse_event").Call(4, 0, 0, 0, 0)
		return nil, nil
	}
	return nil, fmt.Errorf("不支持的桌面操作")
}
