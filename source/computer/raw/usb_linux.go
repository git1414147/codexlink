package main

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

type linuxUSB struct{ *os.File }

func openUSB() (usbIO, error) {
	paths, _ := filepath.Glob("/sys/class/hidraw/hidraw*")
	for _, p := range paths {
		d, _ := os.ReadFile(p + "/device/report_descriptor")
		u, _ := os.ReadFile(p + "/device/uevent")
		if !bytes.HasPrefix(d, []byte{6, 0xca, 0xff, 9, 1}) || !strings.Contains(strings.ToUpper(string(u)), ":000018D1:") {
			continue
		}
		f, e := os.OpenFile("/dev/"+filepath.Base(p), os.O_RDWR|syscall.O_NONBLOCK, 0)
		if e != nil {
			return nil, fmt.Errorf("USB 设备访问失败：%w；请给当前用户授予该 hidraw 设备的读写权限", e)
		}
		return linuxUSB{f}, nil
	}
	return nil, fmt.Errorf("找不到 CodexLink USB 接口")
}
func (d linuxUSB) exchange(b []byte) ([]byte, error) {
	d.SetDeadline(time.Now().Add(4 * time.Second))
	if _, e := d.Write(append([]byte{0}, b...)); e != nil {
		return nil, e
	}
	out := make([]byte, 512)
	n, e := d.Read(out)
	return out[:n], e
}
