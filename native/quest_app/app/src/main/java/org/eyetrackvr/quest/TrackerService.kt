package org.eyetrackvr.quest

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiManager
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.util.Log
import com.serenegiant.utils.UVCUtils

private const val TAG = "EtvrService"

// Owns the cameras, the tracker and the network for as long as tracking should run, including while a VR app is in front
class TrackerService : Service() {
    lateinit var settings: Settings
        private set
    lateinit var calibration: Calibration
        private set
    lateinit var link: PcLink
        private set
    val hub = FrameHub()
    /** The face camera, as side 0 of a hub of its own. */
    val faceHub = FrameHub()

    // USB cameras plugged in now
    @Volatile var cameras: List<CameraDevice> = emptyList()
        private set
    // The Smart Calib run in the headset now, or the last one
    @Volatile var smartCal: SmartCalRun? = null
        private set
    // False from the start of a run until the panel has shown its result
    @Volatile var calibrationShown = true
    @Volatile var trackerError: String? = null
        private set

    private val stream = StreamServer(hub)
    val mjpeg = MjpegServer(faceHub)
    private val main = Handler(Looper.getMainLooper())
    // Left, right, face: the camera each has now, its source, and the USB address the source was opened at
    private val bound = arrayOfNulls<CameraDevice>(3)
    private val sources = arrayOfNulls<CameraSource>(3)
    private val sourceIds = arrayOf("", "", "")
    // Cameras, by USB address, asked for USB access to read their serial number: still asking, and answered
    private val asking = HashSet<String>()
    private val answered = HashSet<String>()
    private lateinit var usbWatcher: UsbWatcher
    private var wifiLock: WifiManager.WifiLock? = null
    private var wifiAwakeLock: WifiManager.WifiLock? = null
    private val mdns = MdnsResponder()
    private var networkCallback: ConnectivityManager.NetworkCallback? = null
    // The camera watchdog: when each slot's source started, and how long it may stay silent.
    private val startedNs = LongArray(3)
    private val quietLimitMs = LongArray(3) { QUIET_MS }
    private var multicastLock: WifiManager.MulticastLock? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private val refreshLater = Runnable { if (instance === this) refresh() }
    @Volatile private var pipelineId = 0
    private var pipelineConfig = ""

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        settings = Settings(this)
        calibration = Calibration(settings.prefs)
        link = PcLink(
            mode = { settings.mode },
            eyes = { (0..1).filter { hub.fps(it) > 0f }.map { SIDE_NAMES[it] } },
            trustedPc = { settings.pcName },
        )
        runCatching { UVCUtils.init(application) }
        startForeground(1, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)

