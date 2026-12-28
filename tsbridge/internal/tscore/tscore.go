package tscore

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/netip"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"tailscale.com/ipn"
	"tailscale.com/tsnet"
)

type PeerInfo struct {
	Hostname string `json:"hostname"`
	DNSName  string `json:"dns_name"`
	IP       string `json:"ip"`
	Online   bool   `json:"online"`
}

type StatusSnapshot struct {
	OK           bool       `json:"ok"`
	BackendState string     `json:"backend_state"`
	AuthURL      string     `json:"auth_url"`
	TailscaleIP  string     `json:"tailscale_ip"`
	Hostname     string     `json:"hostname"`
	Peers        []PeerInfo `json:"peers"`
	Error        string     `json:"error,omitempty"`
}

type Node struct {
	mu       sync.Mutex
	srv      *tsnet.Server
	stateDir string
	hostname string
	started  bool
	loginReq bool
	diagLogf func(string, ...any)
}

func (n *Node) SetDiagLogger(fn func(string, ...any)) {
	n.mu.Lock()
	n.diagLogf = fn
	n.mu.Unlock()
}

func redactDiagLine(msg string) string {
	const prefix = "https://login.tailscale.com/"
	if idx := strings.Index(msg, prefix); idx >= 0 {
		end := idx + len(prefix)
		for end < len(msg) && msg[end] != ' ' && msg[end] != '"' && msg[end] != '\'' && msg[end] != '\n' {
			end++
		}
		return msg[:idx] + prefix + "[redacted]" + msg[end:]
	}
	return msg
}

func shouldForwardDiag(msg string) bool {
	if strings.HasPrefix(msg, "Start") ||
		strings.Contains(msg, "control:") ||
		strings.Contains(msg, "Backend:") ||
		strings.Contains(msg, "magicsock: derp") ||
		strings.Contains(msg, "health(") ||
		strings.Contains(msg, "LinkChange") ||
		strings.Contains(msg, "Switching ipn state") {
		return true
	}
	return false
}

func New(stateDir, hostname string) *Node {
	cleanHost := sanitizeHostname(hostname)
	return &Node{
		stateDir: stateDir,
		hostname: cleanHost,
	}
}

func sanitizeHostname(raw string) string {
	raw = strings.ToLower(strings.TrimSpace(raw))
	var b strings.Builder
	lastDash := false
	for _, r := range raw {
		isAlnum := (r >= 'a' && r <= 'z') || (r >= '0' && r <= '9')
		if isAlnum {
			b.WriteRune(r)
			lastDash = false
		} else if !lastDash && b.Len() > 0 {
			b.WriteByte('-')
			lastDash = true
		}
		if b.Len() >= 48 {
			break
		}
	}
	res := strings.Trim(b.String(), "-")
	if res == "" {
		return "desk2xr-node"
	}
	return res
}

func (n *Node) Start() error {
	n.mu.Lock()
	defer n.mu.Unlock()
	if n.started && n.srv != nil {
		return nil
	}
	if n.stateDir != "" {
		if err := os.MkdirAll(n.stateDir, 0o700); err != nil {
			return err
		}
		logDir := filepath.Join(n.stateDir, "logs")
		cacheDir := filepath.Join(n.stateDir, "cache")
		tmpDir := filepath.Join(n.stateDir, "tmp")
		_ = os.MkdirAll(logDir, 0o700)
		_ = os.MkdirAll(cacheDir, 0o700)
		_ = os.MkdirAll(tmpDir, 0o700)
		// Android app sandboxes lack HOME / XDG_CACHE_HOME / writable TMPDIR,
		// which causes tailscale.com/logpolicy.LogsDir to panic without these.
		if os.Getenv("HOME") == "" {
			_ = os.Setenv("HOME", n.stateDir)
		}
		if os.Getenv("XDG_CACHE_HOME") == "" {
			_ = os.Setenv("XDG_CACHE_HOME", cacheDir)
		}
		if os.Getenv("XDG_STATE_HOME") == "" {
			_ = os.Setenv("XDG_STATE_HOME", n.stateDir)
		}
		if os.Getenv("TMPDIR") == "" {
			_ = os.Setenv("TMPDIR", tmpDir)
		}
		if os.Getenv("TS_LOGS_DIR") == "" {
			_ = os.Setenv("TS_LOGS_DIR", logDir)
		}
	}
	diagFn := n.diagLogf
	logf := func(string, ...any) {}
	if diagFn != nil {
		logf = func(format string, args ...any) {
			msg := fmt.Sprintf(format, args...)
			if shouldForwardDiag(msg) {
				diagFn("%s", redactDiagLine(msg))
			}
		}
	}
	srv := &tsnet.Server{
		Dir:      n.stateDir,
		Hostname: n.hostname,
		Logf:     logf,
		UserLogf: func(string, ...any) {},
	}
	if err := srv.Start(); err != nil {
		_ = srv.Close()
		return err
	}
	n.srv = srv
	n.started = true
	n.loginReq = false
	return nil
}

