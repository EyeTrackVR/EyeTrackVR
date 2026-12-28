package org.eyetrackvr.quest

import kotlin.math.abs
import kotlin.math.atan
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin
import kotlin.math.sqrt
import kotlin.math.tan

object SmartCal {
    val DOTS: List<DoubleArray> = listOf(
        d(0.0, 0.0), d(-0.475, 0.0), d(-0.35, 0.35), d(0.0, 0.475), d(0.35, 0.35), d(0.475, 0.0),
        d(0.35, -0.35), d(0.0, -0.475), d(-0.35, -0.35), d(-0.95, 0.0), d(0.0, 0.95), d(0.95, 0.0),
        d(0.0, -0.95), d(-0.4, 0.9), d(0.4, 0.9), d(0.4, -0.9), d(-0.4, -0.9), d(0.0, 0.0),
    )

    val DEFAULT_RANGE = d(30.0, 15.0, -40.0, 0.0)

    const val CAPTURE_WINDOW_S = 0.45
    const val LID_TARGET = 0.75
    const val BROW_TARGET = 0.5

    const val APPLIED = "applied"
    const val APPLIED_BASIC = "applied_basic"
    const val REJECTED = "rejected"

    private const val MIN_SAMPLES_PER_DOT = 5
    private const val MIN_DOTS = 6
    private const val CENTER_WEIGHT = 6.0
    private const val MAX_GAIN = 3.2
    private const val MIN_GAIN = 0.08
    private const val MAX_RAW_CENTRE = 0.6
    private const val MAX_BIAS = 0.30
    private val ANGLE_REF = tan(Math.toRadians(40.0))
    private const val CLAMP_FACTOR = 2.0
    private val SATURATIONS = d(1.2, 1.0, 0.9, 0.85, 0.8)
    private const val CURVE_MARGIN = 0.95
    private const val UNDO_MAX_SLOPE = 4.0
    private val UNDO_KNEE = sqrt(1.0 - 1.0 / UNDO_MAX_SLOPE)
    private const val OUTLIER_MIN_DEG = 5.0
    private const val OUTLIER_RATIO = 3.0
    private const val MAX_DROPPED = 3
    private const val MAX_RESIDUAL_DEG = 12.0
    private const val MIN_RAW_SPREAD = 0.10
    private const val SANITY_EARLY_R = 0.25
    private const val SANITY_EARLY_MAX = 0.85
    private val SANITY_CURVE_RADII = d(0.5, 0.75, 1.0)
    private const val SANITY_CURVE_SLACK = 0.15
    private const val LID_NEUTRAL_MIN = 0.15
    private const val LID_NEUTRAL_MAX = 0.98
    private const val BROW_NEUTRAL_MIN = 0.05
    private const val BROW_NEUTRAL_MAX = 0.95
    private const val NEUTRAL_MAX_MAD = 0.04
    private const val NEUTRAL_MAX_CHANGE = 0.10
    private const val MAX_BROW_GAIN = 2.0
    private const val BASIC_MIN_DOTS = 4
    private const val BASIC_SCALE_MARGIN = 0.9
    private const val BASIC_SIGNAL_RATIO = 0.7
    private const val BASIC_MAX_HELDOUT_DEG = 15.0
    private const val BASIC_MIN_SCALE = 0.25
    private const val BASIC_BACKOFF_STEPS = 12
    private const val MIN_SIDE_DOTS = 2
    private const val BASIC_MAX_SIDE_RATIO = 2.0
    private const val FIXED = 0
    private const val SCALED = 1
    private const val SPLIT = 2

    private fun d(vararg v: Double) = v

    class Limits(val yawDeg: Double = 40.0, val upDeg: Double = 15.0, val downDeg: Double = 40.0) {
        val yaw = limitTan(yawDeg)
        val up = limitTan(upDeg)
        val down = limitTan(downDeg)

        private fun limitTan(deg: Double) = tan(Math.toRadians(min(89.0, max(1.0, deg))))
    }

    // Eye rotation the ETVR model was trained to call +-1. Limits() is what the output calls +-1.
    val MODEL_RANGE = Limits(36.0, 20.0, 40.0)

    class Fit(val w: DoubleArray, val b: DoubleArray)

    class Result(val dotsTotal: Int) {
        var outcome = REJECTED
        var reason: String? = null
        var dotsUsed = 0
        var dropped: List<Pair<Int, Double>> = emptyList()
        var unrested: List<Int> = emptyList()
        var fitError: Double? = null
        var heldoutMean: Double? = null
        var heldoutWorst: Double? = null
        var currentMean: Double? = null
        var fullFit: String? = null
    }

    private const val NUM = """-?\d+(?:\.\d+)?(?:e[-+]?\d+)?"""
    private val GAZE_RANGE = Regex(
        """Gaze range.*? m \((?<centre>$NUM)[^\s)]* elev\)""" +
            """.*? m \([^\d)-]*(?<yaw>$NUM)[^\s)]*\) x """ +
            """.*? m \((?<top>$NUM)[^\s.\d]*\.\.(?<bottom>$NUM)[^\s)]* elev\)"""
    )

    fun parseOverlayGazeRange(log: String?): DoubleArray? {
        val found = GAZE_RANGE.findAll(log ?: "").lastOrNull() ?: return null
        val yaw = found.groups["yaw"]!!.value.toDouble()
        val top = found.groups["top"]!!.value.toDouble()
        val bottom = found.groups["bottom"]!!.value.toDouble()
        val centre = found.groups["centre"]!!.value.toDouble()
        if (!(yaw in 5.0..89.0 && bottom < centre && centre < top && -89.0 <= bottom && top <= 89.0)) return null
        return d(yaw, top, bottom, centre)
    }

