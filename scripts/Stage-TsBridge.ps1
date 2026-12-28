param(
    [switch]$HostOnly,
    [switch]$AndroidOnly,
    [switch]$IncludeArm64,
    [switch]$DarwinArm64,
    [switch]$LinuxAmd64,
    [switch]$LinuxArm64,
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$TsDir = Join-Path $RepoRoot "tsbridge"

function Find-GoExe {
    $cmd = Get-Command go -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source) { return $cmd.Source }
    $cands = @(
        (Join-Path $env:LOCALAPPDATA "Programs\Go\bin\go.exe"),
        "C:\Program Files\Go\bin\go.exe",
        "/usr/local/go/bin/go"
    )
    foreach ($c in $cands) {
        if ($c -and (Test-Path $c)) { return $c }
    }
    return $null
}

$GoExe = Find-GoExe
if (-not $GoExe) {
    throw "Go toolchain not found. Install Go 1.24+ to build tsbridge."
}

$env:GOWORK = "off"
$OmitTags = "ts_omit_ace,ts_omit_acme,ts_omit_advertiseexitnode,ts_omit_advertiseroutes,ts_omit_appconnectors,ts_omit_aws,ts_omit_bird,ts_omit_c2n,ts_omit_capture,ts_omit_cliconndiag,ts_omit_clientmetrics,ts_omit_clientupdate,ts_omit_cloud,ts_omit_colorable,ts_omit_completion,ts_omit_completion_scripts,ts_omit_dbus,ts_omit_debug,ts_omit_debugeventbus,ts_omit_debugportmapper,ts_omit_desktop_sessions,ts_omit_doctor,ts_omit_drive,ts_omit_exitnodehealth,ts_omit_favorites,ts_omit_flashappliance,ts_omit_hujsonconf,ts_omit_identityfederation,ts_omit_iptables,ts_omit_kube,ts_omit_linkspeed,ts_omit_linuxdnsfight,ts_omit_logtail,ts_omit_netlog,ts_omit_networkmanager,ts_omit_oauthkey,ts_omit_peerapiclient,ts_omit_peerapiserver,ts_omit_portlist,ts_omit_posture,ts_omit_qrcodes,ts_omit_relayserver,ts_omit_remoteconfig,ts_omit_resolved,ts_omit_routecheck,ts_omit_runtimemetrics,ts_omit_sdnotify,ts_omit_serve,ts_omit_serviceclientprefs,ts_omit_ssh,ts_omit_synology,ts_omit_syslog,ts_omit_syspolicy,ts_omit_systray,ts_omit_taildrop,ts_omit_tailnetlock,ts_omit_tap,ts_omit_tpm,ts_omit_tundevstats,ts_omit_unixsocketidentity,ts_omit_useexitnode,ts_omit_useproxy,ts_omit_usermetrics,ts_omit_useroutes,ts_omit_wakeonlan,ts_omit_webbrowser,ts_omit_webclient"

function Write-NoticeFile([string]$DirPath) {
    $noticePath = Join-Path $DirPath "NOTICE.txt"
    if (-not (Test-Path $noticePath) -or $Force) {
        Set-Content -Encoding UTF8 -Path $noticePath -Value "Desk2XR tsbridge embeds tailscale.com/tsnet - Licensed under the BSD 3-Clause License."
    }
}

function Build-SidecarBinary([string]$GoOs, [string]$GoArch, [string]$OutPath) {
    if ((Test-Path $OutPath) -and (-not $Force)) {
        Write-Host "[tsbridge] Already staged: $OutPath"
        return
    }
    $outDir = Split-Path -Parent $OutPath
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    Write-Host "[tsbridge] Building $GoOs/$GoArch -> $OutPath ..."
    Push-Location $TsDir
    try {
        $prevOs = $env:GOOS; $prevArch = $env:GOARCH; $prevCgo = $env:CGO_ENABLED
        $env:GOOS = $GoOs
        $env:GOARCH = $GoArch
        $env:CGO_ENABLED = "0"
        & $GoExe build -tags $OmitTags -trimpath -ldflags="-s -w" -o $OutPath ./cmd/desk2xr-tsbridge
        if ($LASTEXITCODE -ne 0) {
            throw "go build $GoOs/$GoArch failed with exit code $LASTEXITCODE"
        }
    } finally {
        $env:GOOS = $prevOs; $env:GOARCH = $prevArch; $env:CGO_ENABLED = $prevCgo
        Pop-Location
    }
    $szMb = [Math]::Round((Get-Item $OutPath).Length / 1MB, 2)
    Write-Host "[tsbridge] Built $OutPath ($szMb MB)"
}

function Build-HostBinary([string]$GoArch, [string]$OutPath) {
    Build-SidecarBinary -GoOs "windows" -GoArch $GoArch -OutPath $OutPath
}

