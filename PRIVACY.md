# Privacy Policy — Desk2XR

Last updated: 2026-12-28

## English

Desk2XR ("the App") is open-source software licensed under the GNU General Public License v3.0 or later (`GPL-3.0-or-later`).

### 1. Data Collection and Transmission
- **Zero personal data collection**: The App does not collect, store, sell, or transmit any personal information, usage analytics, crash reports, or telemetry to the developer or any third party.
- **Direct device-to-device communication only**: All screen video, audio, touch/mouse/keyboard input, and clipboard data are transmitted directly between your own Windows, macOS, or Ubuntu Linux PC and your Android XR device over your local network (LAN / private VPN) or direct USB cable. No Desk2XR cloud servers are operated or used.
- **Optional built-in Tailscale (`tsnet`, disabled by default)**: Local LAN, USB (`adb reverse`), and existing OS-level VPNs work without contacting any external servers. Only when you explicitly enable the optional built-in Tailscale feature and sign in with your own Tailscale account does the embedded `tailscale.com/tsnet` (`BSD-3-Clause`) module communicate with Tailscale's coordination and DERP relay servers to establish end-to-end WireGuard-encrypted peer connections between your own devices. Built-in Tailscale is compiled with `ts_omit_logtail` so no Tailscale telemetry logs are uploaded, and its node keys/state are stored strictly locally (`tsnet-state` on your device).
- **Local storage only**: Pairing tokens, host IP addresses, and UI preferences (selected language, bitrate, codec, audio boost) are stored solely in local app preferences (`SharedPreferences` on Android / local host config files on Windows, macOS, and Ubuntu Linux) on your own devices.

### 2. Permissions Used on Android
- `android.permission.INTERNET` / `ACCESS_NETWORK_STATE` / `ACCESS_WIFI_STATE` / `CHANGE_WIFI_MULTICAST_STATE`: Used solely to discover and connect to your Desk2XR Host on your local network, USB `adb reverse` bridge, or opt-in Tailscale tailnet.
- `android.permission.CAMERA` (optional, requested on demand): Used solely on-device to scan the pairing QR code displayed on your Windows, macOS, or Ubuntu Linux PC screen. Camera frames are processed transiently in memory and are never saved or transmitted.
- `android.permission.RECORD_AUDIO` (optional, requested on demand): Used solely when you explicitly enable microphone forwarding to stream voice input directly to your paired Windows, macOS, or Ubuntu Linux PC. Audio is never written to storage or sent to external servers.
- `READ_MEDIA_IMAGES` (Android 13+) / `READ_EXTERNAL_STORAGE` (Android 12 and lower, optional, requested on demand): Used solely when you enable "Auto-Sync AURA Screenshots" to detect newly captured screenshots on your Android XR device via `MediaStore` and copy them directly to your paired PC's clipboard over your local network, USB connection, or opt-in Tailscale tailnet. Existing photo libraries are never scanned, indexed, or uploaded, and no image data is ever transmitted to external servers.

### 3. Contact
If you have any questions about this privacy policy, please open an issue at:
https://github.com/Torch-Katsuragi/desk2xr/issues

---

## 日本語 (プライバシーポリシー)

Desk2XR（以下「本アプリ」）は GNU General Public License v3.0 or later (`GPL-3.0-or-later`) のもとで公開されているオープンソースソフトウェアです。

### 1. データの収集と送信について
- **個人データの収集なし**: 本アプリは、開発者や第三者サーバーに対して個人情報、利用統計、クラッシュレポート、テレメトリを一切収集・保存・送信しません。
- **端末間の直接通信のみ**: 画面映像、音声、タッチ／マウス／キーボード入力、クリップボード同期データは、すべてユーザー自身のローカルネットワーク（LAN / プライベート VPN）または USB ケーブルを経由して、ユーザー自身の Windows、macOS、または Ubuntu Linux PC と Android XR 端末の間でのみ直接送受信されます。Desk2XR 独自のクラウドサーバーは一切運営・使用していません。
- **任意の内蔵 Tailscale 機能（`tsnet`、既定オフ）**: 通常の LAN・USB（`adb reverse`）・既存の OS 側 VPN 経由の利用では外部サーバーと一切通信しません。ユーザーが明示的に内蔵 Tailscale 機能を有効化し、ご自身の Tailscale アカウントでサインインした場合に限り、組み込みの `tailscale.com/tsnet`（`BSD-3-Clause`）が Tailscale の調整／DERP リレーサーバーと通信し、ユーザー自身の端末間でエンドツーエンドの WireGuard 暗号化接続を確立します。内蔵 Tailscale は `ts_omit_logtail` を付けてビルドしているためテレメトリログは送信されず、ノード鍵や状態は各端末のローカル領域（`tsnet-state`）にのみ保存されます。
- **ローカル保存のみ**: ペアリングトークン、接続先ホスト情報、UI 設定（言語、ビットレート、コーデック、音量ブースト等）は、ユーザー自身の端末内のローカル設定領域（Android の `SharedPreferences` および Windows・macOS・Ubuntu Linux のホスト設定ファイル）にのみ保存されます。

### 2. Android アプリの権限について
- `INTERNET` / `ACCESS_NETWORK_STATE` / `ACCESS_WIFI_STATE` / `CHANGE_WIFI_MULTICAST_STATE`: ローカルネットワーク、USB 有線ブリッジ（`adb reverse`）、または任意で有効化した Tailscale 経由で自身の PC ホストを検出・接続する目的のみに使用します。
- `CAMERA`（任意・機能利用時に要求）: Windows、macOS、または Ubuntu Linux PC 画面に表示されたペアリング用 QR コードを端末内で読み取る目的のみに使用します。カメラ映像はメモリ上で一時処理されるのみで、保存や外部送信は一切行いません。
- `RECORD_AUDIO`（任意・機能利用時に要求）: ユーザーが明示的に「AURAマイク」を ON にした際、自身のペアリング済み Windows、macOS、または Ubuntu Linux PC へ音声入力を直接転送する目的のみに使用します。音声データの録音保存や外部サーバーへの送信は一切行いません。
- `READ_MEDIA_IMAGES`（Android 13以降）／`READ_EXTERNAL_STORAGE`（Android 12以下、任意・機能利用時に要求）: ユーザーが「AURAスクショ自動同期」を有効にした際、XR端末上で新規に撮影されたスクリーンショットを `MediaStore` 経由で検知し、ペアリング済みの自身の PC のクリップボードへローカルネットワーク、USB、または任意で有効化した Tailscale 経由で直接コピーする目的のみに使用します。端末内の既存の写真ライブラリの走査・収集や、外部サーバーへの送信は一切行いません。

### 3. お問い合わせ
本プライバシーポリシーに関するお問い合わせは、以下の GitHub Issues までお願いいたします。
https://github.com/Torch-Katsuragi/desk2xr/issues