    fun dotTangents(range: DoubleArray?, layout: List<DoubleArray> = DOTS): List<DoubleArray> {
        val (yaw, top, bottom, centre) = range ?: DEFAULT_RANGE
        val rx = tan(Math.toRadians(yaw))
        val cy = tan(Math.toRadians(centre))
        val ryUp = tan(Math.toRadians(top)) - cy
        val ryDown = cy - tan(Math.toRadians(bottom))
        return layout.map { (nx, ny) -> d(nx * rx, cy + ny * (if (ny >= 0.0) ryUp else ryDown)) }
    }

    private fun centreDots(layout: List<DoubleArray>): List<Int> =
        layout.indices.filter { layout[it][0] == 0.0 && layout[it][1] == 0.0 }

    fun tangentsToGaze(tanX: Double, tanY: Double, limits: Limits): DoubleArray =
        d(tanX / limits.yaw, tanY / (if (tanY >= 0.0) limits.up else limits.down))

    fun gazeToTangents(x: Double, y: Double, limits: Limits): DoubleArray =
        d(x * limits.yaw, y * (if (y >= 0.0) limits.up else limits.down))

    fun calibrationRangeArgs(): List<String> =
        listOf("--coverage=0.9", "--max-deg=30", "--max-deg-up=20", "--max-deg-down=28")

    fun neutralApply(value: Double, neutral: Double?, target: Double): Double {
        if (neutral == null || !(0.0 < neutral && neutral < 1.0)) return value
        val v = max(0.0, min(1.0, value))
        if (target == BROW_TARGET) {
            val gain = if (v <= neutral) target / neutral else (1.0 - target) / (1.0 - neutral)
            return target + (v - neutral) * min(gain, MAX_BROW_GAIN)
        }
        return if (v <= neutral) target * (v / neutral) else target + (1.0 - target) * ((v - neutral) / (1.0 - neutral))
    }

    // As on the desktop, use only two matching, steady looks straight ahead.
    fun fitNeutrals(
        samples: Map<Int, List<DoubleArray>>, result: Result, unrested: List<Int>, layout: List<DoubleArray> = DOTS,
    ): Pair<Double?, Double?> {
        val centres = centreDots(layout)
        if (result.outcome == REJECTED || centres.size < 2 ||
            centres.any { it in unrested } || result.dropped.any { it.first in centres }
        ) return Pair(null, null)
        val minLid = GazeCapture.openLid(samples.values.flatten().filter { it.size >= 3 && it[2].isFinite() }.map { it[2] })
        val holds = centres.map { dot ->
            val rows = samples[dot].orEmpty()
            val steady = rows.filter { it.size >= 4 && it[2] in minLid..1.0 && it[3].isFinite() }
            if (steady.size < MIN_SAMPLES_PER_DOT || steady.size * 2 <= rows.size) return Pair(null, null)
            steady
        }
        fun resting(column: Int, low: Double, high: Double): Double? {
            val levels = holds.map { hold ->
                val values = hold.map { it[column] }
                val level = median(values)
                if (level !in low..high || median(values.map { abs(it - level) }) > NEUTRAL_MAX_MAD) return null
                level
            }
            if (levels.max() - levels.min() > NEUTRAL_MAX_CHANGE) return null
            return median(levels)
        }
        return Pair(resting(2, LID_NEUTRAL_MIN, LID_NEUTRAL_MAX), resting(3, BROW_NEUTRAL_MIN, BROW_NEUTRAL_MAX))
    }

    private fun saturation(w: DoubleArray): DoubleArray = if (w.size > 7) d(w[6], w[7]) else d(0.0, 0.0)

    fun desaturate(v: Double, saturation: Double): Double {
        if (saturation <= 0.0) return v
        val u = v / saturation
        if (abs(u) <= UNDO_KNEE) return atanh(u)
        val beyond = (abs(u) - UNDO_KNEE) * UNDO_MAX_SLOPE
        return Math.copySign(atanh(UNDO_KNEE) + beyond, u)
    }

    private fun atanh(x: Double) = 0.5 * ln((1.0 + x) / (1.0 - x))

    private fun resaturate(v: Double, saturation: Double): Double {
        if (saturation <= 0.0) return v
        val knee = atanh(UNDO_KNEE)
        if (abs(v) <= knee) return saturation * Math.tanh(v)
        return Math.copySign(saturation * (UNDO_KNEE + (abs(v) - knee) / UNDO_MAX_SLOPE), v)
    }

    private fun rawCentre(w: DoubleArray, b: DoubleArray): DoubleArray? {
        val det = w[0] * w[3] - w[1] * w[2]
        if (!det.isFinite() || abs(det) < 1e-12) return null
        return d((w[1] * b[1] - w[3] * b[0]) / det, (w[2] * b[0] - w[0] * b[1]) / det)
    }

    private fun angleRawCentre(w: DoubleArray, b: DoubleArray): DoubleArray? {
        val centre = rawCentre(w, b) ?: return null
        if (!(centre[0] + centre[1]).isFinite()) return null
        val s = saturation(w)
        return d(resaturate(centre[0], s[0]), resaturate(centre[1], s[1]))
    }

    fun apply(w: DoubleArray, b: DoubleArray, xRaw: Double, yRaw: Double): DoubleArray {
        val s = saturation(w)
        val x = desaturate(xRaw, s[0])
        val y = desaturate(yRaw, s[1])
        return d(w[0] * x + w[1] * y + b[0], w[2] * x + w[3] * y + b[1] + (w[5] - w[3]) * max(y - w[4], 0.0))
    }

    fun gaze(fit: Fit, xRaw: Double, yRaw: Double, limits: Limits): DoubleArray {
        val t = apply(fit.w, fit.b, xRaw, yRaw)
        return tangentsToGaze(t[0], t[1], limits)
    }

