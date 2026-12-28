package main

import (
	"bufio"
	"context"
	"crypto/subtle"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/netip"
	"os"
	"os/signal"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/Torch-Katsuragi/desk2xr/tsbridge/internal/tscore"
)

type udpRelayEntry struct {
	localConn  *net.UDPConn
	remoteAddr net.Addr
	lastActive time.Time
}

type bridgeServer struct {
	node       *tscore.Node
	secret     string
	targetTCP  int
	targetUDP  int
	autoLogin  bool
	stopCh     chan struct{}
	stopOnce   sync.Once
	ctrlServer *http.Server

	proxyMu      sync.Mutex
	proxyStarted bool
	tcpLn        net.Listener
	udpPC        net.PacketConn
}

func (b *bridgeServer) stop() {
	b.stopOnce.Do(func() {
		close(b.stopCh)
		b.proxyMu.Lock()
		if b.tcpLn != nil {
			_ = b.tcpLn.Close()
			b.tcpLn = nil
		}
		if b.udpPC != nil {
			_ = b.udpPC.Close()
			b.udpPC = nil
		}
		b.proxyMu.Unlock()
		if b.ctrlServer != nil {
			ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			defer cancel()
			_ = b.ctrlServer.Shutdown(ctx)
		}
		_ = b.node.Close()
	})
}

func (b *bridgeServer) isAuthorized(r *http.Request) bool {
	got := r.Header.Get("X-Desk2XR-TsBridge-Secret")
	if len(got) != len(b.secret) || len(b.secret) == 0 {
		return false
	}
	return subtle.ConstantTimeCompare([]byte(got), []byte(b.secret)) == 1
}

func (b *bridgeServer) writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func (b *bridgeServer) handleControl(mux *http.ServeMux) {
	mux.HandleFunc("/status", func(w http.ResponseWriter, r *http.Request) {
		if !b.isAuthorized(r) {
			b.writeJSON(w, http.StatusUnauthorized, map[string]any{"ok": false, "error": "unauthorized"})
			return
		}
		ctx, cancel := context.WithTimeout(r.Context(), 3*time.Second)
		defer cancel()
		b.writeJSON(w, http.StatusOK, b.node.Status(ctx))
	})

	mux.HandleFunc("/login", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			b.writeJSON(w, http.StatusMethodNotAllowed, map[string]any{"ok": false, "error": "method_not_allowed"})
			return
		}
		if !b.isAuthorized(r) {
			b.writeJSON(w, http.StatusUnauthorized, map[string]any{"ok": false, "error": "unauthorized"})
			return
		}
		ctx, cancel := context.WithTimeout(r.Context(), 12*time.Second)
		defer cancel()
		snap, err := b.node.StartLogin(ctx)
		if err != nil {
			snap.OK = false
			snap.Error = err.Error()
			b.writeJSON(w, http.StatusInternalServerError, snap)
			return
		}
		b.writeJSON(w, http.StatusOK, snap)
	})

	mux.HandleFunc("/logout", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			b.writeJSON(w, http.StatusMethodNotAllowed, map[string]any{"ok": false, "error": "method_not_allowed"})
			return
		}
		if !b.isAuthorized(r) {
			b.writeJSON(w, http.StatusUnauthorized, map[string]any{"ok": false, "error": "unauthorized"})
			return
		}
		ctx, cancel := context.WithTimeout(r.Context(), 8*time.Second)
		defer cancel()
		snap, err := b.node.Logout(ctx)
		if err != nil {
			snap.OK = false
			snap.Error = err.Error()
			b.writeJSON(w, http.StatusInternalServerError, snap)
			return
		}
		b.writeJSON(w, http.StatusOK, snap)
	})

	mux.HandleFunc("/shutdown", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			b.writeJSON(w, http.StatusMethodNotAllowed, map[string]any{"ok": false, "error": "method_not_allowed"})
			return
		}
		if !b.isAuthorized(r) {
			b.writeJSON(w, http.StatusUnauthorized, map[string]any{"ok": false, "error": "unauthorized"})
			return
		}
		b.writeJSON(w, http.StatusOK, map[string]any{"ok": true})
		go func() {
			time.Sleep(100 * time.Millisecond)
			b.stop()
		}()
	})
}

func (b *bridgeServer) runProxySupervisor() {
	loginTried := false
	ticker := time.NewTicker(1 * time.Second)
	defer ticker.Stop()

	for {
		select {
		case <-b.stopCh:
			return
		case <-ticker.C:
		}
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		snap := b.node.Status(ctx)
		cancel()

		if b.autoLogin && !loginTried && snap.BackendState == "NeedsLogin" && snap.AuthURL == "" {
			loginTried = true
			go func() {
				lctx, lcancel := context.WithTimeout(context.Background(), 10*time.Second)
				defer lcancel()
				_, _ = b.node.StartLogin(lctx)
			}()
		}
		if snap.BackendState == "Running" {
			loginTried = false
			b.ensureProxiesStarted(snap.TailscaleIP)
		}
	}
}

