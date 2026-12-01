package main

import (
	"bytes"
	"context"
	"encoding/base64"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"runtime"
	"strings"
	"time"

	"golang.org/x/crypto/ssh"
)

func startSSH(stream net.Conn, cfg []string) error {
	defer stream.Close()
	allow, _, _, _, err := ssh.ParseAuthorizedKey([]byte(cfg[2]))
	if err != nil {
		return err
	}
	private, err := base64.StdEncoding.DecodeString(cfg[3])
	if err != nil {
		return err
	}
	signer, err := ssh.ParsePrivateKey(private)
	if err != nil {
		return err
	}
	settings := &ssh.ServerConfig{MaxAuthTries: 3, PublicKeyCallback: func(user ssh.ConnMetadata, key ssh.PublicKey) (*ssh.Permissions, error) {
		if user.User() != "usb" || !bytes.Equal(allow.Marshal(), key.Marshal()) {
			return nil, fmt.Errorf("invalid USB identity")
		}
		return nil, nil
	}}
	settings.AddHostKey(signer)
	connection, channels, requests, err := ssh.NewServerConn(stream, settings)
	if err != nil {
		return err
	}
	defer connection.Close()
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go ssh.DiscardRequests(requests)
	for next := range channels {
		if next.ChannelType() != "session" {
			next.Reject(ssh.UnknownChannelType, "sessions only")
			continue
		}
		ch, req, err := next.Accept()
		if err != nil {
			return err
		}
		go commandSession(ctx, ch, req)
	}
	return nil
}
func commandSession(ctx context.Context, ch ssh.Channel, requests <-chan *ssh.Request) {
	defer ch.Close()
	for req := range requests {
		var args []string
		var executable string
		if runtime.GOOS == "windows" {
			executable = os.Getenv("ComSpec")
			args = []string{"/D", "/Q"}
		} else {
			executable = "/bin/sh"
		}
		switch req.Type {
		case "exec":
			var request struct{ Command string }
			if ssh.Unmarshal(req.Payload, &request) != nil {
				req.Reply(false, nil)
				return
			}
			if runtime.GOOS == "windows" {
				args = append(args, "/C", request.Command)
			} else {
				args = []string{"-c", request.Command}
			}
		case "shell":
		default:
			req.Reply(false, nil)
			continue
		}
		cmd := exec.CommandContext(ctx, executable, args...)
		if dir, err := os.UserHomeDir(); err == nil {
			cmd.Dir = dir
		}
		cmd.Stdout = ch
		cmd.Stderr = ch.Stderr()
		input, err := cmd.StdinPipe()
		if err != nil {
			req.Reply(false, nil)
			return
		}
		prepareProcess(cmd)
		if err = cmd.Start(); err != nil {
			req.Reply(false, nil)
			return
		}
		req.Reply(true, nil)
		go func() { io.Copy(input, ch); input.Close() }()
		err = cmd.Wait()
		code := uint32(0)
		if err != nil {
			code = 1
			if e, ok := err.(*exec.ExitError); ok && e.ExitCode() >= 0 {
				code = uint32(e.ExitCode())
			}
		}
		ch.SendRequest("exit-status", false, ssh.Marshal(struct{ Status uint32 }{code}))
		return
	}
}

type pipeConn struct {
	io.Reader
	io.Writer
}
type addr string

func (a addr) Network() string                        { return "usb" }
func (a addr) String() string                         { return string(a) }
func (p pipeConn) Close() error                       { return nil }
func (p pipeConn) LocalAddr() net.Addr                { return addr("pc") }
func (p pipeConn) RemoteAddr() net.Addr               { return addr("codexlink") }
func (p pipeConn) SetDeadline(t time.Time) error      { return nil }
func (p pipeConn) SetReadDeadline(t time.Time) error  { return nil }
func (p pipeConn) SetWriteDeadline(t time.Time) error { return nil }
func config() ([]string, error) {
	b, err := os.ReadFile("PAIR.CFG")
	if err != nil {
		return nil, err
	}
	fields := strings.Split(strings.TrimSpace(string(b)), "\n")
	if len(fields) != 4 || len(fields[0]) != 32 {
		return nil, fmt.Errorf("invalid PAIR.CFG")
	}
	return fields, nil
}