    private fun anglePieces(w: DoubleArray, b: DoubleArray): List<Fit> {
        val k = 1.0 / ANGLE_REF
        val down = Fit(d(w[0] * k, w[1] * k, w[2] * k, w[3] * k), d(b[0] * k, b[1] * k))
        val up = Fit(d(w[0] * k, w[1] * k, w[2] * k, w[5] * k), d(b[0] * k, (b[1] - (w[5] - w[3]) * w[4]) * k))
        return listOf(down, up)
    }

    private fun ring(i: Int, r: Double) = d(cos(2.0 * Math.PI * i / 8.0) * r, sin(2.0 * Math.PI * i / 8.0) * r)

    fun transformIsSane(w: DoubleArray, b: DoubleArray): Boolean {
        if (w.size != 6 && w.size != 8) return false
        if (b.size != 2) return false
        if (saturation(w).any { it != 0.0 && !(it in 0.5..2.0) }) return false
        if (!anglePieces(w, b).all { affineIsSane(it.w, it.b) }) return false
        val centre = angleRawCentre(w, b) ?: return false
        for (i in 0 until 8) {
            val (px, py) = ring(i, SANITY_EARLY_R)
            val (tx, ty) = apply(w, b, centre[0] + px, centre[1] + py)
            val gx = max(-1.0, min(1.0, tx / ANGLE_REF))
            val gy = max(-1.0, min(1.0, ty / ANGLE_REF))
            if (!(tx + ty).isFinite() || hypot(gx, gy) > SANITY_EARLY_MAX) return false
        }
        return true
    }

    private fun curveStaysInBounds(w: DoubleArray, b: DoubleArray): Boolean {
        if (saturation(w).all { it == 0.0 }) return true
        val centre = angleRawCentre(w, b) ?: return false
        for (r in SANITY_CURVE_RADII) {
            for (i in 0 until 8) {
                val (px, py) = ring(i, r)
                val x = max(-1.0, min(1.0, centre[0] + px))
                val y = max(-1.0, min(1.0, centre[1] + py))
                val limit = MAX_GAIN * hypot(x - centre[0], y - centre[1]) + SANITY_CURVE_SLACK
                val (tx, ty) = apply(w, b, x, y)
                if (!(tx + ty).isFinite() || hypot(tx, ty) / ANGLE_REF > limit) return false
            }
        }
        return true
    }

    private fun newFitIsSane(w: DoubleArray, b: DoubleArray) = transformIsSane(w, b) && curveStaysInBounds(w, b)

    private fun affineIsSane(w: DoubleArray, b: DoubleArray): Boolean {
        if (!(w.take(4).all { it.isFinite() } && b.all { it.isFinite() })) return false
        if (w[0] * w[3] - w[1] * w[2] <= 0.0) return false
        val s = Linear.svd(arrayOf(d(w[0], w[1]), d(w[2], w[3]))).s
        if (s[0] > MAX_GAIN * (1.0 + 1e-9) || s[1] < MIN_GAIN) return false
        val centre = rawCentre(w, b) ?: return false
        if (!(hypot(centre[0], centre[1]) <= MAX_RAW_CENTRE)) return false
        for (i in 0 until 8) {
            val (rx, ry) = ring(i, SANITY_EARLY_R)
            val px = centre[0] + rx
            val py = centre[1] + ry
            val cx = w[0] * px + w[1] * py + b[0]
            val cy = w[2] * px + w[3] * py + b[1]
            if (!(cx.isFinite() && cy.isFinite())) return false
            if (hypot(max(-1.0, min(1.0, cx)), max(-1.0, min(1.0, cy))) > SANITY_EARLY_MAX) return false
        }
        return true
    }

    private class Clamped(val w: DoubleArray, val b: DoubleArray, val clamped: Boolean)

    private fun clampTransform(w: DoubleArray, b: DoubleArray): Clamped {
        val finite = w.take(4).all { it.isFinite() } && b.all { it.isFinite() }
        if (!finite || w[0] * w[3] - w[1] * w[2] <= 0.0) return Clamped(w, b, false)
        val svd = Linear.svd(arrayOf(d(w[0], w[1]), d(w[2], w[3])))
        if (!(MAX_GAIN < svd.s[0] && svd.s[0] <= MAX_GAIN * CLAMP_FACTOR)) return Clamped(w, b, false)
        val centre = rawCentre(w, b) ?: return Clamped(w, b, false)
        val wc = DoubleArray(4)
        for (j in 0..1) {
            val s = min(svd.s[j], MAX_GAIN)
            for (r in 0..1) for (c in 0..1) wc[r * 2 + c] += s * svd.u[r][j] * svd.v[c][j]
        }
        val bc = d(-(wc[0] * centre[0] + wc[1] * centre[1]), -(wc[2] * centre[0] + wc[3] * centre[1]))
        return Clamped(wc, bc, true)
    }

    private fun clampAngleTransform(w: DoubleArray, b: DoubleArray): Clamped {
        val down = anglePieces(w, b)[0]
        val c = clampTransform(down.w, down.b)
        var clamped = c.clamped
        var up = w[5] / ANGLE_REF
        if (MAX_GAIN < up && up <= MAX_GAIN * CLAMP_FACTOR) {
            up = MAX_GAIN
            clamped = true
        }
        if (!clamped) return Clamped(w, b, false)
        val r = ANGLE_REF
        val out = d(c.w[0] * r, c.w[1] * r, c.w[2] * r, c.w[3] * r, w[4], up * r) + w.drop(6)
        return Clamped(out, d(c.b[0] * r, c.b[1] * r), true)
    }

