//go:build linux

package main

import "syscall"

// MPlayer must not outlive the backend if the backend is killed abruptly.
func playerSysProcAttr() *syscall.SysProcAttr {
	return &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM}
}
