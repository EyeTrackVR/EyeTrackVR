package org.eyetrackvr.quest

import android.util.Log
import java.io.ByteArrayOutputStream
import java.io.DataOutputStream
import java.net.DatagramPacket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.MulticastSocket
import java.net.NetworkInterface
import java.net.SocketTimeoutException

/** The headset's fixed name on the local network: http://hmd-etvr-face.local:28352/ whatever its IP. */
const val MDNS_HOST = "hmd-etvr-face"

/**
 * Answers mDNS (RFC 6762) questions for [MDNS_HOST].local with the headset's
 * current IPv4 address, and announces it whenever it joins a network. Only
 * the one name: no service discovery.
 */
class MdnsResponder(private val host: String = MDNS_HOST) {
    @Volatile private var running = false
    @Volatile private var socket: MulticastSocket? = null

    fun start() {
        if (running) return
        running = true
        Thread({ loop() }, "EtvrMdns").start()
    }

    fun stop() {
        running = false
        runCatching { socket?.close() }
    }

    /** The network changed: join it again and announce the new address. */
    fun restart() {
        val s = socket
        socket = null // so its loop does not take the close for a failure
        runCatching { s?.close() }
    }

    private fun loop() {
        while (running) {
            var s: MulticastSocket? = null
            try {
                val ip = MjpegServer.localIpv4()
                if (ip == null) {
                    Thread.sleep(2000)
                    continue
                }
                val nif = NetworkInterface.getByInetAddress(ip)
                s = MulticastSocket(null).apply {
                    reuseAddress = true
                    bind(InetSocketAddress(PORT))
                    timeToLive = 255
                    soTimeout = 1000
                    if (nif != null) networkInterface = nif
                }
                socket = s
                s.joinGroup(InetSocketAddress(GROUP, PORT), nif)
                Log.i(TAG, "$host.local is ${ip.hostAddress}")
                val responder = MdnsAnswers(host, ip.address)
                val group = InetSocketAddress(GROUP, PORT)
                // Announced twice, a second apart (RFC 6762 8.3).
                var announcements = 0
                var nextAnnounce = 0L
                var checked = System.nanoTime()
                val buffer = ByteArray(9000)
                while (running) {
                    val now = System.nanoTime()
                    if (announcements < 2 && now >= nextAnnounce) {
                        val bytes = responder.announcement()
                        s.send(DatagramPacket(bytes, bytes.size, group))
                        announcements++
                        nextAnnounce = now + 1_000_000_000L
                    }
                    // A new address without a network callback (a DHCP renewal): start over.
                    if (now - checked > 3_000_000_000L) {
                        checked = now
                        if (MjpegServer.localIpv4() != ip) break
                    }
                    val packet = DatagramPacket(buffer, buffer.size)
                    try {
                        s.receive(packet)
                    } catch (e: SocketTimeoutException) {
                        continue
                    }
                    val reply = responder.answer(packet.data, packet.length, packet.port != PORT) ?: continue
                    val target = if (reply.unicast) packet.socketAddress else group
                    s.send(DatagramPacket(reply.bytes, reply.bytes.size, target))
                }
            } catch (e: Exception) {
                if (running && socket === s) {
                    Log.w(TAG, "mDNS failed, retrying", e)
                    Thread.sleep(1000)
                }
            } finally {
                runCatching { s?.close() }
            }
        }
    }

    private companion object {
        const val TAG = "EtvrMdns"
        const val PORT = 5353
        val GROUP: InetAddress = InetAddress.getByName("224.0.0.251")
    }
}

/** The mDNS messages for one name and address, on their own for the tests. */
class MdnsAnswers(host: String, private val ipv4: ByteArray) {
    class Reply(val bytes: ByteArray, val unicast: Boolean)

    private val name = "$host.local"
    private val encodedName: ByteArray = ByteArrayOutputStream().apply {
        for (label in name.split('.')) {
            val bytes = label.toByteArray(Charsets.UTF_8)
            write(bytes.size)
            write(bytes)
        }
        write(0)
    }.toByteArray()

    /** The unsolicited answer sent on joining a network. */
    fun announcement(): ByteArray = message(id = 0, question = null, questions = 0, nsec = false, legacy = false)

