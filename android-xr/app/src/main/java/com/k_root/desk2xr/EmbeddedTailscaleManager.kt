package com.k_root.desk2xr

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.os.Build
import android.util.Log
import org.json.JSONObject
import java.net.Inet4Address
import java.net.Inet6Address
import java.net.NetworkInterface
import java.security.SecureRandom
import java.util.concurrent.CopyOnWriteArraySet
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

object TsNative {
    private const val TAG = "Desk2XRTsNet"
    @Volatile
    var loaded: Boolean = false
        private set

    init {
        try {
            System.loadLibrary("desk2xr_tsnet")
            loaded = true
        } catch (t: Throwable) {
            Log.w(TAG, "libdesk2xr_tsnet not available: ${t.message}")
            loaded = false
        }
    }

    @JvmStatic external fun nativeSetInterfaces(spec: String)
    @JvmStatic external fun nativeStart(stateDir: String, hostname: String, secret: String): String
    @JvmStatic external fun nativeStop()
    @JvmStatic external fun nativeStatusJson(): String
    @JvmStatic external fun nativeStartLogin(): String
    @JvmStatic external fun nativeLogout(): String
    @JvmStatic external fun nativeOpenUdpRelay(remoteIp: String, remotePort: Int): Int
}

data class TailscalePeer(
    val hostname: String,
    val dnsName: String,
    val ip: String,
    val online: Boolean,
)

object EmbeddedTailscaleManager {
    private const val TAG = "Desk2XRTsNet"
    private const val PREF_NAME = "desk2xr_prefs"
    private const val PREF_ENABLED = "embedded_tailscale_enabled"

    enum class Mode { OFF, OS_ACTIVE, STARTING, NEEDS_LOGIN, RUNNING, ERROR, UNAVAILABLE }

    data class Snapshot(
        val enabled: Boolean = false,
        val mode: Mode = Mode.OFF,
        val backendState: String = "Stopped",
        val tailscaleIp: String = "",
        val authUrl: String = "",
        val hostname: String = "",
        val peers: List<TailscalePeer> = emptyList(),
        val error: String = "",
    )

