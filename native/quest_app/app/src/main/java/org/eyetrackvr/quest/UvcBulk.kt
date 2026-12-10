package org.eyetrackvr.quest

import android.content.Context
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbEndpoint
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.util.Log

private const val TAG = "EtvrCamera"

/** One MJPEG mode of a camera, from its VideoStreaming descriptors. */
class UvcMode(val format: Int, val frame: Int, val width: Int, val height: Int, val interval: Int)

/**
 * The parts of UVC a camera with a bulk video endpoint needs: EyeTrackVR boards
 * are such cameras (UVC 1.5, MJPEG), and UVCAndroid's libuvc cannot open them.
 */
object UvcBulk {
    private const val SUBCLASS_CONTROL = 1
    private const val SUBCLASS_STREAMING = 2
    private const val CS_INTERFACE = 0x24
    private const val VC_HEADER = 0x01
    private const val VS_FORMAT_MJPEG = 0x06
    private const val VS_FRAME_MJPEG = 0x07

    private fun bulkIn(usbInterface: UsbInterface): UsbEndpoint? =
        (0 until usbInterface.endpointCount).map { usbInterface.getEndpoint(it) }.firstOrNull {
            it.type == UsbConstants.USB_ENDPOINT_XFER_BULK && it.direction == UsbConstants.USB_DIR_IN
        }

    private fun videoInterface(device: UsbDevice, subclass: Int): UsbInterface? =
        (0 until device.interfaceCount).map { device.getInterface(it) }.firstOrNull {
            it.interfaceClass == UsbConstants.USB_CLASS_VIDEO && it.interfaceSubclass == subclass && it.alternateSetting == 0
        }

    /** The VideoStreaming interface when the camera sends its pictures over a bulk endpoint. */
    fun streamInterface(device: UsbDevice): UsbInterface? =
        videoInterface(device, SUBCLASS_STREAMING)?.takeIf { bulkIn(it) != null }

    fun controlInterface(device: UsbDevice): UsbInterface? = videoInterface(device, SUBCLASS_CONTROL)

    fun endpoint(usbInterface: UsbInterface): UsbEndpoint? = bulkIn(usbInterface)

    private fun u8(raw: ByteArray, at: Int) = raw[at].toInt() and 0xFF
    private fun u16(raw: ByteArray, at: Int) = u8(raw, at) or (u8(raw, at + 1) shl 8)
    private fun u32(raw: ByteArray, at: Int) = u16(raw, at) or (u16(raw, at + 2) shl 16)

    /** The camera's UVC version (0x0150 is 1.5) and its MJPEG modes, from the raw descriptors. */
    fun describe(raw: ByteArray): Pair<Int, List<UvcMode>> {
        var version = 0x0100
        val modes = ArrayList<UvcMode>()
        var subclass = -1 // of the video interface the walk is inside, -1 outside one
        var format = 0
        var at = 0
        while (at + 2 <= raw.size) {
            val length = u8(raw, at)
            if (length < 2 || at + length > raw.size) break
            val type = u8(raw, at + 1)
            if (type == 0x04 && length >= 9) {
                subclass = if (u8(raw, at + 5) == UsbConstants.USB_CLASS_VIDEO) u8(raw, at + 6) else -1
            } else if (type == CS_INTERFACE && length >= 3) {
                val kind = u8(raw, at + 2)
                if (subclass == SUBCLASS_CONTROL && kind == VC_HEADER && length >= 5) {
                    version = u16(raw, at + 3)
                } else if (subclass == SUBCLASS_STREAMING && kind == VS_FORMAT_MJPEG && length >= 4) {
                    format = u8(raw, at + 3)
                } else if (subclass == SUBCLASS_STREAMING && kind == VS_FRAME_MJPEG && length >= 26 && format != 0) {
                    // The shortest interval on offer: a list, or a range's lower end.
                    val listed = u8(raw, at + 25)
                    val intervals = (0 until maxOf(listed, 1)).map { at + 26 + it * 4 }.filter { it + 4 <= at + length }
                    val interval = intervals.minOfOrNull { u32(raw, it) } ?: u32(raw, at + 21)
                    modes += UvcMode(format, u8(raw, at + 3), u16(raw, at + 5), u16(raw, at + 7), interval)
                }
            }
            at += length
        }
        return version to modes
    }

    /** The fastest mode of a small picture: eye cameras are about 240x240. */
    fun choose(modes: List<UvcMode>): UvcMode? {
        val order = compareBy<UvcMode>({ it.interval }, { it.width * it.height })
        return modes.filter { it.width in 160..800 }.minWithOrNull(order) ?: modes.minWithOrNull(order)
    }

    /** The probe/commit block asking for [mode], as long as the camera's UVC version has it. */
    fun request(mode: UvcMode, length: Int): ByteArray {
        val block = ByteArray(length)
        block[0] = 1 // bmHint: keep the frame interval
        block[2] = mode.format.toByte()
        block[3] = mode.frame.toByte()
        for (i in 0..3) block[4 + i] = (mode.interval ushr (8 * i)).toByte()
        return block
    }

    fun maxPayload(block: ByteArray): Int = if (block.size >= 26) u32(block, 22) else 0

    /**
     * The header length of the payload of [count] bytes at [at], which every
     * payload starts with: its first byte. 0 when that cannot be a header. The
     * flags after it are not checked: EyeTrackVR boards leave the end-of-header
     * bit clear.
     */
    fun headerLength(data: ByteArray, at: Int, count: Int): Int {
        if (count < 2) return 0
        val length = u8(data, at)
        return if (length in 2..12 && length <= count) length else 0
    }
}