    /**
     * The reply to a query, or null when it asks nothing of this name. [legacy]:
     * it came from a port other than 5353 (a plain DNS resolver), which wants
     * its question back and the answer sent to it alone.
     */
    fun answer(data: ByteArray, length: Int, legacy: Boolean): Reply? {
        if (length < HEADER) return null
        if (u16(data, 2) and 0x8000 != 0) return null // a response, not a question
        val questions = u16(data, 4)
        var at = HEADER
        var wantA = false
        var wantAaaa = false
        var unicast = legacy
        repeat(questions) {
            val (qname, end) = readName(data, length, at) ?: return null
            if (end + 4 > length) return null
            val type = u16(data, end)
            val cls = u16(data, end + 2)
            at = end + 4
            if (!qname.equals(name, ignoreCase = true) || (cls and 0x7FFF) !in setOf(CLASS_IN, CLASS_ANY)) return@repeat
            if (cls and 0x8000 != 0) unicast = true // the QU bit
            when (type) {
                TYPE_A, TYPE_ANY -> wantA = true
                TYPE_AAAA -> wantAaaa = true
            }
        }
        if (!wantA && !wantAaaa) return null
        val question = if (legacy) data.copyOfRange(HEADER, at) else null
        val bytes = message(
            id = if (legacy) u16(data, 0) else 0, question = question,
            questions = if (legacy) questions else 0, nsec = !wantA, legacy = legacy,
        )
        return Reply(bytes, unicast)
    }

    /** An answer: the A record, or for an AAAA question an NSEC saying there is only A (with A added). */
    private fun message(id: Int, question: ByteArray?, questions: Int, nsec: Boolean, legacy: Boolean): ByteArray {
        val out = ByteArrayOutputStream()
        val data = DataOutputStream(out)
        // The cache-flush bit marks this as the whole truth; a plain DNS resolver must not see it.
        val cls = if (legacy) CLASS_IN else CLASS_IN or 0x8000
        val ttl = if (legacy) 10 else TTL
        data.writeShort(id)
        data.writeShort(0x8400) // a response, authoritative
        data.writeShort(questions)
        data.writeShort(1)
        data.writeShort(0)
        data.writeShort(if (nsec) 1 else 0)
        question?.let { data.write(it) }
        if (nsec) {
            data.write(encodedName)
            data.writeShort(TYPE_NSEC)
            data.writeShort(cls)
            data.writeInt(ttl)
            data.writeShort(encodedName.size + 3)
            data.write(encodedName)
            data.write(byteArrayOf(0, 1, 0x40)) // window 0, one byte: type 1 (A) only
        }
        data.write(encodedName)
        data.writeShort(TYPE_A)
        data.writeShort(cls)
        data.writeInt(ttl)
        data.writeShort(4)
        data.write(ipv4)
        return out.toByteArray()
    }

    private fun u16(data: ByteArray, at: Int) = ((data[at].toInt() and 0xFF) shl 8) or (data[at + 1].toInt() and 0xFF)

    /** A name at [start], following compression pointers. Returns it and where the record goes on. */
    private fun readName(data: ByteArray, length: Int, start: Int): Pair<String, Int>? {
        val labels = ArrayList<String>()
        var at = start
        var end = -1
        var jumps = 0
        while (true) {
            if (at >= length) return null
            val size = data[at].toInt() and 0xFF
            when {
                size == 0 -> {
                    if (end < 0) end = at + 1
                    return labels.joinToString(".") to end
                }
                size and 0xC0 == 0xC0 -> {
                    if (at + 1 >= length || ++jumps > 16) return null
                    if (end < 0) end = at + 2
                    at = ((size and 0x3F) shl 8) or (data[at + 1].toInt() and 0xFF)
                }
                size and 0xC0 != 0 -> return null
                else -> {
                    if (at + 1 + size > length) return null
                    labels += String(data, at + 1, size, Charsets.UTF_8)
                    at += 1 + size
                }
            }
        }
    }

    private companion object {
        const val HEADER = 12
        const val TYPE_A = 1
        const val TYPE_AAAA = 28
        const val TYPE_NSEC = 47
        const val TYPE_ANY = 255
        const val CLASS_IN = 1
        const val CLASS_ANY = 255
        const val TTL = 120
    }
}
