#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 2 ]]; then
    echo "Usage: $0 <darwin-arm64|linux-amd64|linux-arm64> <out_path>" >&2
    exit 2
fi

TARGET="$1"
OUT_PATH="$2"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
TS_DIR="$REPO_ROOT/tsbridge"
OUT_DIR="$(dirname "$OUT_PATH")"

case "$TARGET" in
    darwin-arm64) GOOS_VAL="darwin"; GOARCH_VAL="arm64" ;;
    linux-amd64)  GOOS_VAL="linux";  GOARCH_VAL="amd64" ;;
    linux-arm64)  GOOS_VAL="linux";  GOARCH_VAL="arm64" ;;
    *)
        echo "ERROR: Unsupported tsbridge target: $TARGET" >&2
        exit 2
        ;;
esac

mkdir -p "$OUT_DIR"

write_notice() {
    local notice_path="$OUT_DIR/NOTICE.txt"
    if [[ ! -f "$notice_path" || "${FORCE:-0}" == "1" ]]; then
        printf '%s\n' "Desk2XR tsbridge embeds tailscale.com/tsnet - Licensed under the BSD 3-Clause License." > "$notice_path"
    fi
}

if [[ -x "$OUT_PATH" && "${FORCE:-0}" != "1" ]]; then
    echo "[tsbridge] Already staged: $OUT_PATH"
    write_notice
    exit 0
fi

PRESTAGED="$TS_DIR/bin/$TARGET/desk2xr-tsbridge"
if [[ -f "$PRESTAGED" && "${FORCE:-0}" != "1" ]]; then
    echo "[tsbridge] Copying pre-staged $PRESTAGED -> $OUT_PATH"
    cp "$PRESTAGED" "$OUT_PATH"
    chmod +x "$OUT_PATH"
    write_notice
    exit 0
fi

if ! command -v go >/dev/null 2>&1; then
    echo "ERROR: Go toolchain not found and no pre-staged binary at $PRESTAGED" >&2
    exit 1
fi

OMIT_TAGS="ts_omit_ace,ts_omit_acme,ts_omit_advertiseexitnode,ts_omit_advertiseroutes,ts_omit_appconnectors,ts_omit_aws,ts_omit_bird,ts_omit_c2n,ts_omit_capture,ts_omit_cliconndiag,ts_omit_clientmetrics,ts_omit_clientupdate,ts_omit_cloud,ts_omit_colorable,ts_omit_completion,ts_omit_completion_scripts,ts_omit_dbus,ts_omit_debug,ts_omit_debugeventbus,ts_omit_debugportmapper,ts_omit_desktop_sessions,ts_omit_doctor,ts_omit_drive,ts_omit_exitnodehealth,ts_omit_favorites,ts_omit_flashappliance,ts_omit_hujsonconf,ts_omit_identityfederation,ts_omit_iptables,ts_omit_kube,ts_omit_linkspeed,ts_omit_linuxdnsfight,ts_omit_logtail,ts_omit_netlog,ts_omit_networkmanager,ts_omit_oauthkey,ts_omit_peerapiclient,ts_omit_peerapiserver,ts_omit_portlist,ts_omit_posture,ts_omit_qrcodes,ts_omit_relayserver,ts_omit_remoteconfig,ts_omit_resolved,ts_omit_routecheck,ts_omit_runtimemetrics,ts_omit_sdnotify,ts_omit_serve,ts_omit_serviceclientprefs,ts_omit_ssh,ts_omit_synology,ts_omit_syslog,ts_omit_syspolicy,ts_omit_systray,ts_omit_taildrop,ts_omit_tailnetlock,ts_omit_tap,ts_omit_tpm,ts_omit_tundevstats,ts_omit_unixsocketidentity,ts_omit_useexitnode,ts_omit_useproxy,ts_omit_usermetrics,ts_omit_useroutes,ts_omit_wakeonlan,ts_omit_webbrowser,ts_omit_webclient"

echo "[tsbridge] Building $GOOS_VAL/$GOARCH_VAL -> $OUT_PATH ..."
(
    cd "$TS_DIR"
    GOWORK=off GOOS="$GOOS_VAL" GOARCH="$GOARCH_VAL" CGO_ENABLED=0 \
        go build -tags "$OMIT_TAGS" -trimpath -ldflags="-s -w" -o "$OUT_PATH" ./cmd/desk2xr-tsbridge
)
chmod +x "$OUT_PATH"
write_notice
echo "[tsbridge] Built $OUT_PATH ($(du -h "$OUT_PATH" | cut -f1))"
