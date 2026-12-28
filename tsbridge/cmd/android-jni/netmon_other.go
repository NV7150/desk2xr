//go:build !android

package main

func updatePlatformDefaultRoute(ifName, gatewayIP string) {
	_ = ifName
	_ = gatewayIP
}

func platformDiagLogf(format string, args ...any) {
	_ = format
	_ = args
}
