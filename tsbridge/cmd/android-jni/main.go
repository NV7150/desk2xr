package main

/*
#include <jni.h>
#include <stdlib.h>

static inline const char* d2x_get_utf(JNIEnv* env, jstring s) {
    return s ? (*env)->GetStringUTFChars(env, s, NULL) : NULL;
}
static inline void d2x_rel_utf(JNIEnv* env, jstring s, const char* p) {
    if (s && p) (*env)->ReleaseStringUTFChars(env, s, p);
}
static inline jstring d2x_new_utf(JNIEnv* env, const char* p) {
    return (*env)->NewStringUTF(env, p ? p : "");
}
*/
import "C"

import (
	"context"
	"crypto/subtle"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httputil"
	"net/netip"
	"net/url"
	"strconv"
	"strings"
	"sync"
	"time"
	"unsafe"

	"github.com/Torch-Katsuragi/desk2xr/tsbridge/internal/tscore"
	"tailscale.com/net/netmon"
)

var (
	ifaceMu     sync.RWMutex
	ifaceList   []netmon.Interface
	stateMu     sync.Mutex
	activeNode  *tscore.Node
	activeSec   string
	socksLn     net.Listener
	httpLn      net.Listener
	httpSrv     *http.Server
	udpRelaysMu sync.Mutex
	udpRelays   = map[string]*udpRelay{}
	stopCh      chan struct{}
)

type udpRelay struct {
	localConn  *net.UDPConn
	remotePC   net.PacketConn
	remoteAddr *net.UDPAddr
	localPort  int
	mu         sync.Mutex
	clientAddr *net.UDPAddr
	closed     bool
}

func init() {
	netmon.RegisterInterfaceGetter(func() ([]netmon.Interface, error) {
		ifaceMu.RLock()
		defer ifaceMu.RUnlock()
		out := make([]netmon.Interface, len(ifaceList))
		copy(out, ifaceList)
		return out, nil
	})
}

func goString(env *C.JNIEnv, js C.jstring) string {
	cs := C.d2x_get_utf(env, js)
	if cs == nil {
		return ""
	}
	defer C.d2x_rel_utf(env, js, cs)
	return C.GoString(cs)
}

func jString(env *C.JNIEnv, s string) C.jstring {
	cs := C.CString(s)
	defer C.free(unsafe.Pointer(cs))
	return C.d2x_new_utf(env, cs)
}

func jsonErr(msg string) string {
	b, _ := json.Marshal(map[string]any{"ok": false, "error": msg})
	return string(b)
}

