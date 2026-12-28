//go:build windows

package main

import (
	"syscall"
)

const processSynchronize = 0x00100000

func checkProcessAliveImpl(pid int) bool {
	h, err := syscall.OpenProcess(processSynchronize, false, uint32(pid))
	if err != nil {
		return false
	}
	defer syscall.CloseHandle(h)
	r, err := syscall.WaitForSingleObject(h, 0)
	if err != nil {
		return false
	}
	return r == syscall.WAIT_TIMEOUT
}
