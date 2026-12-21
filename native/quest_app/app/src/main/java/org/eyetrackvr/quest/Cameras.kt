package org.eyetrackvr.quest

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import com.herohan.uvcapp.CameraHelper
import com.herohan.uvcapp.ICameraHelper
import com.hoho.android.usbserial.driver.CdcAcmSerialDriver
import com.hoho.android.usbserial.driver.UsbSerialPort
import com.hoho.android.usbserial.driver.UsbSerialProber
import com.serenegiant.usb.Size
import com.serenegiant.usb.UVCCamera
import com.serenegiant.usb.UVCParam

private const val TAG = "EtvrCamera"

fun registerReceiverCompat(context: Context, receiver: BroadcastReceiver, filter: IntentFilter, exported: Boolean) {
    if (Build.VERSION.SDK_INT >= 33) {
        context.registerReceiver(receiver, filter, if (exported) Context.RECEIVER_EXPORTED else Context.RECEIVER_NOT_EXPORTED)
    } else {
        @Suppress("UnspecifiedRegisterReceiverFlag")
        context.registerReceiver(receiver, filter)
    }
}

// A USB device that can be an eye camera. [number] tells identical ones apart on screen (0: the only one)
class CameraDevice(val device: UsbDevice, val uvc: Boolean, val id: CameraId, number: Int) {
    // Names it among the cameras plugged in now; what is saved of it is its whole [id]
    val key: String get() = id.key


    // A UVC camera that streams over a bulk endpoint (EyeTrackVR boards): read by [UvcBulkSource]
    val bulk: Boolean = uvc && UvcBulk.streamInterface(device) != null

    val label: String = (device.productName ?: "USB camera") +
        (if (number > 0) " $number" else "") + if (uvc) "" else " (serial)"
}

object CameraDevices {
    private fun hasInterface(device: UsbDevice, vararg classes: Int): Boolean =
        (0 until device.interfaceCount).any { device.getInterface(it).interfaceClass in classes }

    private fun isUvc(device: UsbDevice) = hasInterface(device, UsbConstants.USB_CLASS_VIDEO)

    private fun isSerial(device: UsbDevice) =
        UsbSerialProber.getDefaultProber().probeDevice(device) != null ||
            hasInterface(device, UsbConstants.USB_CLASS_COMM, UsbConstants.USB_CLASS_CDC_DATA)

    // Cameras plugged in now, in the order they were plugged in (USB addresses only go up).
    // [answered]: the cameras, by address, the user was already asked about USB access to
    fun list(context: Context, answered: Set<String> = emptySet()): List<CameraDevice> {
        val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        val found = manager.deviceList.values
            .filter { isUvc(it) || isSerial(it) }
            .sortedBy { it.deviceName }
        val models = found.map { "%04x:%04x:%s".format(it.vendorId, it.productId, it.productName ?: "") }
        // Android only tells an app a serial number once it has USB access to the device
        val serials = found.map { device ->
            when {
                manager.hasPermission(device) -> runCatching { device.serialNumber }.getOrNull() ?: ""
                device.deviceName in answered -> ""
                else -> null
            }
        }
        // Addresses start over when the headset restarts
        val boot = runCatching {
            android.provider.Settings.Global.getInt(context.contentResolver, android.provider.Settings.Global.BOOT_COUNT)
        }.getOrDefault(0)
        val ids = cameraIds(models, serials, found.map { "$boot:${it.deviceName}" })
        return found.mapIndexed { i, device ->
            CameraDevice(device, isUvc(device), ids[i], if (models.count { it == models[i] } > 1) ids[i].ordinal else 0)
        }
    }
}

// USB access, one request at a time
object UsbAccess {
    private class Request(val device: UsbDevice, val done: (Boolean) -> Unit)

    private val handler = Handler(Looper.getMainLooper())
    private val queue = ArrayDeque<Request>()
    private var asking: Request? = null
    private var receiver: BroadcastReceiver? = null

    // Told after every answer: with access, a device's serial number can be read
    var onAnswer: (() -> Unit)? = null

    // [done] hears whether this app may use [device], at once when it already may
    fun request(context: Context, device: UsbDevice, done: (Boolean) -> Unit) {
        queue.addLast(Request(device, done))
        next(context.applicationContext)
    }