func parseInterfacesSpec(spec string) []netmon.Interface {
	var out []netmon.Interface
	var defaultIfName string
	var defaultGw string
	for _, line := range strings.Split(spec, "\n") {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		if strings.HasPrefix(line, "#default|") {
			parts := strings.Split(line, "|")
			if len(parts) >= 2 {
				defaultIfName = strings.TrimSpace(parts[1])
			}
			if len(parts) >= 3 {
				defaultGw = strings.TrimSpace(parts[2])
			}
			continue
		}
		parts := strings.Split(line, "|")
		if len(parts) < 6 {
			continue
		}
		name := parts[0]
		idx, _ := strconv.Atoi(parts[1])
		mtu, _ := strconv.Atoi(parts[2])
		flagBits, _ := strconv.Atoi(parts[3])
		var mac net.HardwareAddr
		if parts[4] != "" {
			if m, err := hex.DecodeString(parts[4]); err == nil {
				mac = net.HardwareAddr(m)
			}
		}
		var flags net.Flags
		if flagBits&1 != 0 {
			flags |= net.FlagUp
		}
		if flagBits&2 != 0 {
			flags |= net.FlagBroadcast | net.FlagRunning
		}
		if flagBits&8 != 0 {
			flags |= net.FlagLoopback
		}
		if flagBits&16 != 0 {
			flags |= net.FlagPointToPoint
		}
		if flagBits&32 != 0 {
			flags |= net.FlagMulticast
		}
		var addrs []net.Addr
		if parts[5] != "" {
			for _, cidr := range strings.Split(parts[5], ",") {
				cidr = strings.TrimSpace(cidr)
				if cidr == "" {
					continue
				}
				pfx, err := netip.ParsePrefix(cidr)
				if err != nil {
					continue
				}
				ip := net.IP(pfx.Addr().AsSlice())
				bits := pfx.Addr().BitLen()
				mask := net.CIDRMask(pfx.Bits(), bits)
				addrs = append(addrs, &net.IPNet{IP: ip, Mask: mask})
			}
		}
		out = append(out, netmon.Interface{
			Interface: &net.Interface{
				Index:        idx,
				MTU:          mtu,
				Name:         name,
				HardwareAddr: mac,
				Flags:        flags,
			},
			AltAddrs: addrs,
		})
	}
	if defaultIfName == "" {
		for _, ni := range out {
			if ni.Interface == nil || ni.Flags&net.FlagUp == 0 || ni.Flags&net.FlagLoopback != 0 {
				continue
			}
			ln := strings.ToLower(ni.Name)
			if strings.HasPrefix(ln, "tun") || strings.HasPrefix(ln, "tailscale") || strings.HasPrefix(ln, "wg") {
				continue
			}
			hasUsable := false
			for _, a := range ni.AltAddrs {
				if ipNet, ok := a.(*net.IPNet); ok && ipNet.IP != nil && !ipNet.IP.IsLoopback() {
					hasUsable = true
					break
				}
			}
			if hasUsable {
				defaultIfName = ni.Name
				break
			}
		}
	}
	if defaultIfName != "" {
		updatePlatformDefaultRoute(defaultIfName, defaultGw)
	}
	return out
}

func stopAllLocked() {
	if stopCh != nil {
		close(stopCh)
		stopCh = nil
	}
	if socksLn != nil {
		_ = socksLn.Close()
		socksLn = nil
	}
	if httpSrv != nil {
		_ = httpSrv.Close()
		httpSrv = nil
	}
	if httpLn != nil {
		_ = httpLn.Close()
		httpLn = nil
	}
	udpRelaysMu.Lock()
	for k, r := range udpRelays {
		r.mu.Lock()
		r.closed = true
		r.mu.Unlock()
		_ = r.localConn.Close()
		_ = r.remotePC.Close()
		delete(udpRelays, k)
	}
	udpRelaysMu.Unlock()
	if activeNode != nil {
		_ = activeNode.Close()
		activeNode = nil
	}
	activeSec = ""
}

func serveSOCKS5(ln net.Listener, node *tscore.Node, secret string, done <-chan struct{}) {
	for {
		c, err := ln.Accept()
		if err != nil {
			select {
			case <-done:
				return
			default:
				return
			}
		}
		go handleSOCKS5Conn(c, node, secret)
	}
}

