package org.eyetrackvr.quest

import android.os.Build
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketAddress
import java.net.SocketTimeoutException
import java.util.concurrent.ConcurrentHashMap

private const val TAG = "EtvrLink"
const val LINK_PORT = 28350
const val PASS_ADDRESS = "/etvr/quest/next"

// A PC running EyeTrackVR, heard through its probe
class Pc(val name: String, val address: InetAddress, val seenMs: Long)

// The Quest's side of quest_link.py
class PcLink(
    private val mode: () -> String,
    private val eyes: () -> List<String>,
    private val trustedPc: () -> String,
) {
    private var socket: DatagramSocket? = null
    @Volatile private var running = false
    private val pcs = ConcurrentHashMap<String, Pc>()
    private val subscribers = ConcurrentHashMap<SocketAddress, Long>()

    fun start() {
        if (running) return
        running = true
        Thread({ listen() }, "EtvrLink").start()
    }

    fun stop() {
        running = false
        socket?.close()
    }

    // PCs heard in the last few seconds, by name
    fun pcs(): List<Pc> {
        val now = System.currentTimeMillis()
        return pcs.values.filter { now - it.seenMs <= PC_TTL_MS }.sortedBy { it.name }
    }

    // True while the confirmed PC is asking for eye data
    fun subscribed(): Boolean {
        val now = System.currentTimeMillis()
        return subscribers.values.any { it > now }
    }

    private fun listen() {
        while (running) {
            try {
                val s = DatagramSocket(null)
                s.reuseAddress = true
                s.broadcast = true
                s.soTimeout = 1000
                s.bind(InetSocketAddress(LINK_PORT))
                socket = s
                val buffer = ByteArray(1024)
                while (running) {
                    val packet = DatagramPacket(buffer, buffer.size)
                    try {
                        s.receive(packet)
                    } catch (e: SocketTimeoutException) {
                        continue
                    }
                    handle(s, packet)
                }
            } catch (e: Exception) {
                if (running) {
                    Log.w(TAG, "Link socket failed, retrying", e)
                    Thread.sleep(1000)
                }
            } finally {
                socket?.close()
            }
        }
    }

    private fun handle(s: DatagramSocket, packet: DatagramPacket) {
        val message = try {
            JSONObject(String(packet.data, 0, packet.length, Charsets.UTF_8))
        } catch (e: Exception) {
            return
        }
        val name = message.optString("name").take(40)
        if (name.isEmpty()) return
        when (message.optString("etvr")) {
            "probe" -> {
                pcs[name] = Pc(name, packet.address, System.currentTimeMillis())
                val reply = JSONObject()
                    .put("etvr", "quest")
                    .put("name", Build.MODEL ?: "Headset")
                    .put("mode", mode())
                    .put("stream", STREAM_PORT)
                    .put("eyes", JSONArray(eyes()))
                    // The PC chosen here: that PC offers to change over to this Quest's tracking
                    .put("pc", trustedPc())
                    .put("v", 1)
                    .toString().toByteArray(Charsets.UTF_8)
                s.send(DatagramPacket(reply, reply.size, packet.socketAddress))
            }
            "sub" -> if (mode() == Mode.PC && name == trustedPc()) {
                subscribers[packet.socketAddress] = System.currentTimeMillis() + SUBSCRIPTION_MS
            }
        }
    }

    // One model pass, untouched, to the confirmed PC: it does everything after the model
    fun sendPass(pass: NextPass, nowNs: Long) {
        val s = socket ?: return
        val now = System.currentTimeMillis()
        var datagram: ByteArray? = null
        for ((address, until) in subscribers) {
            if (until <= now) {
                subscribers.remove(address)
                continue
            }
            val bytes = datagram ?: passMessage(pass, nowNs).also { datagram = it }
            try {
                s.send(DatagramPacket(bytes, bytes.size, address))
            } catch (e: Exception) {
                // The network dropped: the PC subscribes again when it is back
            }
        }
    }

    private companion object {
        const val PC_TTL_MS = 6000L
        const val SUBSCRIPTION_MS = 3000L
    }
}

// quest_link.parse_pass: sequence number, valid eyes, age of the camera pictures in ms, the model's file name, its 12 outputs, 2 pupil values, and optionally 2 squint values
fun passMessage(pass: NextPass, nowNs: Long): ByteArray {
    val hasSquint = !pass.squint[0].isNaN() && !pass.squint[1].isNaN()
    val args = ArrayList<Any>(4 + NEXT_OUTPUTS + if (hasSquint) 4 else 2)
    args += pass.seq
    args += (if (pass.valid[LEFT]) 1 else 0) or (if (pass.valid[RIGHT]) 2 else 0)
    args += ((nowNs - pass.frameNs) / 1_000_000L).coerceIn(0L, 1000L).toInt()
    args += NEXT_MODEL
    for (v in pass.raw) args += v
    args += pass.pupil[0]
    args += pass.pupil[1]
    if (hasSquint) {
        args += pass.squint[0]
        args += pass.squint[1]
    }
    return Osc.message(PASS_ADDRESS, *args.toTypedArray())
}

// VRChat on this headset: its OSC input on 127.0.0.1:9000 (vrchat_osc_sender.py)
class VrchatSender {
    private val socket = DatagramSocket()
    private val target = InetSocketAddress(InetAddress.getLoopbackAddress(), 9000)

    private fun send(address: String, vararg args: Any) {
        val bytes = Osc.message(address, *args)
        try {
            socket.send(DatagramPacket(bytes, bytes.size, target))
        } catch (e: Exception) {
            // VRChat is not running: nothing listens yet
        }
    }

    fun send(left: EyeOut, right: EyeOut) {
        // One eye tracked: the other mirrors it
        val l = if (left.valid) left else right
        val r = if (right.valid) right else left
        if (!l.valid) return
        send("/tracking/eye/LeftRightVec", l.x, l.y, 1f, r.x, r.y, 1f)
        // 0.75 is a normally open lid; VRChat wants 0 = open, 1 = closed
        val open = ((l.lid + r.lid) / 2f / SmartCal.LID_TARGET.toFloat()).coerceIn(0f, 1f)
        send("/tracking/eye/EyesClosedAmount", 1f - open)
        send("/avatar/parameters/v2/EyeLeftX", l.x)
        send("/avatar/parameters/v2/EyeLeftY", l.y)
        send("/avatar/parameters/v2/EyeRightX", r.x)
        send("/avatar/parameters/v2/EyeRightY", r.y)
        send("/avatar/parameters/v2/EyeLidLeft", l.lid)
        send("/avatar/parameters/v2/EyeLidRight", r.lid)
        val lSquint = if (l.squint.isFinite()) maxOf(l.squint, l.squeeze) else l.squeeze
        val rSquint = if (r.squint.isFinite()) maxOf(r.squint, r.squeeze) else r.squeeze
        send("/avatar/parameters/v2/EyeSquintLeft", lSquint)
        send("/avatar/parameters/v2/EyeSquintRight", rSquint)
        send("/avatar/parameters/v2/EyeSquint", (lSquint + rSquint) / 2f)
        send("/avatar/parameters/v2/CheekSquintLeft", l.squeeze)
        send("/avatar/parameters/v2/CheekSquintRight", r.squeeze)
    }

    fun close() = socket.close()
}
