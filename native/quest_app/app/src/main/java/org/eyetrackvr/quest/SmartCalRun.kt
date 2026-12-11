package org.eyetrackvr.quest

import android.content.Context
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

private const val TAG = "EtvrSmartCal"

class OverlayStopped : Exception()

/**
 * The app's end of the calibration overlay's UDP protocol
 * (utils/overlay_launch.py OverlaySession; the table is in the overlay's
 * modes.cpp): signals in on 2112, commands out to 2113, loopback only.
 */
class OverlayClient : AutoCloseable {
    private val signals = DatagramSocket(null).apply {
        reuseAddress = true
        soTimeout = POLL_MS
        bind(InetSocketAddress(InetAddress.getLoopbackAddress(), SIGNAL_PORT))
    }
    private val commands = DatagramSocket()
    private val target = InetSocketAddress(InetAddress.getLoopbackAddress(), CMD_PORT)
    private var deadline = System.nanoTime() + TIMEOUT_NS

    /** Read signals until [signal] arrives. */
    fun waitFor(signal: Int, keepGoing: () -> Boolean) {
        val buffer = ByteArray(16)
        while (true) {
            if (!keepGoing()) throw OverlayStopped()
            if (System.nanoTime() > deadline) throw java.util.concurrent.TimeoutException("the overlay sent nothing")
            val packet = DatagramPacket(buffer, buffer.size)
            try {
                signals.receive(packet)
            } catch (e: SocketTimeoutException) {
                continue
            }
            deadline = System.nanoTime() + TIMEOUT_NS
            if (packet.length >= 4 && ByteBuffer.wrap(buffer, 0, 4).int == signal) return
        }
    }

    fun pause(seconds: Double, keepGoing: () -> Boolean) {
        val end = System.nanoTime() + (seconds * 1e9).toLong()
        while (System.nanoTime() < end) {
            if (!keepGoing()) throw OverlayStopped()
            Thread.sleep(minOf(50L, maxOf(1L, (end - System.nanoTime()) / 1_000_000)))
        }
    }

    fun send(code: Int, vararg values: Float) {
        val buffer = ByteBuffer.allocate(4 + 4 * values.size).putInt(code)
        for (v in values) buffer.putFloat(v)
        write(buffer.array())
    }

    fun sendText(code: Int, text: String) {
        val bytes = text.toByteArray(Charsets.UTF_8)
        write(ByteBuffer.allocate(4 + bytes.size).putInt(code).put(bytes).array())
    }

    private fun write(payload: ByteArray) {
        runCatching { commands.send(DatagramPacket(payload, payload.size, target)) }
    }

    override fun close() {
        signals.close()
        commands.close()
    }

    companion object {
        const val SIGNAL_PORT = 2112
        const val CMD_PORT = 2113
        const val SIG_PASS_RUNNING = 10
        const val SIG_PASS_ENDED = 19
        const val SIG_DOT_HELD = 20
        const val SIG_READY = 255
        const val CMD_TEXT = 50
        const val CMD_HIDE_TEXT = 98
        const val CMD_START_PASS = 110
        const val CMD_DOT = 111
        const val CMD_END_PASS = 119
        const val CMD_QUIT = 200
        const val LOG_NAME = "eyetrackvr_overlay.log"
        private const val POLL_MS = 100
        private const val TIMEOUT_NS = 120_000_000_000L
    }
}

/**
 * One Smart Calib run on the headset: next_smartcal.py's next_smartcal_overlay.
 * Shows the dots in the calibration scene, captures each once the gaze rests
 * on it, fits, saves what is better than before, shows the result, refits the
 * gaze refinement on the same passes and records the run.
 */