    fun dotMedians(samples: Map<Int, List<DoubleArray>>, dotCount: Int): Map<Int, DoubleArray> {
        val minLid = GazeCapture.openLid(samples.values.flatten().map { it[2] })
        val medians = sortedMapOf<Int, DoubleArray>()
        for (dot in 0 until dotCount) {
            val pts = (samples[dot] ?: emptyList()).filter { it[2] >= minLid }
            if (pts.size < MIN_SAMPLES_PER_DOT) continue
            val mx = median(pts.map { it[0] })
            val my = median(pts.map { it[1] })
            if (mx.isFinite() && my.isFinite()) medians[dot] = d(mx, my)
        }
        return medians
    }

    private fun errorDeg(fitted: DoubleArray, truth: DoubleArray): DoubleArray =
        d(Math.toDegrees(atan(fitted[0]) - atan(truth[0])), Math.toDegrees(atan(fitted[1]) - atan(truth[1])))

    private fun fitErrorsDeg(w: DoubleArray, b: DoubleArray, medians: Map<Int, DoubleArray>, tangents: List<DoubleArray>) =
        medians.keys.sorted().map { errorDeg(apply(w, b, medians[it]!![0], medians[it]!![1]), tangents[it]) }

    private val STRAIGHT = d(0.0, 0.0)

    private fun solveAngleFit(
        medians: Map<Int, DoubleArray>,
        tangents: List<DoubleArray>,
        layout: List<DoubleArray>,
        hingeY: Double? = null,
        saturation: DoubleArray = STRAIGHT,
    ): Fit? {
        val dots = medians.keys.sorted()
        val gx = dots.map { desaturate(medians[it]!![0], saturation[0]) }
        val gy = dots.map { desaturate(medians[it]!![1], saturation[1]) }
        val centres = centreDots(layout).filter { it in medians }
        val above = dots.count { layout[it][1] > 0.0 }
        val below = dots.count { layout[it][1] < 0.0 }
        val hinge = (centres.isNotEmpty() || hingeY != null) && above >= 2 && below >= 2
        val y0 = when {
            !hinge -> 0.0
            centres.isNotEmpty() -> centres.map { gy[dots.indexOf(it)] }.average()
            else -> desaturate(hingeY!!, saturation[1])
        }
        val centreWeight = CENTER_WEIGHT / max(1, centres.size)
        val sw = dots.map { sqrt(if (it in centres) centreWeight else 1.0) }
        val ax = Array(dots.size) { i -> d(gx[i] * sw[i], gy[i] * sw[i], sw[i]) }
        val ay = Array(dots.size) { i ->
            if (hinge) d(gx[i] * sw[i], gy[i] * sw[i], sw[i], max(gy[i] - y0, 0.0) * sw[i]) else ax[i].copyOf()
        }
        val solX = Linear.lstsq(ax, DoubleArray(dots.size) { tangents[dots[it]][0] * sw[it] })
        val solY = Linear.lstsq(ay, DoubleArray(dots.size) { tangents[dots[it]][1] * sw[it] })
        if (!(solX.all { it.isFinite() } && solY.all { it.isFinite() })) return null
        val w22 = solY[1]
        val w22Up = if (hinge) w22 + solY[3] else w22
        var w = d(solX[0], solX[1], solY[0], w22, y0, w22Up)
        if (saturation.any { it > 0.0 }) w += d(saturation[0], saturation[1])
        return Fit(w, d(solX[2], solY[2]))
    }

    fun currentGazeTangents(current: Fit?, rawX: Double, rawY: Double): DoubleArray =
        if (current == null) gazeToTangents(rawX, rawY, MODEL_RANGE) else apply(current.w, current.b, rawX, rawY)

    private fun heldoutErrorsDeg(
        medians: Map<Int, DoubleArray>,
        tangents: List<DoubleArray>,
        layout: List<DoubleArray>,
        saturation: DoubleArray?,
    ): List<DoubleArray> {
        val centres = centreDots(layout)
        return medians.keys.sorted().map { dot ->
            val others = medians.filterKeys { it != dot }
            val sat = saturation ?: chooseSaturation(others, tangents, layout)
            val hingeY = if (dot in centres) medians[dot]!![1] else null
            val solved = solveAngleFit(others, tangents, layout, hingeY, sat) ?: return@map d(Double.NaN, Double.NaN)
            val c = clampAngleTransform(solved.w, solved.b)
            errorDeg(apply(c.w, c.b, medians[dot]!![0], medians[dot]!![1]), tangents[dot])
        }
    }

    private fun norms(errors: List<DoubleArray>) = errors.map { hypot(it[0], it[1]) }

    private fun chooseSaturation(
        medians: Map<Int, DoubleArray>, tangents: List<DoubleArray>, layout: List<DoubleArray>,
    ): DoubleArray {
        val ceilings = d(0.0) + SATURATIONS
        var best: DoubleArray? = null
        var bestScore = Double.POSITIVE_INFINITY
        var straightScore: Double? = null
        for (sx in ceilings) for (sy in ceilings) {
            val sat = d(sx, sy)
            val solved = solveAngleFit(medians, tangents, layout, null, sat) ?: continue
            val c = clampAngleTransform(solved.w, solved.b)
            if (!newFitIsSane(c.w, c.b)) continue
            val finite = norms(heldoutErrorsDeg(medians, tangents, layout, sat)).filter { it.isFinite() }
            if (finite.isEmpty()) continue
            val score = median(finite)
            if (sx == 0.0 && sy == 0.0) straightScore = score
            if (best == null || score < bestScore) {
                best = sat
                bestScore = score
            }
        }
        if (best == null) return STRAIGHT
        val straight = best[0] == 0.0 && best[1] == 0.0
        if (!straight && straightScore != null && bestScore > CURVE_MARGIN * straightScore) return STRAIGHT
        return best
    }