func (b *bridgeServer) ensureProxiesStarted(tsIP string) {
	b.proxyMu.Lock()
	if b.proxyStarted {
		b.proxyMu.Unlock()
		return
	}
	srv := b.node.Server()
	if srv == nil {
		b.proxyMu.Unlock()
		return
	}
	tcpLn, err := srv.Listen("tcp", fmt.Sprintf(":%d", b.targetTCP))
	if err != nil {
		b.proxyMu.Unlock()
		return
	}
	b.tcpLn = tcpLn
	b.proxyStarted = true

	var udpPC net.PacketConn
	if b.targetUDP > 0 {
		addrStr := fmt.Sprintf(":%d", b.targetUDP)
		if ip, perr := netip.ParseAddr(tsIP); perr == nil && ip.Is4() {
			addrStr = fmt.Sprintf("%s:%d", ip.String(), b.targetUDP)
		}
		if pc, uerr := srv.ListenPacket("udp4", addrStr); uerr == nil {
			udpPC = pc
			b.udpPC = pc
		}
	}
	b.proxyMu.Unlock()

	go b.acceptTCPLoop(tcpLn)
	if udpPC != nil {
		go b.relayUDPLoop(udpPC)
	}
}

func (b *bridgeServer) acceptTCPLoop(ln net.Listener) {
	for {
		conn, err := ln.Accept()
		if err != nil {
			select {
			case <-b.stopCh:
				return
			default:
				return
			}
		}
		go b.handleTCPConn(conn)
	}
}

func (b *bridgeServer) handleTCPConn(tsConn net.Conn) {
	defer tsConn.Close()
	peerIP := ""
	if host, _, err := net.SplitHostPort(tsConn.RemoteAddr().String()); err == nil {
		peerIP = host
	}

	localAddr := fmt.Sprintf("127.0.0.1:%d", b.targetTCP)
	d := net.Dialer{Timeout: 3 * time.Second}
	localConn, err := d.Dial("tcp4", localAddr)
	if err != nil {
		return
	}
	defer localConn.Close()
	if tc, ok := localConn.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
	}

	// Read the HTTP request line so we can inject the verified peer IP and bridge secret
	// into the loopback request headers before splicing raw bytes at full speed.
	_ = tsConn.SetReadDeadline(time.Now().Add(5 * time.Second))
	br := bufio.NewReaderSize(tsConn, 8192)
	reqLine, err := readLineCRLF(br, 4096)
	_ = tsConn.SetReadDeadline(time.Time{})
	if err != nil {
		return
	}

	injected := fmt.Sprintf("X-Desk2XR-TsBridge-Secret: %s\r\nX-Desk2XR-TsBridge-Peer: %s\r\n", b.secret, peerIP)
	var headerBuf strings.Builder
	headerBuf.Write(reqLine)
	headerBuf.WriteString(injected)
	if _, err := io.WriteString(localConn, headerBuf.String()); err != nil {
		return
	}

	if buffered := br.Buffered(); buffered > 0 {
		if _, err := io.CopyN(localConn, br, int64(buffered)); err != nil {
			return
		}
	}

	var wg sync.WaitGroup
	wg.Add(2)
	go func() {
		defer wg.Done()
		_, _ = io.Copy(localConn, tsConn)
		if tc, ok := localConn.(*net.TCPConn); ok {
			_ = tc.CloseWrite()
		}
	}()
	go func() {
		defer wg.Done()
		_, _ = io.Copy(tsConn, localConn)
		if cw, ok := tsConn.(interface{ CloseWrite() error }); ok {
			_ = cw.CloseWrite()
		}
	}()
	wg.Wait()
}

func readLineCRLF(r *bufio.Reader, maxBytes int) ([]byte, error) {
	var out []byte
	for len(out) < maxBytes {
		b, err := r.ReadByte()
		if err != nil {
			return nil, err
		}
		out = append(out, b)
		if b == '\n' {
			return out, nil
		}
	}
	return nil, fmt.Errorf("request line too long")
}