class SmartCalRun(
    private val context: Context,
    private val calibration: Calibration,
    private val text: (Int) -> String,
) {
    val trace = GazeTrace()
    /** The model's passes while the dots show, for the gaze refinement. */
    val passes = PassRecorder { trace.now() }
    @Volatile var finished = false
        private set
    @Volatile var report: String = ""
        private set
    @Volatile private var stopped = false

    private val events = ArrayList<Triple<Double, String, Any?>>()
    private val samples = Array(2) { HashMap<Int, List<DoubleArray>>() }
    private val dotPasses = HashMap<Int, List<GazeRefine.Record>>()
    private var refinement: List<GazeRefine.Report> = emptyList()
    private val keepGoing = { !stopped }

    /** Listens for the scene before it is launched, so its "ready" is never missed. Throws when it cannot. */
    fun start() {
        val overlay = OverlayClient()
        Thread({ run(overlay) }, "EtvrSmartCal").start()
    }

    fun stop() {
        stopped = true
    }

    private fun run(client: OverlayClient) {
        val started = trace.now()
        val results = arrayOfNulls<SmartCal.Result>(2)
        var range: DoubleArray? = null
        var done = false
        try {
            client.use { overlay ->
                try {
                    showDots(overlay)
                    range = SmartCal.parseOverlayGazeRange(overlayLog())
                    if (range == null) {
                        Log.w(TAG, "The overlay did not report where it drew the dots. Not fitting.")
                    } else {
                        fit(range!!, results)
                        done = true
                        report = headsetReport(results)
                        overlay.sendText(OverlayClient.CMD_TEXT, report)
                        // Fitted while the result shows, so nobody waits on it.
                        val began = System.nanoTime()
                        fitRefinement(range!!)
                        overlay.pause(maxOf(MIN_SUMMARY_S, SUMMARY_S - (System.nanoTime() - began) / 1e9), keepGoing)
                    }
                } catch (e: OverlayStopped) {
                    Log.i(TAG, "Smart Calib stopped.")
                }
                // The scene closes itself and brings the panel back (CalibrationActivity).
                overlay.send(OverlayClient.CMD_QUIT)
            }
        } catch (e: Exception) {
            Log.w(TAG, "Smart Calib could not run", e)
        } finally {
            val traces = trace.close()
            passes.close()
            if (!done) report = text(R.string.smartcal_stopped)
            runCatching { saveRecording(traces, range, results, started) }
                .onFailure { Log.w(TAG, "Could not record the run", it) }
            finished = true
        }
    }

    private fun overlayLog(): String = runCatching { File(context.filesDir, OverlayClient.LOG_NAME).readText() }.getOrDefault("")

    private fun event(time: Double, kind: String, dot: Any?) {
        events.add(Triple(time, kind, dot))
    }

    /** _show_dots, start_when_ready and show_dot_and_capture. */
    private fun showDots(overlay: OverlayClient) {
        overlay.waitFor(OverlayClient.SIG_READY, keepGoing)
        // Text sent before the pass starts replaces the overlay's own.
        overlay.sendText(OverlayClient.CMD_TEXT, text(R.string.smartcal_follow))
        overlay.send(OverlayClient.CMD_START_PASS)
        overlay.waitFor(OverlayClient.SIG_PASS_RUNNING, keepGoing)
        overlay.send(OverlayClient.CMD_DOT, 0f, 0f)
        overlay.waitFor(OverlayClient.SIG_DOT_HELD, keepGoing)
        val rested = trace.waitUntilResting(READY_TIMEOUT_S, READY_REST_S, keepGoing)
        if (stopped) throw OverlayStopped()
        overlay.send(OverlayClient.CMD_HIDE_TEXT)
        event(trace.now(), "ready", rested)
        overlay.pause(REACTION_S, keepGoing)
        passes.take(null) // the wait for the scene and the first rest

        for ((dot, position) in SmartCal.DOTS.withIndex()) {
            // The ready dot is the centre: a layout that starts there captures it.
            val alreadyUp = dot == 0 && position[0] == 0.0 && position[1] == 0.0
            if (!alreadyUp) {
                overlay.send(OverlayClient.CMD_DOT, position[0].toFloat(), position[1].toFloat())
                event(trace.now(), "show", dot)
                overlay.waitFor(OverlayClient.SIG_DOT_HELD, keepGoing)
            }
            event(trace.now(), "held", dot)
            val steady = trace.waitUntilResting(DOT_REST_TIMEOUT_S, keepGoing = keepGoing)
            if (stopped) throw OverlayStopped()
            val window: DoubleArray?
            if (steady) {
                val start = trace.now()
                overlay.pause(SmartCal.CAPTURE_WINDOW_S, keepGoing)
                window = doubleArrayOf(start, trace.now())
            } else {
                // Captured from the steadiest stretch of the wait instead, unless even that moved.
                event(trace.now(), "unrested", dot)
                window = trace.steadiestStretch()
            }
            if (window != null) {
                event(window[0], "capture", dot)
                event(window[1], "captured", dot)
            }
            for (side in 0..1) {
                samples[side][dot] =
                    if (window == null) emptyList() else trace.frames(side, window[0], window[1]).map { it.copyOfRange(1, 5) }
            }
            dotPasses[dot] = GazeRefine.thin(passes.take(window))
        }
        overlay.send(OverlayClient.CMD_END_PASS)
        overlay.waitFor(OverlayClient.SIG_PASS_ENDED, keepGoing)
        event(trace.now(), "end", null)
        passes.close()
    }

    private fun unrestedDots(): List<Int> =
        events.filter { it.second == "unrested" }.map { it.third as Int }.distinct().sorted()

    /** _fit_next_smartcal: each tracked eye's gaze fit, then its lid and brow anchors. */
    private fun fit(range: DoubleArray, results: Array<SmartCal.Result?>) {
        val unrested = unrestedDots()
        for (side in 0..1) {
            if (samples[side].values.all { it.isEmpty() }) continue // no camera on this eye
            val (result, fit) = SmartCal.fitEye(samples[side], unrested, calibration.fit(side), range, calibration.limits)
            results[side] = result
            // The anchors need far less data: a rejected gaze fit must not cost them.
            val (lid, brow) = SmartCal.fitNeutrals(samples[side])
            calibration.save(side, fit, lid, brow)
            Log.i(
                TAG,
                "Eye ${SIDE_NAMES[side]}: ${result.outcome} ${result.reason ?: ""} " +
                    "dots ${result.dotsUsed}/${result.dotsTotal} held-out ${result.heldoutMean} " +
                    "w=${fit?.w?.toList()} b=${fit?.b?.toList()} lid=$lid brow=$brow",
            )
        }
    }

    /**
     * fit_session_gaze_refinement: the gaze refinement refitted on this run's
     * passes. Each dot's target is the raw gaze that the Smart Calib mapping
     * now in use reads as that dot. A run that leaves none worth keeping
     * clears the old one, which was fitted against the mapping before.
     */
    private fun fitRefinement(range: DoubleArray) {
        val began = System.nanoTime()
        try {
            val sources = (0..1).mapNotNull { calibration.fit(it) }
            val targets = GazeRefine.targets(dotPasses, SmartCal.dotTangents(range), sources, calibration.limits)
            val featDim = dotPasses.values.firstNotNullOfOrNull { it.firstOrNull() }?.let { it.feat.size / 2 } ?: 0
            val (state, reports) =
                if (featDim > 0 && targets.isNotEmpty()) GazeRefine.fit(dotPasses, targets, NEXT_MODEL, featDim)
                else Pair(null, emptyList())
            calibration.saveRefinement(state)
            refinement = reports
            for ((slot, r) in reports.withIndex()) {
                Log.i(
                    TAG,
                    "Gaze refinement ${GazeRefine.SLOT_NAMES[slot]}: ${r.kind} (held-out dot error ${r.lotoNone} -> " +
                        "${r.lotoL1}, ${r.frames} frames on ${r.targets} dots)",
                )
            }
            Log.i(
                TAG,
                "Gaze refinement: ${if (state == null) "none kept" else "saved"}, ${targets.size} of ${SmartCal.DOTS.size} dots " +
                    "targeted, ${(System.nanoTime() - began) / 1_000_000} ms",
            )
        } catch (e: Exception) {
            calibration.saveRefinement(null)
            Log.w(TAG, "The gaze refinement could not be fitted; tracking goes on without one", e)
        }
    }

    // ── smartcal_report.py ───────────────────────────────────────────────────

    /** headset_report: whether the gaze calibration was set. */
    private fun headsetReport(results: Array<SmartCal.Result?>): String {
        val sides = (0..1).filter { results[it] != null }
        if (sides.isEmpty()) return text(R.string.smartcal_not_tracked)
        val applied = sides.any { results[it]!!.outcome == SmartCal.APPLIED || results[it]!!.outcome == SmartCal.APPLIED_BASIC }
        val all = mutableListOf(text(if (applied) R.string.smartcal_applied else R.string.smartcal_failed))
        // headset_text: whole lines that fit the overlay's text command.
        while (all.joinToString("\n").toByteArray(Charsets.UTF_8).size > HEADSET_TEXT_BYTES && all.size > 1) all.removeAt(all.size - 1)
        val bytes = all.joinToString("\n").toByteArray(Charsets.UTF_8)
        return String(bytes, 0, minOf(bytes.size, HEADSET_TEXT_BYTES), Charsets.UTF_8)
    }

    // ── Recording: the desktop's format 2, so its replay tools read a Quest run ──

    private fun saveRecording(traces: List<List<DoubleArray>>, range: DoubleArray?, results: Array<SmartCal.Result?>, started: Double) {
        val ended = events.firstOrNull { it.second == "end" }?.first ?: Double.POSITIVE_INFINITY
        val eyes = JSONObject()
        for (side in 0..1) {
            val frames = traces[side].filter { it[0] <= ended }
            if (frames.isEmpty()) continue
            val rows = JSONArray()
            for (f in frames) {
                rows.put(JSONArray().put(round(f[0] - started, 4)).put(round(f[1], 5)).put(round(f[2], 5)).put(round(f[3], 5)).put(round(f[4], 5)))
            }
            eyes.put(SIDE_NAMES[side], rows)
        }
        if (eyes.length() == 0) return
        val limits = calibration.limits
        val recording = JSONObject()
            .put("format", 2)
            .put("layout", JSONArray(SmartCal.DOTS.map { JSONArray(it) }))
            .put("gaze_range", if (range == null) JSONObject.NULL else JSONArray(range))
            .put("limits", JSONObject().put("yaw", limits.yawDeg).put("up", limits.upDeg).put("down", limits.downDeg))
            .put("capture_window_s", SmartCal.CAPTURE_WINDOW_S)
            .put("events", JSONArray(events.map { JSONArray().put(round(it.first - started, 4)).put(it.second).put(it.third ?: JSONObject.NULL) }))
            .put("eyes", eyes)
            .put("results", JSONArray((0..1).mapNotNull { side -> results[side]?.let { resultJson(side, it) } }))
            .put("refinement", JSONArray(refinement.mapIndexed { slot, r -> refinementJson(slot, r) }))
        val folder = File(context.getExternalFilesDir(null) ?: context.filesDir, "smartcal")
        folder.mkdirs()
        File(folder, SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date()) + ".json").writeText(recording.toString())
        folder.listFiles { f -> f.name.endsWith(".json") }?.sortedBy { it.name }?.dropLast(RECORDINGS_KEPT)?.forEach { it.delete() }
    }

    private fun resultJson(side: Int, r: SmartCal.Result) = JSONObject()
        .put("eye", SIDE_NAMES[side])
        .put("dots_total", r.dotsTotal)
        .put("outcome", r.outcome)
        .put("reason", r.reason ?: JSONObject.NULL)
        .put("dots_used", r.dotsUsed)
        .put("dropped", JSONArray(r.dropped.map { JSONArray().put(it.first).put(it.second) }))
        .put("unrested", JSONArray(r.unrested))
        .put("fit_error", r.fitError ?: JSONObject.NULL)
        .put("heldout_mean", r.heldoutMean ?: JSONObject.NULL)
        .put("heldout_worst", r.heldoutWorst ?: JSONObject.NULL)
        .put("current_mean", r.currentMean ?: JSONObject.NULL)
        .put("full_fit", r.fullFit ?: JSONObject.NULL)

    private fun refinementJson(slot: Int, r: GazeRefine.Report) = JSONObject()
        .put("slot", GazeRefine.SLOT_NAMES[slot])
        .put("kind", r.kind)
        .put("heldout_none", if (r.lotoNone.isFinite()) r.lotoNone else JSONObject.NULL)
        .put("heldout", r.lotoL1?.takeIf { it.isFinite() } ?: JSONObject.NULL)
        .put("alpha", r.alpha ?: JSONObject.NULL)
        .put("frames", r.frames)
        .put("dots", r.targets)

    private fun round(value: Double, places: Int): Double {
        val scale = Math.pow(10.0, places.toDouble())
        return Math.rint(value * scale) / scale
    }

    companion object {
        const val READY_REST_S = 0.8
        const val READY_TIMEOUT_S = 15.0
        const val DOT_REST_TIMEOUT_S = 1.5
        const val REACTION_S = 0.3
        const val SUMMARY_S = 8.0
        const val MIN_SUMMARY_S = 4.0
        private const val HEADSET_TEXT_BYTES = 400
        private const val RECORDINGS_KEPT = 20

        /** The scene's command line (calibration_range_args plus the language). */
        fun overlayArgs(limits: SmartCal.Limits): Array<String> =
            (listOf("interactive") + SmartCal.calibrationRangeArgs() + "--lang=${Locale.getDefault().language}").toTypedArray()
    }
}