func handleSOCKS5Conn(c net.Conn, node *tscore.Node, secret string) {
	defer c.Close()
	_ = c.SetDeadline(time.Now().Add(10 * time.Second))

	hdr := make([]byte, 2)
	if _, err := io.ReadFull(c, hdr); err != nil || hdr[0] != 0x05 {
		return
	}
	methods := make([]byte, int(hdr[1]))
	if _, err := io.ReadFull(c, methods); err != nil {
		return
	}
	hasUserPass := false
	for _, m := range methods {
		if m == 0x02 {
			hasUserPass = true
			break
		}
	}
	if !hasUserPass {
		_, _ = c.Write([]byte{0x05, 0xFF})
		return
	}
	if _, err := c.Write([]byte{0x05, 0x02}); err != nil {
		return
	}

	ah := make([]byte, 2)
	if _, err := io.ReadFull(c, ah); err != nil || ah[0] != 0x01 {
		return
	}
	uBuf := make([]byte, int(ah[1]))
	if _, err := io.ReadFull(c, uBuf); err != nil {
		return
	}
	pLenBuf := make([]byte, 1)
	if _, err := io.ReadFull(c, pLenBuf); err != nil {
		return
	}
	pBuf := make([]byte, int(pLenBuf[0]))
	if _, err := io.ReadFull(c, pBuf); err != nil {
		return
	}
	userOK := subtle.ConstantTimeCompare(uBuf, []byte("d2x")) == 1
	passOK := len(secret) > 0 && subtle.ConstantTimeCompare(pBuf, []byte(secret)) == 1
	if !userOK || !passOK {
		_, _ = c.Write([]byte{0x01, 0x01})
		return
	}
	if _, err := c.Write([]byte{0x01, 0x00}); err != nil {
		return
	}

	req := make([]byte, 4)
	if _, err := io.ReadFull(c, req); err != nil || req[0] != 0x05 || req[1] != 0x01 {
		_, _ = c.Write([]byte{0x05, 0x07, 0x00, 0x01, 0, 0, 0, 0, 0, 0})
		return
	}
	var host string
	switch req[3] {
	case 0x01:
		b := make([]byte, 4)
		if _, err := io.ReadFull(c, b); err != nil {
			return
		}
		host = net.IP(b).String()
	case 0x03:
		lb := make([]byte, 1)
		if _, err := io.ReadFull(c, lb); err != nil {
			return
		}
		db := make([]byte, int(lb[0]))
		if _, err := io.ReadFull(c, db); err != nil {
			return
		}
		host = string(db)
	case 0x04:
		b := make([]byte, 16)
		if _, err := io.ReadFull(c, b); err != nil {
			return
		}
		host = net.IP(b).String()
	default:
		_, _ = c.Write([]byte{0x05, 0x08, 0x00, 0x01, 0, 0, 0, 0, 0, 0})
		return
	}
	pb := make([]byte, 2)
	if _, err := io.ReadFull(c, pb); err != nil {
		return
	}
	port := (int(pb[0]) << 8) | int(pb[1])
	target := net.JoinHostPort(host, strconv.Itoa(port))

	srv := node.Server()
	if srv == nil {
		_, _ = c.Write([]byte{0x05, 0x01, 0x00, 0x01, 0, 0, 0, 0, 0, 0})
		return
	}
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
	remote, err := srv.Dial(ctx, "tcp", target)
	cancel()
	if err != nil {
		platformDiagLogf("socks5 dial port=%d err=%v", port, err)
		_, _ = c.Write([]byte{0x05, 0x05, 0x00, 0x01, 0, 0, 0, 0, 0, 0})
		return
	}
	defer remote.Close()

	if _, err := c.Write([]byte{0x05, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0}); err != nil {
		return
	}
	_ = c.SetDeadline(time.Time{})

	var wg sync.WaitGroup
	wg.Add(2)
	go func() {
		defer wg.Done()
		_, _ = io.Copy(remote, c)
		if cw, ok := remote.(interface{ CloseWrite() error }); ok {
			_ = cw.CloseWrite()
		}
	}()
	go func() {
		defer wg.Done()
		_, _ = io.Copy(c, remote)
		if cw, ok := c.(interface{ CloseWrite() error }); ok {
			_ = cw.CloseWrite()
		}
	}()
	wg.Wait()
}

func makeHTTPGatewayHandler(node *tscore.Node, secret string) http.Handler {
	tr := &http.Transport{
		DialContext: func(ctx context.Context, network, addr string) (net.Conn, error) {
			srv := node.Server()
			if srv == nil {
				return nil, fmt.Errorf("tsnet server not running")
			}
			return srv.Dial(ctx, network, addr)
		},
		DisableKeepAlives: true,
	}
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		trimmed := strings.TrimPrefix(r.URL.Path, "/ts/")
		if trimmed == r.URL.Path {
			http.Error(w, "not found", http.StatusNotFound)
			return
		}
		parts := strings.SplitN(trimmed, "/", 3)
		if len(parts) < 2 {
			http.Error(w, "bad gateway path", http.StatusBadRequest)
			return
		}
		gotSec := parts[0]
		if len(gotSec) != len(secret) || subtle.ConstantTimeCompare([]byte(gotSec), []byte(secret)) != 1 {
			http.Error(w, "unauthorized", http.StatusUnauthorized)
			return
		}
		targetHostPort := parts[1]
		restPath := "/"
		if len(parts) == 3 && parts[2] != "" {
			restPath = "/" + parts[2]
		}
		targetURL := &url.URL{
			Scheme:   "http",
			Host:     targetHostPort,
			Path:     restPath,
			RawQuery: r.URL.RawQuery,
		}
		proxy := &httputil.ReverseProxy{
			Director: func(outReq *http.Request) {
				outReq.URL.Scheme = targetURL.Scheme
				outReq.URL.Host = targetURL.Host
				outReq.URL.Path = targetURL.Path
				outReq.URL.RawPath = ""
				outReq.URL.RawQuery = targetURL.RawQuery
				outReq.Host = targetURL.Host
			},
			Transport:     tr,
			FlushInterval: -1,
			ErrorHandler: func(rw http.ResponseWriter, _ *http.Request, err error) {
				http.Error(rw, err.Error(), http.StatusBadGateway)
			},
		}
		proxy.ServeHTTP(w, r)
	})
}