    private fun predictedErrorDeg(
        kept: Map<Int, DoubleArray>, dot: Int, raw: DoubleArray, tangents: List<DoubleArray>,
        layout: List<DoubleArray>, saturation: DoubleArray,
    ): Double {
        val hingeY = if (dot in centreDots(layout)) raw[1] else null
        val solved = solveAngleFit(kept, tangents, layout, hingeY, saturation) ?: return Double.POSITIVE_INFINITY
        val c = clampAngleTransform(solved.w, solved.b)
        val e = errorDeg(apply(c.w, c.b, raw[0], raw[1]), tangents[dot])
        return hypot(e[0], e[1])
    }

    private fun dropInconsistentDots(
        medians: Map<Int, DoubleArray>, tangents: List<DoubleArray>, layout: List<DoubleArray>, saturation: DoubleArray,
    ): Pair<Map<Int, DoubleArray>, List<Pair<Int, Double>>> {
        val kept = sortedMapOf<Int, DoubleArray>().apply { putAll(medians) }
        var dropped = listOf<Pair<Int, Double>>()
        val centres = centreDots(layout).toSet()
        repeat(2 * MAX_DROPPED + 2) {
            if (kept.size <= MIN_DOTS || dropped.size >= MAX_DROPPED) return Pair(kept, dropped)
            val dots = kept.keys.sorted()
            val errors = norms(heldoutErrorsDeg(kept, tangents, layout, saturation))
            val spareCentre = dots.count { it in centres } > 1
            val candidates = dots.indices.filter { (spareCentre || dots[it] !in centres) && errors[it].isFinite() }
            if (candidates.isEmpty()) return Pair(kept, dropped)
            val worst = firstMax(candidates) { errors[it] }
            val rest = errors.filterIndexed { i, e -> i != worst && e.isFinite() }
            if (rest.isEmpty()) return Pair(kept, dropped)
            val limit = max(OUTLIER_MIN_DEG, OUTLIER_RATIO * median(rest))
            if (errors[worst] <= limit) return Pair(kept, dropped)
            val earlierDots = dropped.map { it.first }
            dropped = dropped + Pair(dots[worst], errors[worst])
            kept.remove(dots[worst])
            for (earlier in earlierDots) {
                if (predictedErrorDeg(kept, earlier, medians[earlier]!!, tangents, layout, saturation) <= limit) {
                    kept[earlier] = medians[earlier]!!
                    dropped = dropped.filter { it.first != earlier }
                }
            }
        }
        return Pair(kept, dropped)
    }

    private fun fullFit(
        captured: Map<Int, DoubleArray>, unrested: List<Int>, tangents: List<DoubleArray>,
        layout: List<DoubleArray>, result: Result,
    ): Pair<Fit, Map<Int, DoubleArray>>? {
        var medians = captured
        if (medians.size < MIN_DOTS) {
            result.reason = "too_few_dots"
            return null
        }
        val spreadX = medians.values.maxOf { it[0] } - medians.values.minOf { it[0] }
        val spreadY = medians.values.maxOf { it[1] } - medians.values.minOf { it[1] }
        if (min(spreadX, spreadY) < MIN_RAW_SPREAD) {
            result.reason = "no_spread"
            return null
        }
        var saturation = chooseSaturation(medians, tangents, layout)
        var (kept, dropped) = dropInconsistentDots(medians, tangents, layout, saturation)
        if (dropped.isNotEmpty()) {
            saturation = chooseSaturation(kept, tangents, layout)
            val again = dropInconsistentDots(medians, tangents, layout, saturation)
            kept = again.first
            dropped = again.second
        }
        medians = kept
        result.dropped = dropped
        result.dotsUsed = medians.size
        result.unrested = unrested.filter { it in medians }
        val dots = medians.keys.sorted()
        val above = dots.count { layout[it][1] > 0.0 }
        val below = dots.count { layout[it][1] < 0.0 }
        if (min(above, below) < MIN_SIDE_DOTS) {
            result.reason = "one_sided"
            return null
        }
        val solved = solveAngleFit(medians, tangents, layout, null, saturation)
        if (solved == null) {
            result.reason = "degenerate"
            return null
        }
        val errors = fitErrorsDeg(solved.w, solved.b, medians, tangents)
        val heldout = norms(heldoutErrorsDeg(medians, tangents, layout, null)).filter { it.isFinite() }
        if (heldout.isNotEmpty()) {
            result.heldoutMean = heldout.average()
            result.heldoutWorst = heldout.max()
        }
        val residual = norms(errors).average()
        result.fitError = residual
        if (residual > MAX_RESIDUAL_DEG) {
            result.reason = "inconsistent"
            return null
        }
        val c = clampAngleTransform(solved.w, solved.b)
        if (!newFitIsSane(c.w, c.b)) {
            result.reason = "degenerate"
            return null
        }
        val mean = result.heldoutMean
        if (mean == null || !mean.isFinite()) {
            result.reason = "degenerate"
            return null
        }
        return Pair(Fit(c.w, c.b), medians)
    }

    private class Basic(
        val sx: Double, val bx: Double, val sUp: Double, val sDown: Double, val by: Double,
        val up: Boolean, val down: Boolean,
    ) {
        val scaleUp get() = if (up) sUp else 1.0
        val scaleDown get() = if (down) sDown else 1.0
    }

    private fun basicWeights(dots: List<Int>, layout: List<DoubleArray>): DoubleArray {
        val centres = centreDots(layout).toSet()
        val count = dots.count { it in centres }
        val weight = max(CENTER_WEIGHT, (dots.size - count).toDouble())
        return DoubleArray(dots.size) { if (dots[it] in centres) weight / max(1, count) else 1.0 }
    }

