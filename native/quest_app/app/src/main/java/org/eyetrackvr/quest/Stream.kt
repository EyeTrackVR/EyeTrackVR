package org.eyetrackvr.quest

import java.io.DataInputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.ByteBuffer
import java.util.Collections

const val STREAM_PORT = 28351

/** What the stream needs of a camera picture, and of where the pictures come from. */
interface StreamFrame {
    val timeNs: Long

    /** The picture as JPEG; [quality] is ignored when the camera made the JPEG itself. */
    fun jpeg(quality: Int): ByteArray?
}

interface StreamFrames {
    /** Blocks until either eye has a new picture, or the timeout passes. Returns the new total. */
    fun awaitAny(after: Long, timeoutMs: Long): Long
    fun latest(side: Int): StreamFrame?
    fun count(side: Int): Long
}

/**
 * JPEG quality, led by the link: every picture that had to be skipped lowers
 * it (a smaller picture gets through sooner), a calm spell raises it again.
 */
class StreamQuality {
    var current = MAX
        private set
    private var changedNs = Long.MIN_VALUE / 2
    private var droppedNs = Long.MIN_VALUE / 2

    fun dropped(nowNs: Long) {
        droppedNs = nowNs
        if (current > MIN && nowNs - changedNs >= DOWN_NS) {
            current = maxOf(MIN, current - 10)
            changedNs = nowNs
        }
    }

    fun sent(nowNs: Long) {
        if (current < MAX && nowNs - droppedNs >= CALM_NS && nowNs - changedNs >= UP_NS) {
            current = minOf(MAX, current + 5)
            changedNs = nowNs
        }
    }

    companion object {
        const val MAX = 75
        const val MIN = 50
        private const val DOWN_NS = 250_000_000L
        private const val UP_NS = 1_000_000_000L
        private const val CALM_NS = 2_000_000_000L
    }
}

/**
 * The frames the PC has not acknowledged yet. An eye is sent only while fewer
 * than [WINDOW] of its frames are on the way, so a slow link makes the Quest
 * skip pictures instead of queueing them behind each other.
 */
class StreamWindow {
    private val unacked = Array(2) { ArrayDeque<Pair<Int, Long>>() } // seq, when it was sent

    @Synchronized fun canSend(side: Int) = unacked[side].size < WINDOW

    @Synchronized fun sent(side: Int, seq: Int, nowNs: Long) {
        unacked[side].addLast(Pair(seq, nowNs))
    }

    /** The PC has everything up to [seq]. */
    @Synchronized fun acked(seq: Int) {
        for (queue in unacked) while (queue.isNotEmpty() && queue.first().first - seq <= 0) queue.removeFirst()
    }

    /** True when the PC has stopped answering. */
    @Synchronized fun stalled(nowNs: Long) = unacked.any { it.isNotEmpty() && nowNs - it.first().second > STALL_NS }

    companion object {
        const val WINDOW = 2
        private const val STALL_NS = 3_000_000_000L
    }
}

/**
 * One frame on the wire (quest_stream.py): u8 1, u8 eye, u8 codec (1 = JPEG),
 * u8 0, u32 seq, u64 capture time, u64 send time (microseconds), u32 length,
 * the picture. Big-endian.
 */
fun streamFrame(side: Int, seq: Int, captureNs: Long, sendNs: Long, jpeg: ByteArray): ByteArray =
    ByteBuffer.allocate(STREAM_HEADER + jpeg.size)
        .put(1).put(side.toByte()).put(1).put(0)
        .putInt(seq).putLong(captureNs / 1000).putLong(sendNs / 1000).putInt(jpeg.size)
        .put(jpeg).array()

const val STREAM_HEADER = 28

/**
 * The cameras for the PC, both eyes on one TCP connection that the PC opens.
 * Built for a live picture: the newest frame of an eye goes out the moment it
 * is there, encoded only then, and older ones are never sent late.
 */
class StreamServer(
    private val frames: StreamFrames,
    private val port: Int = STREAM_PORT,
    private val clock: () -> Long = System::nanoTime,
    /** The address to listen on; null is every network. */
    private val address: InetAddress? = null,
) {
    @Volatile private var server: ServerSocket? = null
    private val clients = Collections.synchronizedSet(HashSet<Socket>())

    /** The port in use (for a [port] of 0, the one the system chose). */
    val boundPort: Int get() = server?.localPort ?: 0

    fun start() {
        if (server != null) return
        val s = ServerSocket()
        s.reuseAddress = true
        s.bind(InetSocketAddress(address, port))
        server = s
        Thread({ accept(s) }, "EtvrStream").start()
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
                return
            }
            Thread({ serve(client) }, "EtvrStreamClient").start()
        }
    }

    private fun serve(client: Socket) {
        clients.add(client)
        try {
            client.tcpNoDelay = true
            // A backstop only: the window below keeps far less than this on the way.
            client.sendBufferSize = 64 * 1024
            client.soTimeout = 3000
            val input = DataInputStream(client.getInputStream())
            val hello = ByteArray(8)
            input.readFully(hello)
            if (String(hello, 0, 4, Charsets.US_ASCII) != "ETVS" || hello[4].toInt() != 1) return
            val eyes = hello[5].toInt() and 3
            if (eyes == 0) return
            client.soTimeout = 0
            val window = StreamWindow()
            Thread({
                try {
                    while (true) window.acked(input.readInt())
                } catch (e: Exception) {
                    runCatching { client.close() } // the PC went away
                }
            }, "EtvrStreamAcks").start()
            send(client, eyes, window)
        } catch (e: Exception) {
            // The PC closed the stream.
        } finally {
            runCatching { client.close() }
            clients.remove(client)
        }
    }

    private fun send(client: Socket, eyes: Int, window: StreamWindow) {
        val out = client.getOutputStream()
        val quality = StreamQuality()
        val sentCount = longArrayOf(-1, -1) // which picture of each eye went out last
        val held = BooleanArray(2) // the eye had a picture ready that the link was not ready for
        var total = -1L
        var seq = 0
        var first = LEFT
        while (!client.isClosed) {
            var waiting = false
            for (k in 0..1) {
                val side = (first + k) % 2
                if (eyes and (1 shl side) == 0) continue
                val count = frames.count(side)
                if (count == sentCount[side]) continue
                val frame = frames.latest(side) ?: continue
                if (!window.canSend(side)) {
                    waiting = true // goes out, or is replaced by a newer one, once the PC answers
                    held[side] = true
                    continue
                }
                val now = clock()
                // Pictures that came and went while the link was busy (not a camera or thread hiccup).
                if (held[side] && count - sentCount[side] > 1) quality.dropped(now)
                held[side] = false
                sentCount[side] = count
                val jpeg = frame.jpeg(quality.current) ?: continue
                seq++
                out.write(streamFrame(side, seq, frame.timeNs, clock(), jpeg))
                window.sent(side, seq, now)
                quality.sent(now)
            }
            first = 1 - first // neither eye is always second
            if (window.stalled(clock())) return
            // Held up: look again shortly for the PC's answer, sooner still for the other eye's next picture.
            total = frames.awaitAny(total, if (waiting) 4 else 200)
        }
    }
}
