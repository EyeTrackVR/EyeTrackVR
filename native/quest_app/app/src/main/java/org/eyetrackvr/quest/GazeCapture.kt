package org.eyetrackvr.quest

import kotlin.math.hypot

/**
 * eyetrackapp/gaze_capture.py: following the raw gaze while the dots show,
 * waiting until it rests on a dot, and taking the frames to capture. Rest is
 * judged against the setup's own noise, learned during the run. No Android in
 * here; app/src/test compares it with the Python.
 *
 * A frame is (time s, raw x, raw y, lid, brow).
 */
object GazeCapture {
    const val OPEN_LID = 0.3
    private const val OPEN_FRACTION = 0.5
    private const val MIN_OPEN_LID = 0.05
    const val LID_REFRESH_FRAMES = 30
    const val SETTLE_S = 0.2
    const val RATIO = 3.0
    const val FLOOR = 0.01
    const val CEILING = 0.05
    private const val SCATTER_PERCENT = 90.0
    const val UNRESTED_CEILING = 0.15
    private const val MIN_FRAMES = 3
    const val POLL_MS = 10L

    /** open_lid: the lid reading from which a frame counts as open-eyed. */
    fun openLid(lids: List<Double>): Double {
        if (lids.isEmpty()) return OPEN_LID
        return maxOf(MIN_OPEN_LID, minOf(OPEN_LID, OPEN_FRACTION * SmartCal.median(lids)))
    }

    /** _scatter: the distance from their median that 90 % of the open-eye frames' gaze stay within. */
    fun scatter(frames: List<DoubleArray>, minLid: Double = OPEN_LID): Double {
        val points = frames.filter { it[3] >= minLid }
        if (points.size < MIN_FRAMES) return Double.POSITIVE_INFINITY
        val mx = SmartCal.median(points.map { it[1] })
        val my = SmartCal.median(points.map { it[2] })
        val distances = points.map { hypot(it[1] - mx, it[2] - my) }.sorted()
        val at = (distances.size - 1) * SCATTER_PERCENT / 100.0
        val below = at.toInt()
        val above = minOf(below + 1, distances.size - 1)
        return distances[below] + (distances[above] - distances[below]) * (at - below)
    }
}

/** GazeTrace: the raw gaze of both eyes during one run. The tracking thread adds, the run reads. */
class GazeTrace(
    private val clock: () -> Double = { System.nanoTime() / 1e9 },
    private val sleep: (Long) -> Unit = { Thread.sleep(it) },
) {
    private val traces = Array(2) { ArrayList<DoubleArray>() }
    private val openLids = Array(2) { Pair(0, GazeCapture.OPEN_LID) } // frames it is from, level
    private var steadiest = Double.POSITIVE_INFINITY
    private var stretch: DoubleArray? = null // scatter, start, end: the steadiest of the last wait
    @Volatile private var closed = false

    fun now(): Double = clock()

    fun add(side: Int, x: Double, y: Double, lid: Double, brow: Double) {
        if (closed) return
        val frame = doubleArrayOf(clock(), x, y, lid, brow)
        synchronized(traces[side]) { traces[side].add(frame) }
    }

    private fun all(side: Int): List<DoubleArray> = synchronized(traces[side]) { ArrayList(traces[side]) }

    /** This eye's frames between [start] and [end]. */
    fun frames(side: Int, start: Double, end: Double = Double.POSITIVE_INFINITY): List<DoubleArray> =
        all(side).filter { it[0] in start..end }

    private fun openLid(side: Int): Double {
        val trace = all(side)
        var (seen, level) = openLids[side]
        if (trace.isNotEmpty() && (seen == 0 || trace.size - seen >= GazeCapture.LID_REFRESH_FRAMES)) {
            level = GazeCapture.openLid(trace.map { it[3] })
            openLids[side] = Pair(trace.size, level)
        }
        return level
    }

    /** The worst tracked eye's scatter between [start] and [end]. */
    fun scatter(start: Double, end: Double = Double.POSITIVE_INFINITY): Double {
        // An eye without enough frames says nothing, so a stalled camera does not hold up the other.
        val scatters = (0..1).map { GazeCapture.scatter(frames(it, start, end), openLid(it)) }.filter { it.isFinite() }
        return scatters.maxOrNull() ?: Double.POSITIVE_INFINITY
    }

    /**
     * wait_until_resting: true once the gaze has rested for [restS]; false
     * when it did not within [timeoutS] or [keepGoing] turned false.
     */
    fun waitUntilResting(timeoutS: Double, restS: Double = GazeCapture.SETTLE_S, keepGoing: () -> Boolean = { true }): Boolean {
        val started = clock()
        stretch = null
        while (true) {
            val now = clock()
            if (now - started >= GazeCapture.SETTLE_S) {
                steadiest = minOf(steadiest, scatter(now - GazeCapture.SETTLE_S, now))
            }
            if (now - started >= restS) {
                val scatter = scatter(now - restS, now)
                val best = stretch
                if (scatter.isFinite() && (best == null || scatter < best[0])) stretch = doubleArrayOf(scatter, now - restS, now)
                val limit = minOf(GazeCapture.CEILING, maxOf(GazeCapture.FLOOR, GazeCapture.RATIO * steadiest))
                if (steadiest.isFinite() && scatter <= limit) return true
            }
            if (now - started >= timeoutS || !keepGoing()) return false
            sleep(GazeCapture.POLL_MS)
        }
    }

    /** steadiest_stretch: (start, end) of the steadiest stretch of the last wait, null when even that moved. */
    fun steadiestStretch(): DoubleArray? {
        val best = stretch ?: return null
        return if (best[0] > GazeCapture.UNRESTED_CEILING) null else doubleArrayOf(best[1], best[2])
    }

    /** Stop tracing and hand back each eye's frames. */
    fun close(): List<List<DoubleArray>> {
        closed = true
        return (0..1).map { all(it) }
    }
}
