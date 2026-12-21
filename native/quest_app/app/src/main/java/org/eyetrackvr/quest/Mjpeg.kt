package org.eyetrackvr.quest

import java.io.BufferedOutputStream
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.ServerSocket
import java.net.Socket
import java.util.Collections
import java.util.concurrent.ConcurrentHashMap

const val MJPEG_PORT = 28352

/**
 * The face camera as a plain HTTP MJPEG stream (multipart/x-mixed-replace),
 * for face tracking apps on the PC. Serves side 0 of [frames]: the face camera
 * has a hub of its own. Every viewer gets the newest picture when it is ready
 * for one; a slow viewer skips pictures.
 */
class MjpegServer(
    private val frames: StreamFrames,
    private val port: Int = MJPEG_PORT,
    /** The address to listen on; null is every network. */
    private val address: InetAddress? = null,
) {
    @Volatile private var server: ServerSocket? = null
    private val clients = Collections.synchronizedSet(HashSet<Socket>())
    // Viewers in the middle of a write, and since when: one stuck there has gone (Wi-Fi dropped).
    private val writing = ConcurrentHashMap<Socket, Long>()
    // One encoding of a picture for every viewer.
    private var encoded: StreamFrame? = null
    private var encodedJpeg: ByteArray? = null

    val boundPort: Int get() = server?.localPort ?: 0
    /** False once stopped, or once the socket failed (the service then starts it again). */
    val running: Boolean get() = server != null

    fun start() {
        if (server != null) return
        val s = ServerSocket()
        s.reuseAddress = true
        s.bind(InetSocketAddress(address, port))
        server = s
        Thread({ accept(s) }, "EtvrMjpeg").start()
        Thread({ watch(s) }, "EtvrMjpegWatch").start()
    }

    fun stop() {
        runCatching { server?.close() }
        server = null
        synchronized(clients) { clients.toList() }.forEach { runCatching { it.close() } }
    }

    private fun accept(s: ServerSocket) {
        while (!s.isClosed) {
            val client = try {
                s.accept()
            } catch (e: Exception) {
                runCatching { s.close() }
                if (server === s) server = null
                return
            }
            Thread({ serve(client) }, "EtvrMjpegClient").start()
        }
    }

    /** Closes viewers whose writes have stopped getting through, so their threads end. */
    private fun watch(s: ServerSocket) {
        while (!s.isClosed) {
            runCatching { Thread.sleep(1000) }
            val now = System.nanoTime()
            for ((client, since) in writing) if (now - since > STUCK_NS) runCatching { client.close() }
        }
    }

    private fun serve(client: Socket) {
        clients.add(client)
        try {
            client.tcpNoDelay = true
            client.keepAlive = true
            client.soTimeout = 3000
            val input = client.getInputStream().bufferedReader(Charsets.US_ASCII)
            val request = input.readLine() ?: return
            while (!input.readLine().isNullOrEmpty()) Unit // the headers
            val out = BufferedOutputStream(client.getOutputStream(), 64 * 1024)
            val parts = request.split(' ')
            val path = parts.getOrNull(1)?.substringBefore('?') ?: ""
            if (parts[0] != "GET" || path !in PATHS) {
                out.write("HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".toByteArray())
                out.flush()
                return
            }
            out.write(
                ("HTTP/1.0 200 OK\r\n" +
                    "Content-Type: multipart/x-mixed-replace; boundary=$BOUNDARY\r\n" +
                    "Cache-Control: no-cache, no-store\r\nPragma: no-cache\r\n" +
                    "Connection: close\r\n\r\n").toByteArray()
            )
            out.flush()
            var sent = -1L
            while (!client.isClosed) {
                val count = frames.count(0)
                if (count != sent) {
                    sent = count
                    val jpeg = frames.latest(0)?.let { jpeg(it) }
                    if (jpeg != null) {
                        writing[client] = System.nanoTime()
                        out.write("--$BOUNDARY\r\nContent-Type: image/jpeg\r\nContent-Length: ${jpeg.size}\r\n\r\n".toByteArray())
                        out.write(jpeg)
                        out.write("\r\n".toByteArray())
                        out.flush()
                        writing.remove(client)
                    }
                }
                frames.awaitAny(count, 1000)
            }
        } catch (e: Exception) {
            // The viewer went away.
        } finally {
            runCatching { client.close() }
            clients.remove(client)
            writing.remove(client)
        }
    }

    @Synchronized
    private fun jpeg(frame: StreamFrame): ByteArray? {
        if (frame !== encoded) {
            encodedJpeg = frame.jpeg(QUALITY)
            encoded = frame
        }
        return encodedJpeg
    }

    companion object {
        const val BOUNDARY = "etvrframe"
        private const val QUALITY = 80
        private val PATHS = setOf("/", "/face")
        private const val STUCK_NS = 5_000_000_000L

        /** This headset's address on the local network (Wi-Fi first), for the PC to reach it. */
        fun localIpv4(): Inet4Address? = runCatching {
            NetworkInterface.getNetworkInterfaces().toList()
                .filter { it.isUp && !it.isLoopback }
                .sortedBy { if (it.name.startsWith("wlan")) 0 else 1 }
                .flatMap { it.inetAddresses.toList() }
                .firstOrNull { it is Inet4Address && it.isSiteLocalAddress } as Inet4Address?
        }.getOrNull()
    }
}
