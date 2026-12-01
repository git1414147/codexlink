package main

import (
	"os"
	"os/exec"
	"syscall"
)

func prepareProcess(cmd *exec.Cmd) { cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true} }
func main() {
	c, e := config()
	if e != nil || c[1] == "windows7" {
		os.Exit(1)
	}
	if startSSH(pipeConn{os.Stdin, os.Stdout}, c) != nil {
		os.Exit(1)
	}
}
