//go:build android

package main

/*
#cgo LDFLAGS: -llog
#include <android/log.h>
#include <stdlib.h>

static inline void d2x_android_log(const char* msg) {
    __android_log_write(ANDROID_LOG_INFO, "Desk2XRGo", msg);
}
*/
import "C"

import (
	"fmt"
	"unsafe"

	"tailscale.com/net/netmon"
)

func updatePlatformDefaultRoute(ifName, gatewayIP string) {
	netmon.UpdateLastKnownDefaultRouteInterface(ifName)
	netmon.UpdateLastKnownDefaultGateway(gatewayIP)
}

func platformDiagLogf(format string, args ...any) {
	msg := fmt.Sprintf(format, args...)
	if len(msg) > 512 {
		msg = msg[:512]
	}
	cs := C.CString(msg)
	C.d2x_android_log(cs)
	C.free(unsafe.Pointer(cs))
}