/**
 * A UVC camera with a bulk video endpoint, read with Android's own USB calls:
 * USB access -> probe and commit the MJPEG mode -> one payload per bulk read,
 * the camera's JPEGs found in them by their markers.
 */
class UvcBulkSource(private val context: Context, private val camera: CameraDevice, onFrame: (Frame) -> Unit) :
    CameraSource(onFrame) {
    @Volatile private var running = false

    override fun start() {
        running = true
        step("Asking for USB access…")
        UsbAccess.request(context, camera.device) { granted ->
            if (running) {
                if (granted) Thread({ read() }, "EtvrUvc").start() else error = "USB permission denied"
            }
        }
    }

    override fun stop() {
        running = false
    }

    /** Until stopped: a camera that fell silent is opened again. */
    private fun read() {
        while (running) {
            session()
            if (running) Thread.sleep(RETRY_MS)
        }
    }

    private fun session() {
        val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        var connection: UsbDeviceConnection? = null
        val claimed = ArrayList<UsbInterface>()
        try {
            val device = camera.device
            val streaming = UvcBulk.streamInterface(device) ?: throw IllegalStateException("No bulk video interface")
            val endpoint = UvcBulk.endpoint(streaming)!!
            step("Opening the camera…")
            val opened = manager.openDevice(device) ?: throw IllegalStateException("Cannot open the USB device")
            connection = opened
            val (version, modes) = UvcBulk.describe(opened.rawDescriptors ?: ByteArray(0))
            val mode = UvcBulk.choose(modes) ?: throw IllegalStateException("The camera has no MJPEG mode")
            Log.i(TAG, "${camera.label}: UVC 0x%04x, %dx%d every %d00 ns".format(version, mode.width, mode.height, mode.interval))
            // Taken from the system's own camera driver, if it holds them.
            for (usbInterface in listOfNotNull(UvcBulk.controlInterface(device), streaming)) {
                if (!opened.claimInterface(usbInterface, true)) throw IllegalStateException("The camera is in use")
                claimed += usbInterface
            }
            val payload = negotiate(opened, streaming.id, version, mode)
            error = null
            step("Open (${mode.width}x${mode.height}), waiting for pictures…")

            // Several payloads per read when they are whole packets: a read ends at the
            // first short packet, so the payloads in it stay in step with the buffer.
            val whole = payload % endpoint.maxPacketSize == 0
            val buffer = ByteArray(if (whole) payload * maxOf(1, READ_BYTES / payload) else payload)
            val stream = JpegStream()
            var quietSince = System.nanoTime()
            var pictures = false
            while (running) {
                val count = opened.bulkTransfer(endpoint, buffer, buffer.size, 500)
                val now = System.nanoTime()
                if (count <= 0) {
                    if (now - quietSince > QUIET_NS) throw IllegalStateException("The camera stopped sending pictures")
                    continue
                }
                quietSince = now
                var newest: ByteArray? = null
                var at = 0
                while (at < count) {
                    val size = minOf(payload, count - at)
                    val header = UvcBulk.headerLength(buffer, at, size)
                    stream.add(buffer, at + header, size - header)?.let { newest = it }
                    at += size
                }
                val frame = newest?.let { Frame(it, now) } ?: continue
                onFrame(frame)
                if (!pictures) {
                    pictures = true
                    Log.i(TAG, "${camera.label}: first picture, ${frame.width}x${frame.height}")
                }
            }
        } catch (e: Exception) {
            if (running) {
                Log.w(TAG, "UVC camera stopped", e)
                error = e.message ?: "Camera error"
            }
        } finally {
            for (usbInterface in claimed) runCatching { connection?.releaseInterface(usbInterface) }
            runCatching { connection?.close() }
        }
    }

    /**
     * Probe, then commit: the camera starts sending once the mode is committed.
     * Returns the size of one payload, which is what one bulk read must ask for.
     */
    private fun negotiate(connection: UsbDeviceConnection, streaming: Int, version: Int, mode: UvcMode): Int {
        // The block grew with the UVC version; a camera may still only take a shorter one.
        val lengths = listOf(48, 34, 26).filter { it <= if (version >= 0x0150) 48 else if (version >= 0x0110) 34 else 26 }
        for (length in lengths) {
            val block = UvcBulk.request(mode, length)
            if (connection.controlTransfer(SET, SET_CUR, PROBE, streaming, block, length, TIMEOUT_MS) < 0) continue
            val answer = ByteArray(length)
            if (connection.controlTransfer(GET, GET_CUR, PROBE, streaming, answer, length, TIMEOUT_MS) < 26) continue
            if (connection.controlTransfer(SET, SET_CUR, COMMIT, streaming, answer, length, TIMEOUT_MS) < 0) continue
            val payload = UvcBulk.maxPayload(answer)
            Log.i(TAG, "${camera.label}: committed, payload $payload bytes")
            return if (payload in 64..MAX_PAYLOAD) payload else DEFAULT_PAYLOAD
        }
        throw IllegalStateException("The camera refused its video mode")
    }

    private companion object {
        const val SET = 0x21 // class request to an interface, host to device
        const val GET = 0xA1
        const val SET_CUR = 0x01
        const val GET_CUR = 0x81
        const val PROBE = 0x0100
        const val COMMIT = 0x0200
        const val TIMEOUT_MS = 1000
        const val RETRY_MS = 1000L
        const val READ_BYTES = 16384
        const val QUIET_NS = 3_000_000_000L
        const val MAX_PAYLOAD = 1 shl 20
        const val DEFAULT_PAYLOAD = 1 shl 16
    }
}