        val wifi = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        wifiLock = wifi.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "etvr:wifi").apply { acquire() }
        // Low latency only holds while the display is on: this one keeps Wi-Fi up with the headset off.
        @Suppress("DEPRECATION")
        wifiAwakeLock = runCatching {
            wifi.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "etvr:wifi-awake").apply { acquire() }
        }.getOrNull()
        // Without this Android drops the broadcast probes PCs send
        multicastLock = wifi.createMulticastLock("etvr:probe").apply { acquire() }
        wakeLock = (getSystemService(Context.POWER_SERVICE) as PowerManager)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "etvr:tracking").apply { acquire() }

        usbWatcher = UsbWatcher(this) { refresh() }
        usbWatcher.start()
        UsbAccess.onAnswer = { refreshSoon() }
        link.start()
        mdns.start()
        watchNetwork()
        instance = this
        refresh()
        main.postDelayed(watchdog, WATCH_MS)
    }

    /** Back on Wi-Fi (headset put back on, a new address): announce the name and check the servers. */
    private fun watchNetwork() {
        val connectivity = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        val changed = Runnable {
            mdns.restart()
            syncServers()
        }
        val callback = object : ConnectivityManager.NetworkCallback() {
            private fun later() {
                main.removeCallbacks(changed)
                main.postDelayed(changed, 500)
            }

            override fun onAvailable(network: Network) = later()
            override fun onLinkPropertiesChanged(network: Network, properties: LinkProperties) = later()
            override fun onLost(network: Network) = later()
        }
        val request = NetworkRequest.Builder().addTransportType(NetworkCapabilities.TRANSPORT_WIFI).build()
        runCatching { connectivity.registerNetworkCallback(request, callback) }
            .onSuccess { networkCallback = callback }
            .onFailure { Log.w(TAG, "Cannot watch the network", it) }
    }

    private val watchdog = object : Runnable {
        override fun run() {
            syncServers()
            watchCameras()
            main.postDelayed(this, WATCH_MS)
        }
    }

    /**
     * Restarts a camera that has gone silent (the headset slept, the camera
     * stalled), waiting longer after each try. Not one still waiting for USB
     * access, nor one that reopens itself.
     */
    private fun watchCameras() {
        var restarted = false
        val now = System.nanoTime()
        for (slot in 0..FACE) {
            val source = sources[slot] ?: continue
            if (source.selfHealing || !source.accessGranted) continue
            val frame = if (slot == FACE) faceHub.latest(0) else hub.latest(slot)
            val quietMs = (now - maxOf(startedNs[slot], frame?.timeNs ?: Long.MIN_VALUE)) / 1_000_000
            if (frame != null && quietMs < 1000) {
                quietLimitMs[slot] = QUIET_MS
                continue
            }
            if (quietMs < quietLimitMs[slot]) continue
            Log.i(TAG, "Camera ${SLOT_LABELS[slot]} silent for $quietMs ms: restarting it")
            quietLimitMs[slot] = minOf(quietLimitMs[slot] * 2, MAX_QUIET_MS)
            stopSource(slot)
            restarted = true
        }
        if (restarted) refresh()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int = START_STICKY

    override fun onDestroy() {
        instance = null
        pipelineId++
        stopCalibration()
        usbWatcher.stop()
        UsbAccess.onAnswer = null
        main.removeCallbacksAndMessages(null)
        for (slot in 0..FACE) stopSource(slot)
        stream.stop()
        mjpeg.stop()
        mdns.stop()
        networkCallback?.let {
            runCatching { (getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager).unregisterNetworkCallback(it) }
        }
        link.stop()
        runCatching { wifiLock?.release() }
        runCatching { wifiAwakeLock?.release() }
        runCatching { multicastLock?.release() }
        runCatching { wakeLock?.release() }
        super.onDestroy()
    }

    private fun notification(): Notification {
        val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL, getString(R.string.app_name), NotificationManager.IMPORTANCE_LOW)
        )
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE
        )
        return Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_launcher)
            .setContentTitle(getString(R.string.app_name))
            .setContentText(getString(R.string.notification_running))
            .setContentIntent(open)
            .setOngoing(true)
            .build()
    }

    // Bring cameras, streaming and tracking in line with the settings
    fun refresh() {
        val found = CameraDevices.list(this, answered)
        cameras = found
        answered.retainAll(found.map { it.device.deviceName }.toSet())
        val binding = bindCameras((0..FACE).map { settings.camera(it) }, found.map { it.id })
        for (slot in 0..FACE) {
            val camera = found.getOrNull(binding.cameras[slot])
            bound[slot] = camera
            if (camera != null) remember(slot, camera)
        }
        for (camera in binding.unread) readSerial(found[camera])
        val ids = bound.map { it?.device?.deviceName ?: "" }
        val changed = (0..FACE).filter { ids[it] != sourceIds[it] }
        // A camera that changes hands is closed before its new user opens it
        for (slot in changed) stopSource(slot)
        for (slot in changed) {
            val camera = bound[slot] ?: continue
            sourceIds[slot] = ids[slot]
            startSource(slot, camera)
        }
        syncServers()

        val mode = settings.mode
        val config = if (Mode.tracks(mode)) mode else ""
        if (config != pipelineConfig) {
            pipelineConfig = config
            val id = ++pipelineId
            stopCalibration()
            if (config.isNotEmpty()) Thread({ track(id, mode) }, "EtvrTracker").start()
        }
    }

    // What is saved of a slot's camera follows the camera: its address is new every time it is plugged in,
    // its serial number is only known once USB access was given. Its place among identical ones stays as chosen
    private fun remember(slot: Int, camera: CameraDevice) {
        val saved = settings.camera(slot)
        val key = saved.key.ifEmpty { camera.key }
        val serial = camera.id.serial.orEmpty().ifEmpty { saved.serial }
        if (key == saved.key && serial == saved.serial && camera.id.port == saved.port) return
        settings.setCamera(slot, SavedCamera(key, serial, camera.id.port))
    }

    // Asks for USB access to a camera no slot can be given before its serial number is known
    private fun readSerial(camera: CameraDevice) {
        val address = camera.device.deviceName
        if (!asking.add(address)) return
        UsbAccess.request(this, camera.device) {
            asking.remove(address)
            // Asked once: without access its serial number counts as none
            answered.add(address)
            refreshSoon()
        }
    }

    // After an answer about USB access: a serial number that can now be read is saved with its
    // slot, and keeps left left and right right the next time the cameras are plugged in
    private fun refreshSoon() {
        main.removeCallbacks(refreshLater)
        main.post(refreshLater)
    }

    /** Starts (or restarts, after a failed socket) the servers the settings call for. */
    private fun syncServers() {
        if (settings.mode == Mode.STREAM) {
            runCatching { stream.start() }.onFailure { Log.w(TAG, "Cannot serve the camera stream", it) }
        } else {
            stream.stop()
        }
        // The face stream does not depend on where the eyes are tracked.
        if (sources[FACE] != null) {
            runCatching { mjpeg.start() }.onFailure { Log.w(TAG, "Cannot serve the face camera", it) }
        } else {
            mjpeg.stop()
        }
    }

    private fun startSource(slot: Int, camera: CameraDevice) {
        val onFrame = { frame: Frame -> if (slot == FACE) faceHub.put(0, frame) else hub.put(slot, frame) }
        val source = when {
            camera.bulk -> UvcBulkSource(this, camera, onFrame)
            camera.uvc -> UvcSource(this, camera, onFrame)
            else -> SerialSource(this, camera, onFrame)
        }
        sources[slot] = source
        startedNs[slot] = System.nanoTime()
        try {
            source.start()
        } catch (e: Exception) {
            Log.w(TAG, "Camera failed to start", e)
        }
    }

    private fun stopSource(slot: Int) {
        runCatching { sources[slot]?.stop() }
        sources[slot] = null
        sourceIds[slot] = ""
        if (slot == FACE) faceHub.clear(0) else hub.clear(slot)
    }

    fun cameraError(slot: Int): String? = sources[slot]?.error

    fun cameraStatus(slot: Int): String? = sources[slot]?.status

    // The camera an eye or the face has now
    fun camera(slot: Int): CameraDevice? = bound[slot]

    // The user's choice of camera for an eye or the face: a plugged-in camera's key, or [CAMERA_NONE]
    fun selectCamera(slot: Int, key: String) {
        if (key == CAMERA_NONE) {
            if (settings.camera(slot).key == CAMERA_NONE) return
            settings.setCamera(slot, SavedCamera(CAMERA_NONE))
            refresh()
            return
        }
        val camera = cameras.firstOrNull { it.key == key } ?: return
        val holder = (0..FACE).firstOrNull { bound[it]?.id?.port == camera.id.port }
        if (holder == slot) return
        if (holder != null && holder != FACE && slot != FACE) {
            swapCameras()
            return
        }
        // A camera has one user: an eye takes it from the face, the face from an eye
        if (holder != null) settings.setCamera(holder, SavedCamera(CAMERA_NONE))
        settings.setCamera(slot, SavedCamera(camera.key, camera.id.serial.orEmpty(), camera.id.port))
        refresh()
    }

    fun restartCameras() {
        for (slot in 0..FACE) stopSource(slot)
        // Access that was refused may have been given since
        answered.clear()
        refresh()
    }

    fun swapCameras() {
        val left = settings.camera(LEFT)
        val leftRotation = settings.rotation(LEFT)
        settings.setCamera(LEFT, settings.camera(RIGHT))
        settings.setRotation(LEFT, settings.rotation(RIGHT))
        settings.setCamera(RIGHT, left)
        settings.setRotation(RIGHT, leftRotation)
        refresh()
    }

    // Starts listening for the calibration scene; the caller then opens [CalibrationActivity]
    fun startCalibration(): Boolean {
        if (smartCal?.finished == false) return false
        // The scene's log of an earlier run must not be read as this one's gaze range
        java.io.File(filesDir, OverlayClient.LOG_NAME).delete()
        val run = SmartCalRun(this, calibration) { getString(it) }
        try {
            run.start()
        } catch (e: Exception) {
            Log.w(TAG, "Smart Calib could not start", e)
            return false
        }
        calibrationShown = false
        smartCal = run
        return true
    }

    // The scene closed (or tracking changed): a run still waiting on it ends as stopped
    fun stopCalibration() {
        smartCal?.stop()
    }

    private fun track(id: Int, mode: String) {
        val model = try {
            trackerError = null
            NextModel(this)
        } catch (e: Throwable) {
            Log.e(TAG, "The model failed to load", e)
            trackerError = e.message ?: e.toString()
            return
        }
        // "pc": the pass goes to the PC as it is. "standalone": finished here
        val standalone = mode == Mode.STANDALONE
        val post = if (standalone) NextPost() else null
        val vrchat = if (standalone) VrchatSender() else null
        val frames = arrayOfNulls<Frame>(2)
        val rotations = IntArray(2)
        val pass = NextPass()
        val raw = Array(2) { RawEye() }
        val out = Array(2) { EyeOut() }
        var total = 0L
        try {
            while (pipelineId == id) {
                val now = hub.awaitAny(total, 100)
                if (now == total) continue
                total = now
                for (side in 0..1) {
                    frames[side] = hub.latest(side)
                    rotations[side] = settings.rotation(side)
                }
                val time = System.nanoTime()
                if (!model.run(frames, rotations, time, pass)) continue
                if (post == null || vrchat == null) {
                    link.sendPass(pass, time)
                    continue
                }
                val run = smartCal
                val calibrating = run != null && !run.finished
                // A run records the passes as the model gave them and fits on those
                if (calibrating) run!!.passes.add(pass) else calibration.refine(pass)
                post.process(pass, time, raw)
                if (run != null && calibrating) {
                    // Smart Calib captures the gaze before any filter (_next_apply's trace)
                    for (side in 0..1) {
                        if (!pass.valid[side]) continue
                        val eye = raw[side]
                        run.trace.add(
                            side, eye.rawGazeX.toDouble(), eye.rawGazeY.toDouble(),
                            Calibration.openness(eye), eye.brow.toDouble(),
                        )
                    }
                }
                for (side in 0..1) calibration.apply(side, raw[side], out[side])
                vrchat.send(out[LEFT], out[RIGHT])
            }
        } catch (e: Throwable) {
            Log.e(TAG, "Tracking stopped", e)
            trackerError = e.message ?: e.toString()
        } finally {
            runCatching { model.close() }
            vrchat?.close()
        }
    }

    companion object {
        private const val CHANNEL = "tracking"
        private const val WATCH_MS = 2000L
        private const val QUIET_MS = 5000L // first restart after this long without a picture
        private const val MAX_QUIET_MS = 30_000L
        private val SLOT_LABELS = arrayOf("left", "right", "face")

        @Volatile var instance: TrackerService? = null
            private set

        fun start(context: Context) {
            context.startForegroundService(Intent(context, TrackerService::class.java))
        }

        fun stop(context: Context) {
            context.stopService(Intent(context, TrackerService::class.java))
        }
    }
}