    private fun average(values: DoubleArray, weights: DoubleArray): Double {
        var sum = 0.0
        var total = 0.0
        for (i in values.indices) {
            sum += values[i] * weights[i]
            total += weights[i]
        }
        return sum / total
    }

    private fun basicAxis(
        u: DoubleArray, t: DoubleArray, wts: DoubleArray, centre: BooleanArray, scaled: BooleanArray,
        scale: Boolean, maxScale: Double, maxBias: Double,
    ): DoubleArray {
        var s = 1.0
        val b: Double
        if (scale && scaled.count { it } >= 2) {
            val f = DoubleArray(u.size) { if (scaled[it]) u[it] else 0.0 }
            val tt = DoubleArray(u.size) { t[it] - (if (scaled[it]) 0.0 else u[it]) }
            val mf = average(f, wts)
            val mt = average(tt, wts)
            var variance = 0.0
            var covariance = 0.0
            for (i in u.indices) {
                variance += wts[i] * (f[i] - mf) * (f[i] - mf)
                covariance += wts[i] * (f[i] - mf) * (tt[i] - mt)
            }
            if (variance > 1e-12) s = covariance / variance
            s = min(maxScale, max(BASIC_MIN_SCALE, s))
            b = average(DoubleArray(u.size) { tt[it] - s * f[it] }, wts)
        } else {
            val weights = if (centre.any { it }) DoubleArray(u.size) { if (centre[it]) wts[it] else 0.0 } else wts
            b = average(DoubleArray(u.size) { t[it] - u[it] }, weights)
        }
        return d(s, min(maxBias, max(-maxBias, b)))
    }

    // Up and down each get a scale, on one shared offset: {up, down, offset}
    private fun basicSplitAxis(u: DoubleArray, t: DoubleArray, wts: DoubleArray, maxScale: Double, maxBias: Double): DoubleArray {
        val up = DoubleArray(u.size) { max(u[it], 0.0) }
        val down = DoubleArray(u.size) { min(u[it], 0.0) }
        val mu = average(up, wts)
        val md = average(down, wts)
        val mt = average(t, wts)
        var uu = 0.0
        var dd = 0.0
        var ud = 0.0
        var ut = 0.0
        var dt = 0.0
        for (i in u.indices) {
            val a = up[i] - mu
            val c = down[i] - md
            uu += wts[i] * a * a
            dd += wts[i] * c * c
            ud += wts[i] * a * c
            ut += wts[i] * a * (t[i] - mt)
            dt += wts[i] * c * (t[i] - mt)
        }
        val det = uu * dd - ud * ud
        // One side without any spread: the scale the desktop's least-norm solve gives it is 0, clipped up
        var su = if (det > 1e-12) (ut * dd - dt * ud) / det else if (uu > 1e-12) ut / uu else 0.0
        var sd = if (det > 1e-12) (dt * uu - ut * ud) / det else if (dd > 1e-12) dt / dd else 0.0
        su = min(maxScale, max(BASIC_MIN_SCALE, su))
        sd = min(maxScale, max(BASIC_MIN_SCALE, sd))
        val limit = BASIC_MAX_SIDE_RATIO * min(su, sd)
        su = min(su, limit)
        sd = min(sd, limit)
        val b = average(DoubleArray(u.size) { t[it] - su * up[it] - sd * down[it] }, wts)
        return d(su, sd, min(maxBias, max(-maxBias, b)))
    }

    private fun basicTransform(p: Basic, limits: Limits): Fit =
        Fit(d(p.sx * limits.yaw, 0.0, 0.0, p.scaleDown * limits.down, 0.0, p.scaleUp * limits.up), d(p.bx, p.by))

    private fun basicSolve(
        u: List<DoubleArray>, t: List<DoubleArray>, dots: List<Int>, layout: List<DoubleArray>,
        mode: IntArray, limits: Limits,
    ): Basic {
        val wts = basicWeights(dots, layout)
        val centres = centreDots(layout)
        val centre = BooleanArray(dots.size) { dots[it] in centres }
        val up = dots.count { layout[it][1] > 0.0 } >= MIN_SIDE_DOTS
        val down = dots.count { layout[it][1] < 0.0 } >= MIN_SIDE_DOTS
        val everywhere = BooleanArray(dots.size) { true }
        val onSide = BooleanArray(dots.size) { if (u[it][1] >= 0.0) up else down }
        val maxGain = MAX_GAIN * ANGLE_REF
        var maxSx = maxGain / limits.yaw
        var maxSy = maxGain / max(limits.up, limits.down)
        var maxBias = MAX_BIAS * ANGLE_REF
        val ux = DoubleArray(dots.size) { u[it][0] }
        val uy = DoubleArray(dots.size) { u[it][1] }
        val tx = DoubleArray(dots.size) { t[it][0] }
        val ty = DoubleArray(dots.size) { t[it][1] }
        lateinit var params: Basic
        for (step in 0 until BASIC_BACKOFF_STEPS) {
            val (sx, bx) = basicAxis(ux, tx, wts, centre, everywhere, mode[0] != FIXED, maxSx, maxBias)
            val (sUp, sDown, by) =
                if (mode[1] == SPLIT && up && down) basicSplitAxis(uy, ty, wts, maxSy, maxBias)
                else basicAxis(uy, ty, wts, centre, onSide, mode[1] != FIXED, maxSy, maxBias).let { d(it[0], it[0], it[1]) }
            params = Basic(sx, bx, sUp, sDown, by, up, down)
            val fit = basicTransform(params, limits)
            if (transformIsSane(fit.w, fit.b)) break
            val sy = max(sUp, sDown)
            if (max(sx, sy) > 1.0) {
                maxSx = min(maxSx, 0.9 * sx)
                maxSy = min(maxSy, 0.9 * sy)
            } else {
                maxBias *= 0.8
            }
        }
        return params
    }

