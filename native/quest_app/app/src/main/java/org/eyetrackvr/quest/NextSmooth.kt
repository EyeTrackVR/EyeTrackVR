package org.eyetrackvr.quest

import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sqrt

/**
 * The gaze half of eyetrackapp/next_smooth.py (Snap, BlinkGate and Smoother
 * called with gaze_only=True, which is how next_stereo_model.py uses it): a
 * slow low-pass inside the noise band, following at once on a real move, and
 * holding through blinks. No Android in here; app/src/test compares it with
 * the Python.
 */
class Snap(
    private val tau: Double, private val d0: Double, private val d1: Double,
    private val lead: Double = 0.0,
) {
    var s: DoubleArray? = null
        private set
    private var v = DoubleArray(2)
    private val hist = ArrayDeque<Pair<Double, DoubleArray>>()
    private var tMove = -1e9

    fun step(t: Double, x: DoubleArray, dt: Double, trust: Double = 1.0): DoubleArray {
        val state = s
        if (state == null) {
            v = DoubleArray(2)
            push(t, x)
            return x.copyOf().also { s = it }
        }
        if (trust <= 0) {
            // Frozen: keep the state, forget pending samples and the drift rate.
            hist.clear()
            v = DoubleArray(2)
            return state
        }
        val ex = x[0] - state[0]
        val ey = x[1] - state[1]
        var m = sqrt(ex * ex + ey * ey)
        var seen = false
        val last = hist.lastOrNull()?.first
        for ((tp, xp) in hist) {
            if (t - tp <= PERSIST_S + 1e-9 || (tp == last && t - tp <= 0.1)) {
                val px = xp[0] - state[0]
                val py = xp[1] - state[1]
                seen = true
                m = if (px * ex + py * ey > 0) min(m, sqrt(px * px + py * py)) else 0.0
            }
        }
        if (!seen) m = min(m, d0) // nothing to confirm against yet
        push(t, x)
        var u = min(max((m - d0) / (d1 - d0), 0.0), 1.0)
        u = u * u * (3 - 2 * u)
        val aSlow = 1 - exp(-dt / tau)
        var a = aSlow + (1 - aSlow) * u
        if (u >= 1) tMove = t
        if (t - tMove < FOLLOW_S) a = max(a, 1 - exp(-dt / TAU_FAST))
        a *= trust
        val next = DoubleArray(2)
        val av = 1 - exp(-dt / 0.15)
        for (i in 0..1) {
            // Slow drift (pursuit) is led by its own rate so the low-pass does not trail it.
            val led = lead * v[i] * dt * (1 - u)
            next[i] = state[i] + led + a * (x[i] - state[i] - led)
            v[i] = (1 - u) * (v[i] + av * ((next[i] - state[i]) / max(dt, 1e-4) - v[i]))
        }
        s = next
        return next
    }

    private fun push(t: Double, x: DoubleArray) {
        hist.addLast(Pair(t, x.copyOf()))
        while (hist.size > 8) hist.removeFirst()
    }

    private companion object {
        const val PERSIST_S = 0.02
        const val FOLLOW_S = 0.08
        const val TAU_FAST = 0.012
    }
}

/** 1 while an eye's gaze can be trusted, 0 through a blink or a closed eye. */
class BlinkGate {
    private var lid = Double.NaN
    private var ref = 0.0
    private var held = false
    private var tStill = Double.NaN

    fun step(t: Double, lidNow: Double, dt: Double): Double {
        if (lid.isNaN()) {
            lid = lidNow
            ref = lidNow
            return 1.0
        }
        val rate = (lidNow - lid) / max(dt, 1e-4)
        lid = lidNow
        if (!held) {
            if (rate < -DROP_RATE || lidNow < CLOSED) {
                held = true
                tStill = Double.NaN
            } else {
                ref += (1 - exp(-dt / 0.5)) * (lidNow - ref) // the open level drifts slowly
                return 1.0
            }
        }
        // Held: wait for a lid that is open and no longer moving.
        if (abs(rate) > STILL_RATE || lidNow < CLOSED) {
            tStill = Double.NaN
            return 0.0
        }
        if (tStill.isNaN()) tStill = t
        val back = lidNow >= max(CLOSED + 0.15, BACK * ref)
        if ((back && t - tStill >= RELEASE_S) || t - tStill >= SETTLE_S) {
            // Second case: the lid settled somewhere new (a squint), not a blink.
            held = false
            ref = lidNow
            return 1.0
        }
        return 0.0
    }

