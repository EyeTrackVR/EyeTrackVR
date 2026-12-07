package org.eyetrackvr.quest

import kotlin.math.PI
import kotlin.math.abs

/** Same step as the desktop app's NEXT filters (next_model.NEXT_FILTER_STEP_S). */
const val FILTER_STEP_S = 1.0 / 120.0

/**
 * One-Euro filter advanced in fixed steps, so the response in time does not
 * depend on the camera rate. A port of one_euro_filter.py's fixed-step mode.
 */
class OneEuro(
    private val size: Int, minCutoff: Double, beta: Double,
    /** Starts at zero at this time, as the desktop's NEXT filter does; null starts on the first value. */
    startNs: Long? = null,
    private val stepS: Double = FILTER_STEP_S,
) {
    val minCutoff = DoubleArray(size) { minCutoff }
    val beta = DoubleArray(size) { beta }
    private val x = DoubleArray(size)
    private val dx = DoubleArray(size)
    private val outX = DoubleArray(size)
    private val outDx = DoubleArray(size)
    private var lastNs = startNs ?: 0L
    private var pendingS = 0.0
    private var primed = startNs != null

    private fun alpha(dt: Double, cutoff: Double): Double {
        val r = 2 * PI * cutoff * dt
        return r / (r + 1)
    }

    private fun step(input: FloatArray, dt: Double, toX: DoubleArray, toDx: DoubleArray) {
        val aD = alpha(dt, 1.0)
        for (i in 0 until size) {
            val rate = (input[i] - x[i]) / dt
            val dHat = aD * rate + (1 - aD) * dx[i]
            val a = alpha(dt, minCutoff[i] + beta[i] * abs(dHat))
            toX[i] = a * input[i] + (1 - a) * x[i]
            toDx[i] = dHat
        }
    }

    /** Filters [values] in place. */
    fun filter(values: FloatArray, nowNs: Long) {
        if (!primed) {
            primed = true
            lastNs = nowNs
            pendingS = 0.0
            for (i in 0 until size) {
                x[i] = values[i].toDouble()
                dx[i] = 0.0
            }
            return
        }
        pendingS += ((nowNs - lastNs).coerceAtLeast(0L)) / 1e9
        lastNs = nowNs
        var steps = (pendingS / stepS).toInt()
        if (steps > MAX_CATCHUP_STEPS) {
            steps = MAX_CATCHUP_STEPS
            pendingS = steps * stepS
        }
        repeat(steps) { step(values, stepS, x, dx) }
        pendingS -= steps * stepS
        if (pendingS > 1e-9) {
            // The leftover fraction shapes this output only; the stored state keeps whole steps.
            step(values, pendingS, outX, outDx)
            for (i in 0 until size) values[i] = outX[i].toFloat()
        } else {
            for (i in 0 until size) values[i] = x[i].toFloat()
        }
    }

    private companion object {
        const val MAX_CATCHUP_STEPS = 32
    }
}

/** Causal running median over a span of time (next_model.TimedMedian). */
class TimedMedian(private val samples: Int, stepS: Double = FILTER_STEP_S) {
    private val spanNs = ((samples - 0.5) * stepS * 1e9).toLong()
    private val minSamples = minOf(3, samples)
    private val times = ArrayDeque<Long>()
    private val values = ArrayDeque<Float>()

    fun filter(value: Float, nowNs: Long): Float {
        times.addLast(nowNs)
        values.addLast(value)
        while (values.size > samples) {
            times.removeFirst()
            values.removeFirst()
        }
        while (values.size > minSamples && nowNs - times.first() > spanNs) {
            times.removeFirst()
            values.removeFirst()
        }
        return median(values)
    }
}

fun median(values: Collection<Float>): Float {
    if (values.isEmpty()) return Float.NaN
    val sorted = values.sorted()
    val n = sorted.size
    return if (n % 2 == 1) sorted[n / 2] else (sorted[n / 2 - 1] + sorted[n / 2]) / 2f
}