function Find-AndroidNdkClang {
    $ndkRoots = New-Object System.Collections.Generic.List[string]
    if ($env:ANDROID_NDK_HOME) { $ndkRoots.Add($env:ANDROID_NDK_HOME) }
    if ($env:ANDROID_NDK_ROOT) { $ndkRoots.Add($env:ANDROID_NDK_ROOT) }
    $sdkRoots = @()
    if ($env:ANDROID_HOME) { $sdkRoots += $env:ANDROID_HOME }
    if ($env:ANDROID_SDK_ROOT) { $sdkRoots += $env:ANDROID_SDK_ROOT }
    if ($env:LOCALAPPDATA) { $sdkRoots += (Join-Path $env:LOCALAPPDATA "Android\Sdk") }
    if ($env:HOME) { $sdkRoots += (Join-Path $env:HOME "Android/Sdk") }
    foreach ($sdk in $sdkRoots) {
        $ndkParent = Join-Path $sdk "ndk"
        if (Test-Path $ndkParent) {
            Get-ChildItem $ndkParent -Directory | Sort-Object Name -Descending | ForEach-Object {
                $ndkRoots.Add($_.FullName)
            }
        }
    }
    $clangNames = @(
        "toolchains\llvm\prebuilt\windows-x86_64\bin\aarch64-linux-android30-clang.cmd",
        "toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang",
        "toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android30-clang",
        "toolchains/llvm/prebuilt/darwin-arm64/bin/aarch64-linux-android30-clang"
    )
    foreach ($root in $ndkRoots) {
        if (-not (Test-Path $root)) { continue }
        foreach ($rel in $clangNames) {
            $cand = Join-Path $root $rel
            if (Test-Path $cand) { return $cand }
        }
    }
    return $null
}

if (-not $AndroidOnly) {
    $hostOutDir = Join-Path $RepoRoot "host-windows\build\tsbridge"
    New-Item -ItemType Directory -Force -Path $hostOutDir | Out-Null
    Build-HostBinary -GoArch "amd64" -OutPath (Join-Path $hostOutDir "desk2xr-tsbridge.exe")
    if ($IncludeArm64) {
        Build-HostBinary -GoArch "arm64" -OutPath (Join-Path $hostOutDir "desk2xr-tsbridge-arm64.exe")
    }
    Write-NoticeFile $hostOutDir
}

if ($DarwinArm64) {
    $dOutDir = Join-Path $TsDir "bin\darwin-arm64"
    Build-SidecarBinary -GoOs "darwin" -GoArch "arm64" -OutPath (Join-Path $dOutDir "desk2xr-tsbridge")
    Write-NoticeFile $dOutDir
}

if ($LinuxAmd64) {
    $laOutDir = Join-Path $TsDir "bin\linux-amd64"
    Build-SidecarBinary -GoOs "linux" -GoArch "amd64" -OutPath (Join-Path $laOutDir "desk2xr-tsbridge")
    Write-NoticeFile $laOutDir
}

if ($LinuxArm64) {
    $lrOutDir = Join-Path $TsDir "bin\linux-arm64"
    Build-SidecarBinary -GoOs "linux" -GoArch "arm64" -OutPath (Join-Path $lrOutDir "desk2xr-tsbridge")
    Write-NoticeFile $lrOutDir
}

if (-not $HostOnly) {
    $soOut = Join-Path $RepoRoot "android-xr\app\src\main\jniLibs\arm64-v8a\libdesk2xr_tsnet.so"
    if ((Test-Path $soOut) -and (-not $Force)) {
        Write-Host "[tsbridge] Already staged: $soOut"
    } else {
        $clang = Find-AndroidNdkClang
        if (-not $clang) {
            throw "Android NDK aarch64-linux-android30-clang not found."
        }
        $soDir = Split-Path -Parent $soOut
        New-Item -ItemType Directory -Force -Path $soDir | Out-Null
        Write-Host "[tsbridge] Building android/arm64 -> $soOut (CC=$clang) ..."
        Push-Location $TsDir
        try {
            $prevOs = $env:GOOS; $prevArch = $env:GOARCH; $prevCgo = $env:CGO_ENABLED; $prevCc = $env:CC
            $env:GOOS = "android"
            $env:GOARCH = "arm64"
            $env:CGO_ENABLED = "1"
            $env:CC = $clang
            & $GoExe build -buildmode=c-shared -tags $OmitTags -trimpath -ldflags="-s -w -extldflags=-Wl,-z,max-page-size=16384" -o $soOut ./cmd/android-jni
            if ($LASTEXITCODE -ne 0) {
                throw "go build android/arm64 failed with exit code $LASTEXITCODE"
            }
        } finally {
            $env:GOOS = $prevOs; $env:GOARCH = $prevArch; $env:CGO_ENABLED = $prevCgo; $env:CC = $prevCc
            Pop-Location
        }
        $genHdr = [IO.Path]::ChangeExtension($soOut, ".h")
        if (Test-Path $genHdr) { Remove-Item -Force $genHdr }
        $szMb = [Math]::Round((Get-Item $soOut).Length / 1MB, 2)
        Write-Host "[tsbridge] Built $soOut ($szMb MB)"
    }
}