    private companion object {
        const val DROP_RATE = 3.5
        const val CLOSED = 0.18
        const val BACK = 0.7
        const val STILL_RATE = 4.0
        const val RELEASE_S = 0.05
        const val SETTLE_S = 0.2
    }
}

/**
 * Smoother(...)(t, raw12, valid_l, valid_r, gaze_only=True)[6:8]. [raw] is the
 * model's 12 outputs in its own order, gaze Y already in the app's sign.
 */
class GazeSmoother {
    private val both = Snap(0.08, 0.02, 0.05, lead = 0.8) // GAZE_BAND, GAZE_LEAD
    private val gates = arrayOf(BlinkGate(), BlinkGate())
    private var t = Double.NaN
    private var out = DoubleArray(2)
    private val off = arrayOf(DoubleArray(2), DoubleArray(2)) // left, right
    private var bump = DoubleArray(2)
    private var src = UNSET
    private var tSrc = 0.0
    private val tShut = doubleArrayOf(Double.NaN, Double.NaN)

    fun filter(now: Double, raw: DoubleArray, validLeft: Boolean, validRight: Boolean): DoubleArray {
        if (t.isNaN()) t = now - 1.0 / 60
        val dt = min(max(now - t, 1e-4), 0.25)
        t = now
        val valid = booleanArrayOf(validLeft, validRight)
        val trust = doubleArrayOf(1.0, 1.0)
        for (e in 0..1) if (valid[e]) trust[e] = gates[e].step(now, raw[1 + 3 * e], dt)
        // Fused gaze reads both eyes while both are open, and holds through a
        // blink. An eye that stays shut while the other is open is a wink: after
        // WINK_S it counts as absent and gaze follows the open eye.
        val open = BooleanArray(2) { valid[it] && trust[it] > 0 }
        for (e in 0..1) {
            if (open[e] || !valid[e]) tShut[e] = Double.NaN else if (tShut[e].isNaN()) tShut[e] = now
        }
        val gone = BooleanArray(2) { !valid[it] || (!tShut[it].isNaN() && now - tShut[it] > WINK_S) }
        val source = when {
            open[0] && open[1] -> BOTH
            open[0] && gone[1] -> 0
            open[1] && gone[0] -> 1
            else -> NONE
        }
        if (source == NONE) {
            if (validLeft || validRight) out = both.step(now, doubleArrayOf(raw[6], raw[7]), dt, 0.0).copyOf()
            return out
        }
        val x: DoubleArray
        if (source == BOTH) {
            x = doubleArrayOf(raw[6], raw[7])
            val k = 1 - exp(-dt / 1.0)
            for (e in 0..1) for (i in 0..1) off[e][i] += k * (raw[6 + i] - raw[8 + 2 * e + i] - off[e][i])
        } else {
            x = doubleArrayOf(raw[8 + 2 * source] + off[source][0], raw[9 + 2 * source] + off[source][1])
        }
        // A short gap is bridged by the remaining eye's changes alone; a long
        // one slides onto that eye's own reading. Two eyes win back fast.
        if (source == BOTH) {
            val f = exp(-dt / 0.08)
            bump = doubleArrayOf(bump[0] * f, bump[1] * f)
        } else if (now - tSrc > 0.12) {
            val f = exp(-dt / 0.5)
            bump = doubleArrayOf(bump[0] * f, bump[1] * f)
        }
        val state = both.s
        if (src != UNSET && source != src && state != null) {
            bump = doubleArrayOf(state[0] - x[0], state[1] - x[1])
            tSrc = now
        }
        src = source
        out = both.step(now, doubleArrayOf(x[0] + bump[0], x[1] + bump[1]), dt).copyOf()
        return out
    }

    private companion object {
        const val WINK_S = 0.25
        const val BOTH = 2
        const val NONE = -1
        const val UNSET = -2
    }
}