//export Java_com_k_1root_desk2xr_TsNative_nativeSetInterfaces
func Java_com_k_1root_desk2xr_TsNative_nativeSetInterfaces(env *C.JNIEnv, cls C.jclass, jSpec C.jstring) {
	_ = cls
	spec := goString(env, jSpec)
	parsed := parseInterfacesSpec(spec)
	ifaceMu.Lock()
	ifaceList = parsed
	ifaceMu.Unlock()
}

//export Java_com_k_1root_desk2xr_TsNative_nativeStart
func Java_com_k_1root_desk2xr_TsNative_nativeStart(env *C.JNIEnv, cls C.jclass, jStateDir C.jstring, jHostname C.jstring, jSecret C.jstring) C.jstring {
	_ = cls
	stateDir := goString(env, jStateDir)
	hostname := goString(env, jHostname)
	secret := goString(env, jSecret)
	if len(secret) < 16 {
		return jString(env, jsonErr("secret too short"))
	}

	stateMu.Lock()
	defer stateMu.Unlock()
	stopAllLocked()

	node := tscore.New(stateDir, hostname)
	node.SetDiagLogger(platformDiagLogf)
	if err := node.Start(); err != nil {
		return jString(env, jsonErr(err.Error()))
	}

	sln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		_ = node.Close()
		return jString(env, jsonErr(err.Error()))
	}
	hln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		_ = sln.Close()
		_ = node.Close()
		return jString(env, jsonErr(err.Error()))
	}

	done := make(chan struct{})
	hsrv := &http.Server{Handler: makeHTTPGatewayHandler(node, secret)}

	activeNode = node
	activeSec = secret
	socksLn = sln
	httpLn = hln
	httpSrv = hsrv
	stopCh = done

	go serveSOCKS5(sln, node, secret, done)
	go func() {
		_ = hsrv.Serve(hln)
	}()

	resp, _ := json.Marshal(map[string]any{
		"ok":         true,
		"socks_port": sln.Addr().(*net.TCPAddr).Port,
		"http_port":  hln.Addr().(*net.TCPAddr).Port,
	})
	return jString(env, string(resp))
}

//export Java_com_k_1root_desk2xr_TsNative_nativeStop
func Java_com_k_1root_desk2xr_TsNative_nativeStop(env *C.JNIEnv, cls C.jclass) {
	_ = env
	_ = cls
	stateMu.Lock()
	stopAllLocked()
	stateMu.Unlock()
}