    private fun next(context: Context) {
        if (asking != null) return
        val request = queue.removeFirstOrNull() ?: return
        val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        if (manager.hasPermission(request.device)) {
            request.done(true)
            next(context)
            return
        }
        asking = request
        val action = "${context.packageName}.USB_PERMISSION"
        val answer = object : BroadcastReceiver() {
            override fun onReceive(c: Context, intent: Intent) = finish(context, request)
        }
        receiver = answer
        registerReceiverCompat(context, answer, IntentFilter(action), exported = false)
        val pending = PendingIntent.getBroadcast(
            context, request.device.deviceId, Intent(action).setPackage(context.packageName),
            PendingIntent.FLAG_MUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        Log.i(TAG, "Asking for USB access to ${request.device.productName} (${request.device.deviceName})")
        try {
            manager.requestPermission(request.device, pending)
        } catch (e: Exception) {
            Log.w(TAG, "USB access could not be asked for", e)
            finish(context, request)
            return
        }
        // A dialog closed without an answer must not hold up the next camera for ever
        handler.postDelayed({ finish(context, request) }, TIMEOUT_MS)
    }

    private fun finish(context: Context, request: Request) {
        if (asking !== request) return
        asking = null
        handler.removeCallbacksAndMessages(null)
        receiver?.let { runCatching { context.unregisterReceiver(it) } }
        receiver = null
        val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        val granted = runCatching { manager.hasPermission(request.device) }.getOrDefault(false)
        Log.i(TAG, "USB access to ${request.device.deviceName}: ${if (granted) "granted" else "refused"}")
        request.done(granted)
        onAnswer?.invoke()
        next(context)
    }

    private const val TIMEOUT_MS = 60_000L
}

// A running camera. [start] and [stop] are called on the main thread
abstract class CameraSource(protected val onFrame: (Frame) -> Unit) {
    @Volatile var error: String? = null
        protected set

    // How far the camera has got, for the panel while no picture has arrived yet
    @Volatile var status: String? = null
        private set

    /** Access was granted: from here on, no pictures means the camera is stuck. */
    @Volatile var accessGranted = false
        protected set

    /** Reopens itself when it falls silent, so the service's watchdog leaves it alone. */
    open val selfHealing: Boolean get() = false

    protected fun step(text: String) {
        if (text == status) return
        status = text
        Log.i(TAG, "${javaClass.simpleName}: $text")
    }

    abstract fun start()
    abstract fun stop()
}

// A UVC camera through UVCAndroid: USB access -> select -> open -> NV21 frames
class UvcSource(private val context: Context, private val camera: CameraDevice, onFrame: (Frame) -> Unit) :
    CameraSource(onFrame) {
    private var helper: ICameraHelper? = null
    private var selected = false
    private var running = false
    // Sizes a frame may have, as width to height: the one asked for, then the camera's own
    @Volatile private var sizes: List<Pair<Int, Int>> = emptyList()

    override fun start() {
        running = true
        step("Asking for USB access…")
        UsbAccess.request(context, camera.device) { granted ->
            if (running) {
                accessGranted = granted
                if (granted) open() else error = "USB permission denied"
            }
        }
    }

    private fun open() {
        val h = CameraHelper()
        helper = h
        step("Looking for the camera…")
        h.setStateCallback(object : ICameraHelper.StateCallback {
            override fun onAttach(device: UsbDevice) {
                if (device.deviceName != camera.device.deviceName || selected) return
                selected = true
                step("Connecting…")
                h.selectDevice(device)
            }

            override fun onDeviceOpen(device: UsbDevice, isFirstOpen: Boolean) {
                step("Opening the camera…")
                // Two cameras share one USB link: do not let the first reserve all of it
                h.openCamera(UVCParam().apply { quirks = UVCCamera.UVC_QUIRK_FIX_BANDWIDTH })
            }

            override fun onError(device: UsbDevice, e: com.herohan.uvcapp.CameraException) {
                Log.w(TAG, "UVC camera error", e)
                error = "Camera error: ${e.message ?: e.toString()}"
            }

            override fun onCameraOpen(device: UsbDevice) {
                error = null
                val candidates = ArrayList<Pair<Int, Int>>()
                try {
                    // The fastest mode of a small picture: eye cameras are about 240x240
                    val best = h.supportedSizeList
                        ?.filter { it.width in 160..800 }
                        ?.maxWithOrNull(
                            compareBy<Size>({ it.fpsList?.maxOrNull() ?: it.fps }, { -it.width * it.height })
                        )
                    if (best != null) {
                        best.fpsList?.maxOrNull()?.let { best.fps = it }
                        h.previewSize = best
                        candidates += best.width to best.height
                    }
                } catch (e: Exception) {
                    Log.w(TAG, "Could not choose a camera mode", e)
                }
                h.previewSize?.let { candidates += it.width to it.height }
                sizes = candidates.distinct()
                step("Open (${sizes.joinToString(" or ") { "${it.first}x${it.second}" }}), waiting for pictures…")
                h.setFrameCallback({ buffer ->
                    val bytes = ByteArray(buffer.remaining())
                    buffer.get(bytes)
                    val size = sizes.firstOrNull { it.first * it.second * 3 / 2 == bytes.size }
                    if (size != null) {
                        onFrame(Frame(bytes, size.first, size.second, System.nanoTime(), true, null))
                    } else if (error == null) {
                        // A mode the camera chose itself: say so instead of showing nothing
                        error = "Pictures of an unexpected size (${bytes.size} bytes)"
                        Log.w(TAG, "UVC frame of ${bytes.size} bytes, expected one of $sizes")
                    }
                }, UVCCamera.PIXEL_FORMAT_NV21)
                h.startPreview()
            }

            override fun onCameraClose(device: UsbDevice) {
                if (device.deviceName == camera.device.deviceName) step("The camera closed")
            }

            override fun onDeviceClose(device: UsbDevice) {}
            override fun onDetach(device: UsbDevice) {}
            override fun onCancel(device: UsbDevice) {
                if (device.deviceName == camera.device.deviceName) error = "USB permission denied"
            }
        })
    }

    override fun stop() {
        running = false
        helper?.release()
        helper = null
    }
}

// An EyeTrackVR board on USB serial
class SerialSource(private val context: Context, private val camera: CameraDevice, onFrame: (Frame) -> Unit) :
    CameraSource(onFrame) {
    @Volatile private var running = false
    private var thread: Thread? = null

    override fun start() {
        running = true
        step("Asking for USB access…")
        UsbAccess.request(context, camera.device) { granted ->
            if (running) {
                accessGranted = granted
                if (granted) {
                    open(context.getSystemService(Context.USB_SERVICE) as UsbManager)
                } else {
                    error = "USB permission denied"
                }
            }
        }
    }

    private fun open(manager: UsbManager) {
        thread = Thread({ read(manager) }, "EtvrSerial").apply { start() }
    }

    private fun read(manager: UsbManager) {
        var opened: UsbSerialPort? = null
        try {
            val driver = UsbSerialProber.getDefaultProber().probeDevice(camera.device) ?: CdcAcmSerialDriver(camera.device)
            val connection = manager.openDevice(camera.device) ?: throw IllegalStateException("Cannot open the USB device")
            val port = driver.ports[0]
            opened = port
            step("Opening the serial port…")
            port.open(connection)
            port.setParameters(3_000_000, 8, UsbSerialPort.STOPBITS_1, UsbSerialPort.PARITY_NONE)
            runCatching { port.setDTR(true) }
            error = null
            step("Open, waiting for pictures…")
            val chunk = ByteArray(16384)
            val stream = JpegStream()
            var received = 0L
            var pictures = false
            while (running) {
                val read = port.read(chunk, 200)
                if (read <= 0) continue
                if (!pictures) {
                    received += read
                    step("Receiving data, no picture in it yet (${received / 1024} KB)")
                }
                val frame = stream.add(chunk, 0, read)?.let { Frame(it, System.nanoTime()) } ?: continue
                pictures = true
                onFrame(frame)
            }
        } catch (e: Exception) {
            if (running) {
                Log.w(TAG, "Serial camera stopped", e)
                error = e.message ?: "Serial camera error"
            }
        } finally {
            runCatching { opened?.close() }
        }
    }

    override fun stop() {
        running = false
        thread = null
    }
}

// Finds the JPEGs in a stream of bytes by their start and end markers (camera.py's serial capture)
class JpegStream {
    private val buffer = ByteArray(MAX_BUFFER)
    private var length = 0