    private val executor = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "desk2xr-tsnet").apply { isDaemon = true }
    }
    private val initialized = AtomicBoolean(false)
    private val runningNative = AtomicBoolean(false)
    private val autoLoginRequested = AtomicBoolean(false)
    private var needsLoginEmptyPolls: Int = 0
    private val listeners = CopyOnWriteArraySet<(Snapshot) -> Unit>()
    private var appCtx: Context? = null
    private var pollFuture: ScheduledFuture<*>? = null
    private var netCallback: ConnectivityManager.NetworkCallback? = null

    @Volatile
    var socksPort: Int = 0
        private set

    @Volatile
    var httpPort: Int = 0
        private set

    @Volatile
    var localSecret: String = ""
        private set

    @Volatile
    var currentSnapshot: Snapshot = Snapshot()
        private set

    fun addListener(l: (Snapshot) -> Unit) {
        listeners.add(l)
    }

    fun removeListener(l: (Snapshot) -> Unit) {
        listeners.remove(l)
    }

    private fun publish(next: Snapshot) {
        currentSnapshot = next
        for (l in listeners) {
            try {
                l(next)
            } catch (_: Throwable) {
            }
        }
    }

    private fun generateSecretHex(bytes: Int = 24): String {
        val buf = ByteArray(bytes)
        SecureRandom().nextBytes(buf)
        val hex = CharArray(bytes * 2)
        val chars = "0123456789abcdef"
        for (i in 0 until bytes) {
            val v = buf[i].toInt() and 0xFF
            hex[i * 2] = chars[v ushr 4]
            hex[i * 2 + 1] = chars[v and 0x0F]
        }
        return String(hex)
    }

    fun isEnabled(context: Context): Boolean =
        context.getSharedPreferences(PREF_NAME, Context.MODE_PRIVATE).getBoolean(PREF_ENABLED, false)

    fun detectSystemTailscaleIp(): String? {
        return try {
            val ifaces = NetworkInterface.getNetworkInterfaces() ?: return null
            while (ifaces.hasMoreElements()) {
                val ni = ifaces.nextElement()
                if (!ni.isUp || ni.isLoopback) continue
                val n = ni.name.lowercase()
                val looksLikeVpn = n.startsWith("tun") || n.startsWith("tailscale") || n.startsWith("wg")
                if (!looksLikeVpn) continue
                for (ia in ni.interfaceAddresses) {
                    val addr = ia.address
                    if (addr is Inet4Address && !addr.isLoopbackAddress) {
                        val ip = addr.hostAddress ?: continue
                        if (HostDiscovery.isTailscaleOrCgnatAddress(ip)) {
                            return ip
                        }
                    }
                }
            }
            null
        } catch (_: Exception) {
            null
        }
    }

    fun shouldRouteEmbedded(): Boolean {
        if (detectSystemTailscaleIp() != null) return false
        return runningNative.get() && socksPort > 0 && httpPort > 0 && localSecret.isNotEmpty()
    }

    fun isEmbeddedRunning(): Boolean {
        val snap = currentSnapshot
        return shouldRouteEmbedded() && snap.mode == Mode.RUNNING && snap.backendState == "Running"
    }

    fun isKnownOfflinePeerIp(ip: String): Boolean {
        if (!isEmbeddedRunning()) return false
        val peer = currentSnapshot.peers.firstOrNull { it.ip == ip } ?: return false
        return !peer.online
    }

    fun onlinePeerIps(): List<String> {
        if (!isEmbeddedRunning()) return emptyList()
        return currentSnapshot.peers
            .filter { it.online && HostDiscovery.isTailscaleOrCgnatAddress(it.ip) }
            .map { it.ip }
            .distinct()
    }

    private fun buildInterfacesSpec(): String {
        val sb = StringBuilder()
        try {
            val ctx = appCtx
            if (ctx != null) {
                try {
                    val cm = ctx.getSystemService(ConnectivityManager::class.java)
                    val activeNet = cm?.activeNetwork
                    val lp = if (activeNet != null) cm.getLinkProperties(activeNet) else null
                    val defIf = lp?.interfaceName.orEmpty()
                    val defGw = lp?.routes
                        ?.firstOrNull { it.isDefaultRoute && it.gateway is Inet4Address }
                        ?.gateway
                        ?.hostAddress
                        .orEmpty()
                    if (defIf.isNotEmpty()) {
                        sb.append("#default|").append(defIf).append('|').append(defGw).append('\n')
                    }
                } catch (_: Throwable) {
                }
            }
            val ifaces = NetworkInterface.getNetworkInterfaces() ?: return sb.toString()
            while (ifaces.hasMoreElements()) {
                val ni = ifaces.nextElement()
                val isUp = try { ni.isUp } catch (_: Exception) { false }
                val isLoop = try { ni.isLoopback } catch (_: Exception) { false }
                val isP2P = try { ni.isPointToPoint } catch (_: Exception) { false }
                val isMc = try { ni.supportsMulticast() } catch (_: Exception) { false }
                val mtu = try { ni.mtu.coerceAtLeast(0) } catch (_: Exception) { 0 }
                val idx = try { ni.index.coerceAtLeast(0) } catch (_: Exception) { 0 }
                var flags = 0
                if (isUp) flags = flags or 1
                if (isLoop) flags = flags or 8
                if (isP2P) flags = flags or 16
                if (isMc) flags = flags or 32
                if (isUp) flags = flags or 2 // broadcast / running hint

                val macHex = try {
                    ni.hardwareAddress?.joinToString("") { "%02x".format(it) }.orEmpty()
                } catch (_: Exception) {
                    ""
                }

                val cidrs = ArrayList<String>()
                try {
                    for (ia in ni.interfaceAddresses) {
                        val a = ia.address ?: continue
                        val prefix = ia.networkPrefixLength.toInt()
                        if (a is Inet4Address) {
                            val ip = a.hostAddress ?: continue
                            val p = if (prefix in 0..32) prefix else 24
                            cidrs.add("$ip/$p")
                        } else if (a is Inet6Address) {
                            val rawIp = a.hostAddress?.substringBefore('%') ?: continue
                            val p = if (prefix in 0..128) prefix else 64
                            cidrs.add("$rawIp/$p")
                        }
                    }
                } catch (_: Exception) {
                }

                if (sb.isNotEmpty() && sb[sb.length - 1] != '\n') sb.append('\n')
                sb.append(ni.name).append('|')
                    .append(idx).append('|')
                    .append(mtu).append('|')
                    .append(flags).append('|')
                    .append(macHex).append('|')
                    .append(cidrs.joinToString(","))
            }
        } catch (t: Throwable) {
            Log.w(TAG, "buildInterfacesSpec failed: ${t.message}")
        }
        return sb.toString()
    }

    private fun pushInterfaces() {
        if (!TsNative.loaded) return
        try {
            TsNative.nativeSetInterfaces(buildInterfacesSpec())
        } catch (t: Throwable) {
            Log.w(TAG, "nativeSetInterfaces failed: ${t.message}")
        }
    }

    fun init(context: Context) {
        val ctx = context.applicationContext
        appCtx = ctx
        if (!initialized.compareAndSet(false, true)) return

        registerNetworkCallback(ctx)
        executor.execute {
            reconcileState()
        }
    }

    private fun registerNetworkCallback(ctx: Context) {
        try {
            val cm = ctx.getSystemService(ConnectivityManager::class.java) ?: return
            val cb = object : ConnectivityManager.NetworkCallback() {
                override fun onAvailable(network: Network) {
                    executor.execute {
                        pushInterfaces()
                        reconcileState()
                    }
                }

                override fun onLost(network: Network) {
                    executor.execute {
                        pushInterfaces()
                        reconcileState()
                    }
                }
            }
            val req = NetworkRequest.Builder()
                .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                .build()
            cm.registerNetworkCallback(req, cb)
            netCallback = cb
        } catch (t: Throwable) {
            Log.w(TAG, "registerNetworkCallback failed: ${t.message}")
        }
    }

    fun setEnabled(context: Context, enabled: Boolean) {
        val ctx = context.applicationContext
        appCtx = ctx
        ctx.getSharedPreferences(PREF_NAME, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(PREF_ENABLED, enabled)
            .apply()
        executor.execute {
            reconcileState()
        }
    }

    private fun reconcileState() {
        val ctx = appCtx ?: return
        val enabled = isEnabled(ctx)
        val osIp = detectSystemTailscaleIp()
        if (osIp != null) {
            stopNativeInternal()
            publish(
                Snapshot(
                    enabled = enabled,
                    mode = Mode.OS_ACTIVE,
                    backendState = "Running",
                    tailscaleIp = osIp,
                )
            )
            return
        }

        if (!enabled) {
            stopNativeInternal()
            publish(Snapshot(enabled = false, mode = Mode.OFF, backendState = "Stopped"))
            return
        }

        if (!TsNative.loaded) {
            publish(
                Snapshot(
                    enabled = true,
                    mode = Mode.UNAVAILABLE,
                    backendState = "Unavailable",
                    error = "native_lib_missing",
                )
            )
            return
        }

        if (!runningNative.get()) {
            startNativeInternal(ctx)
        } else {
            refreshStatusInternal()
        }
    }

    private fun startNativeInternal(ctx: Context) {
        publish(Snapshot(enabled = true, mode = Mode.STARTING, backendState = "Starting"))
        pushInterfaces()

        val stateDir = java.io.File(ctx.filesDir, "tsnet-state")
        if (!stateDir.exists()) stateDir.mkdirs()

        val modelClean = Build.MODEL.lowercase().filter { it.isLetterOrDigit() }.ifEmpty { "device" }
        val hostname = "desk2xr-xr-${modelClean.take(24)}"
        val secret = generateSecretHex(24)

        try {
            val raw = TsNative.nativeStart(stateDir.absolutePath, hostname, secret)
            val json = JSONObject(raw)
            if (!json.optBoolean("ok", false)) {
                val err = json.optString("error", "start_failed")
                Log.w(TAG, "nativeStart failed: $err")
                publish(Snapshot(enabled = true, mode = Mode.ERROR, backendState = "Error", error = err))
                return
            }
            localSecret = secret
            socksPort = json.optInt("socks_port", 0)
            httpPort = json.optInt("http_port", 0)
            runningNative.set(true)
            Log.i(TAG, "Embedded tsnet started (socks=$socksPort http=$httpPort)")
            startPolling()
            refreshStatusInternal()
        } catch (t: Throwable) {
            Log.w(TAG, "nativeStart exception: ${t.message}")
            publish(Snapshot(enabled = true, mode = Mode.ERROR, backendState = "Error", error = t.message.orEmpty()))
        }
    }

    private fun stopNativeInternal() {
        pollFuture?.cancel(false)
        pollFuture = null
        if (runningNative.compareAndSet(true, false)) {
            autoLoginRequested.set(false)
            needsLoginEmptyPolls = 0
            socksPort = 0
            httpPort = 0
            localSecret = ""
            try {
                if (TsNative.loaded) TsNative.nativeStop()
            } catch (_: Throwable) {
            }
        }
    }

    private fun startPolling() {
        pollFuture?.cancel(false)
        pollFuture = executor.scheduleWithFixedDelay({
            try {
                if (!runningNative.get()) return@scheduleWithFixedDelay
                val osIp = detectSystemTailscaleIp()
                if (osIp != null) {
                    reconcileState()
                    return@scheduleWithFixedDelay
                }
                refreshStatusInternal()
            } catch (_: Throwable) {
            }
        }, 500L, 2000L, TimeUnit.MILLISECONDS)
    }

    private fun parseStatusJson(raw: String, enabled: Boolean): Snapshot {
        return try {
            val o = JSONObject(raw)
            val bs = o.optString("backend_state", "Stopped")
            val ip = o.optString("tailscale_ip", "")
            val authUrl = o.optString("auth_url", "")
            val hn = o.optString("hostname", "")
            val err = o.optString("error", "")
            val peers = ArrayList<TailscalePeer>()
            val arr = o.optJSONArray("peers")
            if (arr != null) {
                for (i in 0 until arr.length()) {
                    val po = arr.optJSONObject(i) ?: continue
                    val pip = po.optString("ip", "")
                    if (pip.isEmpty()) continue
                    peers.add(
                        TailscalePeer(
                            hostname = po.optString("hostname", pip),
                            dnsName = po.optString("dns_name", ""),
                            ip = pip,
                            online = po.optBoolean("online", false),
                        )
                    )
                }
            }
            val mode = when {
                !o.optBoolean("ok", true) -> Mode.ERROR
                bs == "Running" -> Mode.RUNNING
                bs == "NeedsLogin" -> Mode.NEEDS_LOGIN
                bs == "Stopped" -> Mode.OFF
                else -> Mode.STARTING
            }
            Snapshot(
                enabled = enabled,
                mode = mode,
                backendState = bs,
                tailscaleIp = ip,
                authUrl = authUrl,
                hostname = hn,
                peers = peers,
                error = err,
            )
        } catch (t: Throwable) {
            Snapshot(enabled = enabled, mode = Mode.ERROR, backendState = "Error", error = t.message.orEmpty())
        }
    }

    private fun refreshStatusInternal() {
        val ctx = appCtx ?: return
        if (!TsNative.loaded || !runningNative.get()) return
        try {
            val raw = TsNative.nativeStatusJson()
            var next = parseStatusJson(raw, isEnabled(ctx))
            if (next.enabled && next.mode == Mode.NEEDS_LOGIN && next.authUrl.isEmpty()) {
                needsLoginEmptyPolls++
                if (needsLoginEmptyPolls >= 3 && autoLoginRequested.compareAndSet(false, true)) {
                    pushInterfaces()
                    val loginRaw = TsNative.nativeStartLogin()
                    next = parseStatusJson(loginRaw, true)
                }
            } else {
                needsLoginEmptyPolls = 0
                if (next.mode == Mode.RUNNING) {
                    autoLoginRequested.set(false)
                }
            }
            val prev = currentSnapshot
            val prevOnline = prev.peers.count { it.online }
            val nextOnline = next.peers.count { it.online }
            if (next.mode != prev.mode || next.backendState != prev.backendState || nextOnline != prevOnline || next.error != prev.error) {
                Log.i(TAG, "state=${next.backendState} mode=${next.mode} hasAuth=${next.authUrl.isNotEmpty()} onlinePeers=$nextOnline/${next.peers.size} err=${next.error}")
            }
            if (next != prev) {
                publish(next)
            }
        } catch (t: Throwable) {
            Log.w(TAG, "refreshStatusInternal failed: ${t.message}")
        }
    }

    fun startLogin(onResult: ((String) -> Unit)? = null) {
        executor.execute {
            val ctx = appCtx ?: return@execute
            if (!isEnabled(ctx)) {
                setEnabled(ctx, true)
            }
            if (!runningNative.get() && TsNative.loaded) {
                startNativeInternal(ctx)
            }
            if (!runningNative.get()) {
                onResult?.invoke("")
                return@execute
            }
            try {
                pushInterfaces()
                val raw = TsNative.nativeStartLogin()
                val next = parseStatusJson(raw, true)
                publish(next)
                onResult?.invoke(next.authUrl)
            } catch (t: Throwable) {
                Log.w(TAG, "startLogin failed: ${t.message}")
                onResult?.invoke("")
            }
        }
    }

    fun logout() {
        executor.execute {
            if (!runningNative.get() || !TsNative.loaded) return@execute
            try {
                val raw = TsNative.nativeLogout()
                publish(parseStatusJson(raw, appCtx?.let { isEnabled(it) } ?: false))
            } catch (t: Throwable) {
                Log.w(TAG, "logout failed: ${t.message}")
            }
        }
    }

    fun openUdpRelay(remoteIp: String, remotePort: Int): Int {
        if (!shouldRouteEmbedded()) return 0
        return try {
            TsNative.nativeOpenUdpRelay(remoteIp, remotePort)
        } catch (_: Throwable) {
            0
        }
    }
}
