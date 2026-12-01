//go:build linux || darwin

package main

import (
	"bufio"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"fmt"
	"io"
	"math/big"
	"net"
 "syscall"
 "syscall"
	"os"
	"os/exec"
	"time"
)

func prepareProcess(cmd *exec.Cmd) {}

type usbIO interface {
	exchange([]byte) ([]byte, error)
	Close() error
}

func run() error {
	cfg, e := config()
	if e != nil {
		return e
	}
	dev, e := openUSB()
	if e != nil {
		return e
	}
	defer dev.Close()
	fmt.Print("允许 CodexLink 通过 USB 使用当前账户的终端？输入 YES 允许，关闭窗口即可断开：")
	var yes string
	fmt.Fscan(bufio.NewReader(os.Stdin), &yes)
	if yes != "YES" {
		return fmt.Errorf("已取消")
	}
	n, e := rand.Int(rand.Reader, big.NewInt(1000000))
	if e != nil {
		return e
	}
	code := fmt.Sprintf("%06d", n.Int64())
	fmt.Println("配对码", code)
	hello := []byte(fmt.Sprintf("%s %x", cfg[0], sha256.Sum256([]byte(cfg[0]+code))))
	seq := uint32(0)
	xfer := func(op byte, data []byte) (byte, []byte, error) {
		seq++
		b := make([]byte, 512)
		copy(b, "CL")
		b[2] = 1
		b[3] = op
		binary.LittleEndian.PutUint32(b[4:], seq)
		if op != 10 {
			data = append([]byte(cfg[0]), data...)
		}
		binary.LittleEndian.PutUint16(b[8:], uint16(len(data)))
		copy(b[10:], data)
		q, e := dev.exchange(b)
		if e != nil {
			return 0, nil, e
		}
		if len(q) != 512 || string(q[:2]) != "CL" || q[2] != 1 || binary.LittleEndian.Uint32(q[4:]) != seq {
			return 0, nil, fmt.Errorf("USB 响应无效")
		}
		size := int(binary.LittleEndian.Uint16(q[8:]))
		if size > 502 {
			return 0, nil, fmt.Errorf("USB 长度无效")
		}
		return q[3], q[10 : 10+size], nil
	}
	for {
		op, b, e := xfer(10, hello)
		if e != nil {
			return e
		}
		if op == 0 {
			return fmt.Errorf("配对已结束")
		}
		if op == 20 && string(b) == code {
			break
		}
		time.Sleep(200 * time.Millisecond)
	}
	op, b, e := xfer(16, nil)
	fmt.Println("USB 已连接。关闭本窗口结束控制。")
	var bridge net.Conn
	defer func() {
		if bridge != nil {
			bridge.Close()
		}
	}()
	for e == nil && op != 0 {
		if op == 27 {
			if bridge != nil {
				bridge.Close()
			}
			fds, err := syscall.Socketpair(syscall.AF_UNIX,syscall.SOCK_STREAM,0)
            if err!=nil{return err}
            a:=os.NewFile(uintptr(fds[0]),"usb-a"); z:=os.NewFile(uintptr(fds[1]),"usb-b")
            local,err:=net.FileConn(a); a.Close(); if err!=nil{z.Close();return err}
            remote,err:=net.FileConn(z); z.Close(); if err!=nil{local.Close();return err}
			bridge = local
			go startSSH(remote, cfg)
		}
		if op == 26 && bridge != nil {
			bridge.Close()
			bridge = nil
		}
		if op == 25 && bridge != nil {
			bridge.SetWriteDeadline(time.Now().Add(2 * time.Second))
			_, e = bridge.Write(b)
			if e != nil {
				return e
			}
		}
		next := byte(11)
		var payload []byte
		if bridge != nil {
			bridge.SetReadDeadline(time.Now().Add(5 * time.Millisecond))
			buf := make([]byte, 470)
			n, err := bridge.Read(buf)
			if n > 0 {
				next = 15
				payload = buf[:n]
			} else if err == io.EOF {
				bridge.Close()
				bridge = nil
				next = 17
			} else if err != nil {
				if timeout, ok := err.(net.Error); !ok || !timeout.Timeout() {
					return err
				}
			}
		} else {
			time.Sleep(70 * time.Millisecond)
		}
		op, b, e = xfer(next, payload)
	}
	return e
}
func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