//export Java_com_k_1root_desk2xr_TsNative_nativeStatusJson
func Java_com_k_1root_desk2xr_TsNative_nativeStatusJson(env *C.JNIEnv, cls C.jclass) C.jstring {
	_ = cls
	stateMu.Lock()
	node := activeNode
	stateMu.Unlock()
	if node == nil {
		return jString(env, `{"ok":true,"backend_state":"Stopped","peers":[]}`)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	return jString(env, node.StatusJSON(ctx))
}

//export Java_com_k_1root_desk2xr_TsNative_nativeStartLogin
func Java_com_k_1root_desk2xr_TsNative_nativeStartLogin(env *C.JNIEnv, cls C.jclass) C.jstring {
	_ = cls
	stateMu.Lock()
	node := activeNode
	stateMu.Unlock()
	if node == nil {
		return jString(env, jsonErr("not started"))
	}
	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	snap, err := node.StartLogin(ctx)
	if err != nil {
		snap.OK = false
		snap.Error = err.Error()
	}
	b, _ := json.Marshal(snap)
	return jString(env, string(b))
}

//export Java_com_k_1root_desk2xr_TsNative_nativeLogout
func Java_com_k_1root_desk2xr_TsNative_nativeLogout(env *C.JNIEnv, cls C.jclass) C.jstring {
	_ = cls
	stateMu.Lock()
	node := activeNode
	stateMu.Unlock()
	if node == nil {
		return jString(env, `{"ok":true,"backend_state":"Stopped","peers":[]}`)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
	defer cancel()
	snap, err := node.Logout(ctx)
	if err != nil {
		snap.OK = false
		snap.Error = err.Error()
	}
	b, _ := json.Marshal(snap)
	return jString(env, string(b))
}

//export Java_com_k_1root_desk2xr_TsNative_nativeOpenUdpRelay
func Java_com_k_1root_desk2xr_TsNative_nativeOpenUdpRelay(env *C.JNIEnv, cls C.jclass, jRemoteIP C.jstring, jRemotePort C.jint) C.jint {
	_ = cls
	remoteIP := goString(env, jRemoteIP)
	remotePort := int(jRemotePort)
	if remoteIP == "" || remotePort <= 0 || remotePort > 65535 {
		return 0
	}
	key := net.JoinHostPort(remoteIP, strconv.Itoa(remotePort))

	udpRelaysMu.Lock()
	if existing, ok := udpRelays[key]; ok {
		p := existing.localPort
		udpRelaysMu.Unlock()
		return C.jint(p)
	}
	udpRelaysMu.Unlock()

	stateMu.Lock()
	node := activeNode
	stateMu.Unlock()
	if node == nil || node.Server() == nil {
		return 0
	}

	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	st := node.Status(ctx)
	cancel()
	if st.BackendState != "Running" || st.TailscaleIP == "" {
		return 0
	}

	parsedRemote := net.ParseIP(remoteIP)
	if parsedRemote == nil {
		return 0
	}
	rAddr := &net.UDPAddr{IP: parsedRemote, Port: remotePort}

	pc, err := node.Server().ListenPacket("udp4", net.JoinHostPort(st.TailscaleIP, "0"))
	if err != nil {
		return 0
	}
	lconn, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 0})
	if err != nil {
		_ = pc.Close()
		return 0
	}
	relay := &udpRelay{
		localConn:  lconn,
		remotePC:   pc,
		remoteAddr: rAddr,
		localPort:  lconn.LocalAddr().(*net.UDPAddr).Port,
	}

	udpRelaysMu.Lock()
	if existing, ok := udpRelays[key]; ok {
		udpRelaysMu.Unlock()
		_ = lconn.Close()
		_ = pc.Close()
		return C.jint(existing.localPort)
	}
	udpRelays[key] = relay
	udpRelaysMu.Unlock()

	go func() {
		buf := make([]byte, 2048)
		for {
			n, from, rerr := lconn.ReadFromUDP(buf)
			if rerr != nil {
				return
			}
			relay.mu.Lock()
			relay.clientAddr = from
			relay.mu.Unlock()
			if n > 0 {
				_, _ = pc.WriteTo(buf[:n], relay.remoteAddr)
			}
		}
	}()
	go func() {
		buf := make([]byte, 2048)
		for {
			n, _, rerr := pc.ReadFrom(buf)
			if rerr != nil {
				return
			}
			relay.mu.Lock()
			cAddr := relay.clientAddr
			relay.mu.Unlock()
			if n > 0 && cAddr != nil {
				_, _ = lconn.WriteToUDP(buf[:n], cAddr)
			}
		}
	}()

	return C.jint(relay.localPort)
}

func main() {}