    private fun basicError(p: Basic, u: DoubleArray, t: DoubleArray): DoubleArray =
        errorDeg(d(p.sx * u[0] + p.bx, (if (u[1] >= 0.0) p.scaleUp else p.scaleDown) * u[1] + p.by), t)

    private fun basicLoo(
        u: List<DoubleArray>, t: List<DoubleArray>, dots: List<Int>, layout: List<DoubleArray>,
        limits: Limits, mode: IntArray?,
    ): List<DoubleArray> = dots.indices.map { i ->
        if (dots.size - 1 < 2) return@map d(Double.NaN, Double.NaN)
        val ou = u.filterIndexed { j, _ -> j != i }
        val ot = t.filterIndexed { j, _ -> j != i }
        val others = dots.filterIndexed { j, _ -> j != i }
        val m = mode ?: basicChoose(ou, ot, others, layout, limits)
        basicError(basicSolve(ou, ot, others, layout, m, limits), u[i], t[i])
    }

    private fun basicChoose(
        u: List<DoubleArray>, t: List<DoubleArray>, dots: List<Int>, layout: List<DoubleArray>, limits: Limits,
    ): IntArray {
        fun errors(mode: IntArray): List<List<Double>> {
            val found = basicLoo(u, t, dots, layout, limits, mode)
            return List(2) { axis -> found.map { abs(it[axis]) }.filter { it.isFinite() } }
        }
        fun middle(e: List<Double>) = if (e.isEmpty()) Double.POSITIVE_INFINITY else median(e)
        fun mean(e: List<Double>) = if (e.isEmpty()) Double.POSITIVE_INFINITY else e.average()
        val fixed = errors(intArrayOf(FIXED, FIXED))
        val scaled = errors(intArrayOf(SCALED, SCALED))
        val mode = IntArray(2) { if (middle(scaled[it]) < BASIC_SCALE_MARGIN * middle(fixed[it])) SCALED else FIXED }
        val bothSides = dots.count { layout[it][1] > 0.0 } >= MIN_SIDE_DOTS && dots.count { layout[it][1] < 0.0 } >= MIN_SIDE_DOTS
        if (bothSides) {
            // By the mean: a side that reads short is a minority of the dots, which a median does not see
            val single = mean((if (mode[1] == SCALED) scaled else fixed)[1])
            if (mean(errors(intArrayOf(mode[0], SPLIT))[1]) < BASIC_SCALE_MARGIN * single) mode[1] = SPLIT
        }
        return mode
    }

    private fun basicDropOutliers(
        u: List<DoubleArray>, t: List<DoubleArray>, dots: List<Int>, layout: List<DoubleArray>, limits: Limits,
    ): Pair<List<Int>, List<Pair<Int, Double>>> {
        val keep = dots.indices.toMutableList()
        val dropped = mutableListOf<Pair<Int, Double>>()
        val centres = centreDots(layout).toSet()
        val maxDropped = max(MAX_DROPPED, dots.size / 3)
        while (keep.size > BASIC_MIN_DOTS && dropped.size < maxDropped) {
            val kept = keep.map { dots[it] }
            val ku = keep.map { u[it] }
            val kt = keep.map { t[it] }
            val mode = basicChoose(ku, kt, kept, layout, limits)
            val errors = norms(basicLoo(ku, kt, kept, layout, limits, mode))
            val spareCentre = kept.count { it in centres } > 1
            val candidates = kept.indices.filter { (spareCentre || kept[it] !in centres) && errors[it].isFinite() }
            if (candidates.isEmpty()) break
            val worst = firstMax(candidates) { errors[it] }
            val rest = errors.filterIndexed { i, e -> i != worst && e.isFinite() }
            if (rest.isEmpty()) break
            val limit = max(OUTLIER_MIN_DEG, OUTLIER_RATIO * median(rest))
            if (errors[worst] <= limit) break
            dropped += Pair(kept[worst], errors[worst])
            keep.removeAt(worst)
        }
        return Pair(keep, dropped)
    }

    private fun nullHeldoutDeg(t: List<DoubleArray>, dots: List<Int>, layout: List<DoubleArray>): Double =
        dots.indices.map { i ->
            val others = dots.filterIndexed { j, _ -> j != i }
            val ot = t.filterIndexed { j, _ -> j != i }
            val weights = basicWeights(others, layout)
            val guess = d(
                average(DoubleArray(ot.size) { ot[it][0] }, weights),
                average(DoubleArray(ot.size) { ot[it][1] }, weights),
            )
            val e = errorDeg(guess, t[i])
            hypot(e[0], e[1])
        }.average()