func (b *bridgeServer) relayUDPLoop(pc net.PacketConn) {
	targetAddr, err := net.ResolveUDPAddr("udp4", fmt.Sprintf("127.0.0.1:%d", b.targetUDP))
	if err != nil {
		return
	}

	var mu sync.Mutex
	sessions := make(map[string]*udpRelayEntry)
	defer func() {
		mu.Lock()
		for k, e := range sessions {
			_ = e.localConn.Close()
			delete(sessions, k)
		}
		mu.Unlock()
	}()

	go func() {
		gc := time.NewTicker(15 * time.Second)
		defer gc.Stop()
		for {
			select {
			case <-b.stopCh:
				return
			case <-gc.C:
				now := time.Now()
				mu.Lock()
				for k, e := range sessions {
					if now.Sub(e.lastActive) > 60*time.Second {
						_ = e.localConn.Close()
						delete(sessions, k)
					}
				}
				mu.Unlock()
			}
		}
	}()

	buf := make([]byte, 2048)
	for {
		n, raddr, err := pc.ReadFrom(buf)
		if err != nil {
			select {
			case <-b.stopCh:
				return
			default:
				return
			}
		}
		if n <= 0 || raddr == nil {
			continue
		}
		key := raddr.String()
		mu.Lock()
		entry, ok := sessions[key]
		if !ok {
			lconn, derr := net.DialUDP("udp4", nil, targetAddr)
			if derr != nil {
				mu.Unlock()
				continue
			}
			entry = &udpRelayEntry{
				localConn:  lconn,
				remoteAddr: raddr,
				lastActive: time.Now(),
			}
			sessions[key] = entry
			go func(k string, e *udpRelayEntry) {
				rbuf := make([]byte, 2048)
				for {
					rn, rerr := e.localConn.Read(rbuf)
					if rerr != nil {
						mu.Lock()
						if cur, exists := sessions[k]; exists && cur == e {
							delete(sessions, k)
						}
						mu.Unlock()
						_ = e.localConn.Close()
						return
					}
					mu.Lock()
					e.lastActive = time.Now()
					dest := e.remoteAddr
					mu.Unlock()
					if rn > 0 && dest != nil {
						_, _ = pc.WriteTo(rbuf[:rn], dest)
					}
				}
			}(key, entry)
		} else {
			entry.lastActive = time.Now()
			entry.remoteAddr = raddr
		}
		lconn := entry.localConn
		mu.Unlock()

		_, _ = lconn.Write(buf[:n])
	}
}

func watchParent(pid int, onExit func()) {
	if pid <= 0 {
		return
	}
	go func() {
		ticker := time.NewTicker(1 * time.Second)
		defer ticker.Stop()
		for range ticker.C {
			if !isProcessAlive(pid) {
				onExit()
				return
			}
		}
	}()
}

func isProcessAlive(pid int) bool {
	return checkProcessAliveImpl(pid)
}

func main() {
	stateDir := flag.String("state-dir", "", "Directory to persist tsnet node state")
	hostname := flag.String("hostname", "desk2xr-host", "Tailscale hostname for this host")
	targetTCP := flag.Int("target-tcp", 49152, "Local Desk2XR host TCP port")
	targetUDP := flag.Int("target-udp", 49153, "Local Desk2XR host UDP port")
	controlPort := flag.Int("control-port", 0, "Localhost control API port (0 for auto)")
	parentPID := flag.Int("parent-pid", 0, "Parent process ID to monitor for exit")
	autoLogin := flag.Bool("auto-login", false, "Automatically request interactive login URL if needed")
	flag.Parse()

	secret := strings.TrimSpace(os.Getenv("DESK2XR_TSBRIDGE_SECRET"))
	if len(secret) < 16 {
		fmt.Fprintln(os.Stderr, "DESK2XR_TSBRIDGE_SECRET must be set (min 16 chars)")
		os.Exit(2)
	}
	if strings.TrimSpace(*stateDir) == "" {
		fmt.Fprintln(os.Stderr, "--state-dir is required")
		os.Exit(2)
	}

	ctrlLn, err := net.Listen("tcp4", fmt.Sprintf("127.0.0.1:%d", *controlPort))
	if err != nil {
		fmt.Fprintf(os.Stderr, "control listen failed: %v\n", err)
		os.Exit(1)
	}
	actualCtrlPort := ctrlLn.Addr().(*net.TCPAddr).Port

	node := tscore.New(*stateDir, *hostname)
	if err := node.Start(); err != nil {
		fmt.Fprintf(os.Stderr, "tsnet start failed: %v\n", err)
		_ = ctrlLn.Close()
		os.Exit(1)
	}

	bs := &bridgeServer{
		node:      node,
		secret:    secret,
		targetTCP: *targetTCP,
		targetUDP: *targetUDP,
		autoLogin: *autoLogin,
		stopCh:    make(chan struct{}),
	}

	mux := http.NewServeMux()
	bs.handleControl(mux)
	bs.ctrlServer = &http.Server{Handler: mux}

	go func() {
		_ = bs.ctrlServer.Serve(ctrlLn)
	}()

	fmt.Printf("DESK2XR_TSBRIDGE_CTRL_PORT=%d\n", actualCtrlPort)
	_ = os.Stdout.Sync()

	go bs.runProxySupervisor()
	watchParent(*parentPID, bs.stop)

	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, os.Interrupt, syscall.SIGTERM)
	select {
	case <-sigCh:
		bs.stop()
	case <-bs.stopCh:
	}
}
