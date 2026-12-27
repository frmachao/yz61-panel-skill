//go:build !linux

package main

import "syscall"

func playerSysProcAttr() *syscall.SysProcAttr { return nil }