func (n *Node) Server() *tsnet.Server {
	n.mu.Lock()
	defer n.mu.Unlock()
	return n.srv
}

func (n *Node) Close() error {
	n.mu.Lock()
	srv := n.srv
	n.srv = nil
	n.started = false
	n.loginReq = false
	n.mu.Unlock()
	if srv != nil {
		return srv.Close()
	}
	return nil
}

func pickIPv4(addrs []netip.Addr) string {
	for _, a := range addrs {
		if a.Is4() {
			return a.String()
		}
	}
	if len(addrs) > 0 {
		return addrs[0].String()
	}
	return ""
}

func (n *Node) Status(ctx context.Context) StatusSnapshot {
	srv := n.Server()
	if srv == nil {
		return StatusSnapshot{
			OK:           true,
			BackendState: "Stopped",
			Hostname:     n.hostname,
			Peers:        []PeerInfo{},
		}
	}
	lc, err := srv.LocalClient()
	if err != nil {
		return StatusSnapshot{
			OK:           false,
			BackendState: "Error",
			Hostname:     n.hostname,
			Peers:        []PeerInfo{},
			Error:        err.Error(),
		}
	}
	st, err := lc.Status(ctx)
	if err != nil {
		return StatusSnapshot{
			OK:           false,
			BackendState: "Error",
			Hostname:     n.hostname,
			Peers:        []PeerInfo{},
			Error:        err.Error(),
		}
	}
	out := StatusSnapshot{
		OK:           true,
		BackendState: st.BackendState,
		AuthURL:      st.AuthURL,
		TailscaleIP:  pickIPv4(st.TailscaleIPs),
		Hostname:     n.hostname,
		Peers:        make([]PeerInfo, 0, len(st.Peer)),
	}
	if st.BackendState == ipn.Running.String() && st.Self != nil && st.Self.HostName != "" {
		out.Hostname = st.Self.HostName
	}
	if out.Error == "" && st.BackendState != ipn.Running.String() && len(st.Health) > 0 {
		out.Error = strings.Join(st.Health, "; ")
	}
	for _, p := range st.Peer {
		if p == nil {
			continue
		}
		ip := pickIPv4(p.TailscaleIPs)
		if ip == "" {
			continue
		}
		out.Peers = append(out.Peers, PeerInfo{
			Hostname: p.HostName,
			DNSName:  strings.TrimSuffix(p.DNSName, "."),
			IP:       ip,
			Online:   p.Online,
		})
	}
	if st.BackendState == ipn.Running.String() {
		n.mu.Lock()
		n.loginReq = false
		n.mu.Unlock()
	}
	return out
}

func (n *Node) StatusJSON(ctx context.Context) string {
	snap := n.Status(ctx)
	b, err := json.Marshal(snap)
	if err != nil {
		return `{"ok":false,"backend_state":"Error","peers":[]}`
	}
	return string(b)
}

func (n *Node) StartLogin(ctx context.Context) (StatusSnapshot, error) {
	srv := n.Server()
	if srv == nil {
		if err := n.Start(); err != nil {
			return StatusSnapshot{OK: false, BackendState: "Error", Error: err.Error(), Peers: []PeerInfo{}}, err
		}
		srv = n.Server()
	}
	if srv == nil {
		return StatusSnapshot{OK: false, BackendState: "Error", Error: "node not started", Peers: []PeerInfo{}}, errors.New("node not started")
	}
	lc, err := srv.LocalClient()
	if err != nil {
		return StatusSnapshot{OK: false, BackendState: "Error", Error: err.Error(), Peers: []PeerInfo{}}, err
	}

	st := n.Status(ctx)
	if st.BackendState == ipn.Running.String() {
		return st, nil
	}
	if st.AuthURL != "" {
		return st, nil
	}

	// Enable running state via EditPrefs and kick interactive login.
	mp := &ipn.MaskedPrefs{
		WantRunningSet: true,
		Prefs: ipn.Prefs{
			WantRunning: true,
		},
	}
	_, _ = lc.EditPrefs(ctx, mp)
	_ = lc.StartLoginInteractive(ctx)

	n.mu.Lock()
	n.loginReq = true
	n.mu.Unlock()

	deadline := time.Now().Add(8 * time.Second)
	for time.Now().Before(deadline) {
		select {
		case <-ctx.Done():
			return n.Status(context.Background()), ctx.Err()
		case <-time.After(300 * time.Millisecond):
		}
		st = n.Status(ctx)
		if st.BackendState == ipn.Running.String() || st.AuthURL != "" {
			return st, nil
		}
	}
	return st, nil
}

func (n *Node) Logout(ctx context.Context) (StatusSnapshot, error) {
	srv := n.Server()
	if srv == nil {
		return n.Status(ctx), nil
	}
	lc, err := srv.LocalClient()
	if err != nil {
		return StatusSnapshot{OK: false, BackendState: "Error", Error: err.Error(), Peers: []PeerInfo{}}, err
	}
	if err := lc.Logout(ctx); err != nil {
		return n.Status(ctx), err
	}
	time.Sleep(300 * time.Millisecond)
	return n.Status(ctx), nil
}
