package org.eyetrackvr.quest

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.wifi.WifiManager
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.util.Log
import com.serenegiant.utils.UVCUtils

private const val TAG = "EtvrService"

/**
 * Owns the cameras, the tracker and the network for as long as tracking should
 * run, including while a VR app is in front. The activity is only its remote
 * control, reaching it through [instance] (same process).
 */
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

    /** USB cameras plugged in now. */
    @Volatile var cameras: List<CameraDevice> = emptyList()
        private set
    /** The Smart Calib run in the headset now, or the last one. */
    @Volatile var smartCal: SmartCalRun? = null
        private set
    /** False from the start of a run until the panel has shown its result. */
    @Volatile var calibrationShown = true
    @Volatile var trackerError: String? = null
        private set

    private val stream = StreamServer(hub)
    val mjpeg = MjpegServer(faceHub)
    private val main = Handler(Looper.getMainLooper())
    // Left, right, face.
    private val sources = arrayOfNulls<CameraSource>(3)
    private val sourceIds = arrayOf("", "", "")
    private lateinit var usbWatcher: UsbWatcher
    private var wifiLock: WifiManager.WifiLock? = null
    private var multicastLock: WifiManager.MulticastLock? = null
    private var wakeLock: PowerManager.WakeLock? = null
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
        // Without this Android drops the broadcast probes PCs send.
        multicastLock = wifi.createMulticastLock("etvr:probe").apply { acquire() }
        wakeLock = (getSystemService(Context.POWER_SERVICE) as PowerManager)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "etvr:tracking").apply { acquire() }

        usbWatcher = UsbWatcher(this) { refresh() }
        usbWatcher.start()
        link.start()
        instance = this
        refresh()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int = START_STICKY

    override fun onDestroy() {
        instance = null
        pipelineId++
        stopCalibration()
        usbWatcher.stop()
        main.removeCallbacksAndMessages(null)
        for (slot in 0..FACE) stopSource(slot)
        stream.stop()
        mjpeg.stop()
        link.stop()
        runCatching { wifiLock?.release() }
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

    /** Bring cameras, streaming and tracking in line with the settings. Main thread only. */
    fun refresh() {
        val found = CameraDevices.list(this)
        cameras = found
        // A side without a camera takes the first one the other side is not using,
        // unless the user left that eye without one (single-eye tracking). The face camera is never taken.
        val face = settings.cameraKey(FACE)
        for (side in 0..1) {
            val key = settings.cameraKey(side)
            if (key == CAMERA_NONE || found.any { it.key == key }) continue
            val other = settings.cameraKey(1 - side)
            found.firstOrNull { it.key != other && it.key != face }?.let { settings.setCameraKey(side, it.key) }
        }
        // The face first: a camera an eye just took from it is closed before the eye opens it.
        for (slot in intArrayOf(FACE, LEFT, RIGHT)) {
            val key = settings.cameraKey(slot)
            // A camera has one user: an eye wins over the face.
            val taken = slot == FACE && (key == settings.cameraKey(LEFT) || key == settings.cameraKey(RIGHT))
            val camera = if (taken) null else found.firstOrNull { it.key == key }
            val id = if (camera == null) "" else "${camera.key}|${camera.device.deviceName}"
            if (id == sourceIds[slot]) continue
            stopSource(slot)
            sourceIds[slot] = id
            if (camera == null) continue
            startSource(slot, camera)
        }
        // The face stream does not depend on where the eyes are tracked.
        if (sources[FACE] != null) {
            runCatching { mjpeg.start() }.onFailure { Log.w(TAG, "Cannot serve the face camera", it) }
        } else {
            mjpeg.stop()
        }

        val mode = settings.mode
        if (mode == Mode.STREAM) {
            runCatching { stream.start() }.onFailure { Log.w(TAG, "Cannot serve the camera stream", it) }
        } else {
            stream.stop()
        }
        val config = if (Mode.tracks(mode)) mode else ""
        if (config != pipelineConfig) {
            pipelineConfig = config
            val id = ++pipelineId
            stopCalibration()
            if (config.isNotEmpty()) Thread({ track(id, mode) }, "EtvrTracker").start()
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

    /**
     * The user's choice of camera for an eye ([CAMERA_NONE] for none). A camera
     * the other eye was using changes places with this eye's.
     */
    fun selectCamera(slot: Int, key: String) {
        val previous = settings.cameraKey(slot)
        if (key == previous) return
        if (slot != FACE && key != CAMERA_NONE && settings.cameraKey(1 - slot) == key) {
            swapCameras()
            return
        }
        // An eye takes its camera from the face (the face is only offered free ones).
        if (slot != FACE && key == settings.cameraKey(FACE)) settings.setCameraKey(FACE, CAMERA_NONE)
        settings.setCameraKey(slot, key)
        refresh()
    }

    fun restartCameras() {
        for (slot in 0..FACE) stopSource(slot)
        refresh()
    }

    fun swapCameras() {
        val left = settings.cameraKey(LEFT)
        val leftRotation = settings.rotation(LEFT)
        settings.setCameraKey(LEFT, settings.cameraKey(RIGHT))
        settings.setRotation(LEFT, settings.rotation(RIGHT))
        settings.setCameraKey(RIGHT, left)
        settings.setRotation(RIGHT, leftRotation)
        refresh()
    }

    /**
     * Starts listening for the calibration scene; the caller then opens
     * [CalibrationActivity]. False when a run is still going or the scene's
     * port is taken.
     */
    fun startCalibration(): Boolean {
        if (smartCal?.finished == false) return false
        // The scene's log of an earlier run must not be read as this one's gaze range.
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

    /** The scene closed (or tracking changed): a run still waiting on it ends as stopped. */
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
        // "pc": the pass goes to the PC as it is. "standalone": finished here.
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
                // A run records the passes as the model gave them and fits on those; otherwise the
                // gaze refinement of the last run corrects the pass before anything reads it.
                if (calibrating) run!!.passes.add(pass) else calibration.refine(pass)
                post.process(pass, time, raw)
                if (run != null && calibrating) {
                    // Smart Calib captures the gaze before any filter (_next_apply's trace).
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
