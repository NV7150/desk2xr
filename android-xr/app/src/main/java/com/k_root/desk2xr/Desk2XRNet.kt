package com.k_root.desk2xr

import java.io.IOException
import java.net.HttpURLConnection
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Socket
import java.net.URL
import java.util.concurrent.atomic.AtomicReference

object Desk2XRNet {
    fun shouldRouteViaEmbedded(host: String): Boolean {
        val h = host.trim()
        if (h.isEmpty() || h == "127.0.0.1" || h.equals("localhost", ignoreCase = true)) return false
        return HostDiscovery.isTailscaleOrCgnatAddress(h) && EmbeddedTailscaleManager.shouldRouteEmbedded()
    }

    fun openHttpUrl(rawUrl: String): HttpURLConnection {
        val parsed = URL(rawUrl)
        val host = parsed.host
        if (parsed.protocol.equals("http", ignoreCase = true) && shouldRouteViaEmbedded(host)) {
            val gatePort = EmbeddedTailscaleManager.httpPort
            val secret = EmbeddedTailscaleManager.localSecret
            if (gatePort > 0 && secret.isNotEmpty()) {
                val port = if (parsed.port > 0) parsed.port else 80
                val pathAndQuery = buildString {
                    append(if (parsed.path.isNullOrEmpty()) "/" else parsed.path)
                    if (!parsed.query.isNullOrEmpty()) {
                        append('?').append(parsed.query)
                    }
                }
                val rewritten = "http://127.0.0.1:$gatePort/ts/$secret/$host:$port$pathAndQuery"
                return URL(rewritten).openConnection() as HttpURLConnection
            }
        }
        return parsed.openConnection() as HttpURLConnection
    }

    fun connectTcp(
        host: String,
        port: Int,
        timeoutMs: Int,
        socketHolder: AtomicReference<Socket?>? = null,
        configure: ((Socket) -> Unit)? = null,
    ): Socket {
        if (!shouldRouteViaEmbedded(host)) {
            val sock = Socket()
            socketHolder?.set(sock)
            configure?.invoke(sock)
            sock.connect(InetSocketAddress(host, port), timeoutMs)
            return sock
        }

        if (!EmbeddedTailscaleManager.isEmbeddedRunning()) {
            throw IOException("Embedded Tailscale is not running yet")
        }

        val socksPort = EmbeddedTailscaleManager.socksPort
        val secret = EmbeddedTailscaleManager.localSecret
        if (socksPort <= 0 || secret.isEmpty()) {
            throw IOException("Embedded Tailscale SOCKS5 proxy is not ready")
        }

        val sock = Socket()
        socketHolder?.set(sock)
        var ok = false
        try {
            sock.connect(InetSocketAddress("127.0.0.1", socksPort), timeoutMs)
            sock.soTimeout = timeoutMs
            sock.tcpNoDelay = true
            val out = sock.getOutputStream()
            val inp = sock.getInputStream()

            // RFC 1928 greeting: VER=5, NMETHODS=1, METHOD=0x02 (username/password)
            out.write(byteArrayOf(0x05, 0x01, 0x02))
            out.flush()
            val methodResp = readExactly(inp, 2)
            if (methodResp[0] != 0x05.toByte() || methodResp[1] != 0x02.toByte()) {
                throw IOException("SOCKS5 method rejected")
            }

            // RFC 1929 auth: VER=1, ULEN, UNAME="d2x", PLEN, PASS=secret
            val userBytes = "d2x".toByteArray(Charsets.US_ASCII)
            val passBytes = secret.toByteArray(Charsets.US_ASCII)
            val authReq = ByteArray(3 + userBytes.size + passBytes.size)
            authReq[0] = 0x01
            authReq[1] = userBytes.size.toByte()
            System.arraycopy(userBytes, 0, authReq, 2, userBytes.size)
            authReq[2 + userBytes.size] = passBytes.size.toByte()
            System.arraycopy(passBytes, 0, authReq, 3 + userBytes.size, passBytes.size)
            out.write(authReq)
            out.flush()
            val authResp = readExactly(inp, 2)
            if (authResp[0] != 0x01.toByte() || authResp[1] != 0x00.toByte()) {
                throw IOException("SOCKS5 auth failed")
            }

            // SOCKS5 CONNECT request
            val ipv4 = tryParseIpv4(host)
            val req = if (ipv4 != null) {
                byteArrayOf(
                    0x05, 0x01, 0x00, 0x01,
                    ipv4[0], ipv4[1], ipv4[2], ipv4[3],
                    ((port ushr 8) and 0xFF).toByte(), (port and 0xFF).toByte(),
                )
            } else {
                val dom = host.toByteArray(Charsets.US_ASCII)
                val arr = ByteArray(7 + dom.size)
                arr[0] = 0x05
                arr[1] = 0x01
                arr[2] = 0x00
                arr[3] = 0x03
                arr[4] = dom.size.toByte()
                System.arraycopy(dom, 0, arr, 5, dom.size)
                arr[5 + dom.size] = ((port ushr 8) and 0xFF).toByte()
                arr[6 + dom.size] = (port and 0xFF).toByte()
                arr
            }
            out.write(req)
            out.flush()

            val hdr = readExactly(inp, 4)
            if (hdr[0] != 0x05.toByte() || hdr[1] != 0x00.toByte()) {
                throw IOException("SOCKS5 connect failed (rep=${hdr[1].toInt() and 0xFF})")
            }
            when (hdr[3].toInt() and 0xFF) {
                0x01 -> readExactly(inp, 6) // IPv4 + port
                0x04 -> readExactly(inp, 18) // IPv6 + port
                0x03 -> {
                    val dlen = readExactly(inp, 1)[0].toInt() and 0xFF
                    readExactly(inp, dlen + 2)
                }
                else -> throw IOException("SOCKS5 unknown atyp")
            }

            sock.soTimeout = 0
            configure?.invoke(sock)
            ok = true
            return sock
        } catch (e: Exception) {
            android.util.Log.w("Desk2XRTsNet", "SOCKS5 connect port=$port timeout=${timeoutMs}ms failed: ${e.javaClass.simpleName}: ${e.message}")
            throw e
        } finally {
            if (!ok) {
                try { sock.close() } catch (_: Exception) {}
            }
        }
    }

    fun resolveUdpEndpoint(host: String, port: Int): Pair<InetAddress, Int>? {
        if (port <= 0) return null
        if (shouldRouteViaEmbedded(host)) {
            val localPort = EmbeddedTailscaleManager.openUdpRelay(host, port)
            if (localPort > 0) {
                return try {
                    InetAddress.getByName("127.0.0.1") to localPort
                } catch (_: Exception) {
                    null
                }
            }
            return null
        }
        return try {
            InetAddress.getByName(host) to port
        } catch (_: Exception) {
            null
        }
    }

    private fun readExactly(inp: java.io.InputStream, len: Int): ByteArray {
        val buf = ByteArray(len)
        var off = 0
        while (off < len) {
            val n = inp.read(buf, off, len - off)
            if (n <= 0) throw IOException("Unexpected EOF in SOCKS5 handshake")
            off += n
        }
        return buf
    }

    private fun tryParseIpv4(s: String): ByteArray? {
        val parts = s.split('.')
        if (parts.size != 4) return null
        val out = ByteArray(4)
        for (i in 0 until 4) {
            val v = parts[i].toIntOrNull() ?: return null
            if (v !in 0..255) return null
            out[i] = v.toByte()
        }
        return out
    }
}