    private fun fitBasic(
        medians: Map<Int, DoubleArray>, tangents: List<DoubleArray>, layout: List<DoubleArray>,
        result: Result,
    ): Pair<Fit, Map<Int, DoubleArray>>? {
        val limits = MODEL_RANGE
        var dots = medians.keys.sorted()
        result.dotsUsed = dots.size
        if (dots.size < BASIC_MIN_DOTS) {
            result.reason = "too_few_dots"
            return null
        }
        var u = dots.map { gazeToTangents(medians[it]!![0], medians[it]!![1], limits) }
        var t = dots.map { tangents[it] }
        val (keep, dropped) = basicDropOutliers(u, t, dots, layout, limits)
        dots = keep.map { dots[it] }
        u = keep.map { u[it] }
        t = keep.map { t[it] }
        result.dropped = dropped
        result.dotsUsed = dots.size
        val mode = basicChoose(u, t, dots, layout, limits)
        val params = basicSolve(u, t, dots, layout, mode, limits)
        val heldout = norms(basicLoo(u, t, dots, layout, limits, null)).filter { it.isFinite() }
        if (heldout.isEmpty()) {
            result.reason = "degenerate"
            return null
        }
        result.heldoutMean = heldout.average()
        result.heldoutWorst = heldout.max()
        result.fitError = dots.indices.map { val e = basicError(params, u[it], t[it]); hypot(e[0], e[1]) }.average()
        val none = nullHeldoutDeg(t, dots, layout)
        if (result.heldoutMean!! > min(BASIC_MAX_HELDOUT_DEG, BASIC_SIGNAL_RATIO * none)) {
            result.reason = "inconsistent"
            return null
        }
        val fit = basicTransform(params, limits)
        if (!newFitIsSane(fit.w, fit.b)) {
            result.reason = "degenerate"
            return null
        }
        return Pair(fit, dots.associateWith { medians[it]!! })
    }

    private fun applyFit(
        current: Fit?, medians: Map<Int, DoubleArray>, tangents: List<DoubleArray>,
        result: Result, outcome: String,
    ) {
        val currentMean = medians.keys.sorted().map {
            val e = errorDeg(currentGazeTangents(current, medians[it]!![0], medians[it]!![1]), tangents[it])
            hypot(e[0], e[1])
        }.average()
        if (currentMean.isFinite()) result.currentMean = currentMean
        result.outcome = outcome
    }

    fun fitEye(
        samples: Map<Int, List<DoubleArray>>, unrested: List<Int>, current: Fit?, range: DoubleArray?,
        layout: List<DoubleArray> = DOTS,
    ): Pair<Result, Fit?> {
        val tangents = dotTangents(range, layout)
        val captured = dotMedians(samples, layout.size)
        var result = Result(layout.size).apply { dotsUsed = captured.size }
        val full = fullFit(captured, unrested, tangents, layout, result)
        if (full != null) {
            applyFit(current, full.second, tangents, result, APPLIED)
            return Pair(result, full.first)
        }
        val basic = Result(layout.size).apply {
            fullFit = result.reason
            this.unrested = unrested.filter { it in captured }
        }
        val fit = fitBasic(captured, tangents, layout, basic)
        if (fit != null) {
            applyFit(current, fit.second, tangents, basic, APPLIED_BASIC)
            basic.unrested = basic.unrested.filter { it in fit.second }
            return Pair(basic, fit.first)
        }
        return Pair(result, null)
    }

    fun median(values: List<Double>): Double {
        val sorted = values.sorted()
        val mid = sorted.size / 2
        return if (sorted.size % 2 == 1) sorted[mid] else (sorted[mid - 1] + sorted[mid]) / 2.0
    }

    private fun firstMax(candidates: List<Int>, value: (Int) -> Double): Int {
        var best = candidates[0]
        for (c in candidates) if (value(c) > value(best)) best = c
        return best
    }
}

object Linear {
    class Svd(val u: Array<DoubleArray>, val s: DoubleArray, val v: Array<DoubleArray>)

    fun svd(a: Array<DoubleArray>): Svd {
        val m = a.size
        val n = a[0].size
        val u = Array(m) { a[it].copyOf() }
        val v = Array(n) { i -> DoubleArray(n) { if (it == i) 1.0 else 0.0 } }
        for (sweep in 0 until 60) {
            var rotated = false
            for (p in 0 until n - 1) for (q in p + 1 until n) {
                var alpha = 0.0
                var beta = 0.0
                var gamma = 0.0
                for (k in 0 until m) {
                    alpha += u[k][p] * u[k][p]
                    beta += u[k][q] * u[k][q]
                    gamma += u[k][p] * u[k][q]
                }
                if (abs(gamma) <= 1e-15 * sqrt(alpha * beta) || gamma == 0.0) continue
                rotated = true
                val zeta = (beta - alpha) / (2.0 * gamma)
                val t = (if (zeta >= 0.0) 1.0 else -1.0) / (abs(zeta) + sqrt(1.0 + zeta * zeta))
                val c = 1.0 / sqrt(1.0 + t * t)
                val s = c * t
                for (k in 0 until m) {
                    val up = u[k][p]
                    u[k][p] = c * up - s * u[k][q]
                    u[k][q] = s * up + c * u[k][q]
                }
                for (k in 0 until n) {
                    val vp = v[k][p]
                    v[k][p] = c * vp - s * v[k][q]
                    v[k][q] = s * vp + c * v[k][q]
                }
            }
            if (!rotated) break
        }
        val norms = DoubleArray(n) { j -> sqrt((0 until m).sumOf { u[it][j] * u[it][j] }) }
        val order = (0 until n).sortedByDescending { norms[it] }
        val us = Array(m) { r -> DoubleArray(n) { j -> if (norms[order[j]] > 0.0) u[r][order[j]] / norms[order[j]] else 0.0 } }
        val vs = Array(n) { r -> DoubleArray(n) { j -> v[r][order[j]] } }
        return Svd(us, DoubleArray(n) { norms[order[it]] }, vs)
    }

    fun lstsq(a: Array<DoubleArray>, y: DoubleArray): DoubleArray {
        val m = a.size
        val n = a[0].size
        val svd = svd(a)
        val cutoff = Math.ulp(1.0) * max(m, n) * svd.s[0]
        val x = DoubleArray(n)
        for (j in 0 until n) {
            if (svd.s[j] <= cutoff) continue
            var dot = 0.0
            for (k in 0 until m) dot += svd.u[k][j] * y[k]
            for (i in 0 until n) x[i] += svd.v[i][j] * dot / svd.s[j]
        }
        return x
    }
}