    // Takes [count] more bytes
    fun add(data: ByteArray, offset: Int, count: Int): ByteArray? {
        if (count > buffer.size) return null
        if (length + count > buffer.size) length = 0 // no frame end in sight: resync
        System.arraycopy(data, offset, buffer, length, count)
        length += count
        var newest: ByteArray? = null
        while (true) {
            val start = find(0, SOI)
            if (start < 0) {
                // Keep the tail: a start marker may be split across two reads
                val keep = minOf(length, SOI.size - 1)
                System.arraycopy(buffer, length - keep, buffer, 0, keep)
                length = keep
                break
            }
            val end = find(start + 3, EOI)
            if (end < 0) {
                if (start > 0) {
                    System.arraycopy(buffer, start, buffer, 0, length - start)
                    length -= start
                }
                break
            }
            newest = buffer.copyOfRange(start, end + 2)
            System.arraycopy(buffer, end + 2, buffer, 0, length - end - 2)
            length -= end + 2
        }
        return newest
    }

    private fun find(from: Int, pattern: ByteArray): Int {
        var i = from
        val last = length - pattern.size
        outer@ while (i <= last) {
            for (j in pattern.indices) {
                if (buffer[i + j] != pattern[j]) {
                    i++
                    continue@outer
                }
            }
            return i
        }
        return -1
    }

    private companion object {
        const val MAX_BUFFER = 256 * 1024
        val SOI = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte())
        val EOI = byteArrayOf(0xFF.toByte(), 0xD9.toByte())
    }
}

// Tells the app when a USB device comes or goes
class UsbWatcher(private val context: Context, private val onChange: () -> Unit) {
    private val handler = Handler(Looper.getMainLooper())
    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(c: Context, intent: Intent) {
            // Let the device finish enumerating before it is listed
            handler.removeCallbacksAndMessages(null)
            handler.postDelayed(onChange, 700)
        }
    }

    fun start() {
        val filter = IntentFilter(UsbManager.ACTION_USB_DEVICE_ATTACHED)
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        registerReceiverCompat(context, receiver, filter, exported = true)
    }

    fun stop() {
        handler.removeCallbacksAndMessages(null)
        runCatching { context.unregisterReceiver(receiver) }
    }
}
