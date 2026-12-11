package org.eyetrackvr.quest

import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.util.Base64
import java.util.zip.CRC32
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.sqrt
import kotlin.math.tanh

/**
 * The session gaze refinement of eyetrackapp/next_refinement.py: fitted after
 * Smart Calib on the passes of the same run, it corrects the model's gaze from
 * the model's own features before anything else reads it. Each function names
 * its Python original. No Android in here; app/src/test compares it with the
 * Python.
 *
 * Per gaze slot (the shared gaze, each eye's own) the correction in pre-tanh
 * space is  delta = z A + b + ((f - mu) / sd) U,  with z and the feature term
 * held to what they spanned during the calibration. Only this closed-form part
 * (the desktop's L1) is fitted here; the desktop's trained spatial adapter (L3)
 * is not.
 */
object GazeRefine {
    const val Z_CLIP = 0.999
    const val MAX_DZ = 0.6 // MAX_GAZE_DZ
    const val HOLD_MARGIN = 0.1
    const val KEEP_IF_BELOW = 0.95
    const val MIN_TARGETS = 5
    const val MIN_FRAMES_PER_TARGET = 3
    const val MIN_LID = 0.3 // GAZE_MIN_LID

    /** The most passes of one dot the fit reads, evenly spread: the fit's time grows with their cube. */
    const val MAX_FRAMES_PER_DOT = 24

    /** RIDGE_ALPHAS. */
    val ALPHAS = DoubleArray(11) { 10.0.pow(-3.0 + 0.5 * it) }

    const val FUSED = 0
    const val MONO_L = 1
    const val MONO_R = 2

    /** GAZE_SLOTS; slot s is columns 6 + 2 s and the next of a pass. */
    val SLOT_NAMES = arrayOf("fused", "mono_l", "mono_r")

    const val NONE = "none"
    const val L1 = "l1"

    private val Z_MAX = preTanh(Z_CLIP)

    /** pre_tanh: atanh of a model gaze, finite for a saturated one. */
    fun preTanh(y: Double): Double {
        val x = y.coerceIn(-Z_CLIP, Z_CLIP)
        return 0.5 * Math.log1p(2.0 * x / (1.0 - x))
    }

    /** model_key: what a stored refinement is bound to. */
    fun modelKey(name: String): String =
        MessageDigest.getInstance("SHA-256").digest(name.toByteArray(Charsets.UTF_8)).take(8).joinToString("") { "%02x".format(it) }

    /**
     * PassRecord: one pass as the model gave it. [vec] is its 12 outputs with
     * gaze up positive, [feat] each eye's features (left, then right).
     */
    class Record(val t: Double, val vec: DoubleArray, val feat: FloatArray, val validL: Boolean, val validR: Boolean) {
        fun lid(eye: Int): Double = vec[1 + 3 * eye]
        fun valid(eye: Int): Boolean = if (eye == 0) validL else validR
    }

    /** At most [most] of [frames], evenly spread. */
    fun <T> thin(frames: List<T>, most: Int = MAX_FRAMES_PER_DOT): List<T> {
        if (frames.size <= most) return frames
        return List(most) { frames[(it.toLong() * (frames.size - 1) / (most - 1)).toInt()] }
    }

    // ── The correction of one slot ───────────────────────────────────────────

    /**
     * ResidualAdapter. [a] is 2 x 2 and [u] d x 2, both row by row; the ranges
     * are low x, low y, high x, high y.
     */
    class Adapter(
        val a: DoubleArray,
        val b: DoubleArray,
        val u: DoubleArray,
        val mu: DoubleArray,
        val sd: DoubleArray,
        val maxDelta: Double = MAX_DZ,
        val xRange: DoubleArray? = null,
        val fRange: DoubleArray? = null,
    ) {
        val featDim: Int get() = mu.size

        /** delta, for the features [feat] holds from [offset] on. */
        fun delta(zx: Double, zy: Double, feat: FloatArray, offset: Int): DoubleArray {
            var tx = 0.0
            var ty = 0.0
            for (i in mu.indices) {
                val f = (feat[offset + i] - mu[i]) / sd[i]
                tx += f * u[2 * i]
                ty += f * u[2 * i + 1]
            }
            var x = zx
            var y = zy
            if (fRange != null) {
                tx = clip(tx, fRange[0], fRange[2])
                ty = clip(ty, fRange[1], fRange[3])
            }
            if (xRange != null) {
                x = clip(x, xRange[0], xRange[2])
                y = clip(y, xRange[1], xRange[3])
            }
            val out = doubleArrayOf(b[0] + tx + x * a[0] + y * a[2], b[1] + ty + x * a[1] + y * a[3])
            for (c in 0..1) out[c] = if (out[c].isFinite()) clip(out[c], -maxDelta, maxDelta) else 0.0
            return out
        }
    }

    /** np.clip: a NaN stays one, and the upper bound wins over a lower one above it. */
    private fun clip(v: Double, low: Double, high: Double): Double = if (v.isNaN()) v else min(max(v, low), high)

    /** FitReport. */
    class Report(var kind: String, var lotoNone: Double) {
        var lotoL1: Double? = null
        var alpha: Double? = null
        var frames = 0
        var targets = 0
    }

    // ── The stored state ─────────────────────────────────────────────────────

    /** GazeRefinement: the adapters of the three slots (null where none was kept). */
    class State(val model: String, val featDim: Int, val slots: Array<Adapter?>) {
        /**
         * apply: refines the gaze of a 12-vector (gaze up positive) in place.
         * With one eye absent the shared gaze is that of the present eye (the
         * model's own routing), so it takes that eye's adapter.
         */
        fun apply(vec: DoubleArray, feat: FloatArray, validL: Boolean, validR: Boolean) {
            if (vec.size < 8) return
            val d = feat.size / 2
            when {
                validL && validR -> refine(vec, 6, FUSED, feat, 0, 2 * d)
                validL -> refine(vec, 6, MONO_L, feat, 0, d)
                validR -> refine(vec, 6, MONO_R, feat, d, d)
            }
            if (vec.size >= 12) {
                if (validL) refine(vec, 8, MONO_L, feat, 0, d)
                if (validR) refine(vec, 10, MONO_R, feat, d, d)
            }
        }

        private fun refine(vec: DoubleArray, col: Int, slot: Int, feat: FloatArray, offset: Int, length: Int) {
            val adapter = slots[slot] ?: return
            if (adapter.featDim != length) return
            val zx = preTanh(vec[col])
            val zy = preTanh(vec[col + 1])
            val delta = adapter.delta(zx, zy, feat, offset)
            vec[col] = step(zx, delta[0])
            vec[col + 1] = step(zy, delta[1])
        }

        private fun step(z: Double, delta: Double): Double {
            val step = clip((z + delta) - z, -MAX_DZ, MAX_DZ)
            return tanh(clip(z + step, -Z_MAX, Z_MAX))
        }

        /** to_payload: the desktop's compact binary form (version 3), base64. */
        fun toPayload(): String {
            val out = java.io.ByteArrayOutputStream()
            val kept = slots.indices.filter { slots[it] != null }
            val header = ByteBuffer.allocate(HEADER_BYTES).order(ByteOrder.LITTLE_ENDIAN)
            header.put(MAGIC).put(PAYLOAD_VERSION.toByte())
            for (i in 0 until 8) header.put(model.substring(2 * i, 2 * i + 2).toInt(16).toByte())
            header.putShort(featDim.toShort()).putShort(0).putShort(0).putShort(0).put(kept.size.toByte())
            out.write(header.array())
            for (slot in kept) {
                val l1 = slots[slot]!!
                out.write(byteArrayOf(slot.toByte(), 1, 0))
                put(out, l1.a, 2, 2)
                put(out, l1.b, 2)
                put(out, l1.u, l1.featDim, 2)
                put(out, l1.mu, l1.featDim)
                put(out, l1.sd, l1.featDim)
                put(out, doubleArrayOf(l1.maxDelta), 1)
                for (range in arrayOf(l1.xRange, l1.fRange)) {
                    if (range == null) put(out, DoubleArray(0), 0, 2) else put(out, range, 2, 2)
                }
            }
            val body = out.toByteArray()
            val crc = CRC32().apply { update(body) }.value
            val all = ByteBuffer.allocate(body.size + 4).order(ByteOrder.LITTLE_ENDIAN).put(body).putInt(crc.toInt())
            return Base64.getEncoder().encodeToString(all.array())
        }

        companion object {
            private val MAGIC = "NXR".toByteArray(Charsets.US_ASCII)
            private const val PAYLOAD_VERSION = 3
            private const val HEADER_BYTES = 21
            private const val DAMAGED = "damaged gaze refinement"

            /** _put: float16 for a large matrix that fits, float32 otherwise. */
            private fun put(out: java.io.ByteArrayOutputStream, values: DoubleArray, vararg shape: Int) {
                val floats = FloatArray(values.size) { values[it].toFloat() }
                var largest = 0f
                var ordered = true
                for (v in floats) {
                    if (v.isNaN()) ordered = false
                    largest = max(largest, abs(v))
                }
                val half = shape.size == 2 && floats.size >= 256 && ordered && largest < 6e4f
                val buffer = ByteBuffer.allocate(2 + 2 * shape.size + floats.size * (if (half) 2 else 4)).order(ByteOrder.LITTLE_ENDIAN)
                buffer.put((if (half) 1 else 0).toByte()).put(shape.size.toByte())
                for (s in shape) buffer.putShort(s.toShort())
                for (v in floats) if (half) buffer.putShort(toHalf(v)) else buffer.putFloat(v)
                out.write(buffer.array())
            }

            /** _take: one array and its shape. */
            private fun take(buffer: ByteBuffer): Pair<DoubleArray, IntArray> {
                require(buffer.remaining() >= 2) { DAMAGED }
                val half = buffer.get().toInt() and 0xFF
                val ndim = buffer.get().toInt() and 0xFF
                require(half <= 1 && buffer.remaining() >= 2 * ndim) { DAMAGED }
                val shape = IntArray(ndim) { buffer.short.toInt() and 0xFFFF }
                val count = shape.fold(1L) { acc, s -> acc * s }
                require(count * (if (half == 1) 2 else 4) <= buffer.remaining()) { DAMAGED }
                val values = DoubleArray(count.toInt()) {
                    (if (half == 1) fromHalf(buffer.short.toInt() and 0xFFFF) else buffer.float).toDouble()
                }
                require(values.all { it.isFinite() }) { DAMAGED }
                return Pair(values, shape)
            }

            private fun range(read: Pair<DoubleArray, IntArray>): DoubleArray? {
                val (r, shape) = read
                if (r.isEmpty()) return null
                require(shape.contentEquals(intArrayOf(2, 2)) && r[0] <= r[2] && r[1] <= r[3]) { DAMAGED }
                return r
            }

            /** from_payload. Throws IllegalArgumentException for anything else than a whole version 3 payload. */
            fun fromPayload(text: String): State {
                val all = Base64.getDecoder().decode(text)
                require(all.size >= HEADER_BYTES + 4) { DAMAGED }
                val stored = ByteBuffer.wrap(all, all.size - 4, 4).order(ByteOrder.LITTLE_ENDIAN).int
                require(stored == CRC32().apply { update(all, 0, all.size - 4) }.value.toInt()) { DAMAGED }
                val buffer = ByteBuffer.wrap(all, 0, all.size - 4).order(ByteOrder.LITTLE_ENDIAN)
                val magic = ByteArray(3).also { buffer.get(it) }
                val version = buffer.get().toInt()
                require(magic.contentEquals(MAGIC) && version == PAYLOAD_VERSION) { "unknown gaze refinement format" }
                val key = ByteArray(8).also { buffer.get(it) }.joinToString("") { "%02x".format(it) }
                val featDim = buffer.short.toInt() and 0xFFFF
                repeat(3) { buffer.short } // the tap shape of the spatial adapters
                val count = buffer.get().toInt() and 0xFF
                val slots = arrayOfNulls<Adapter>(SLOT_NAMES.size)
                repeat(count) {
                    require(buffer.remaining() >= 3) { DAMAGED }
                    val index = buffer.get().toInt() and 0xFF
                    val flags = buffer.get().toInt()
                    buffer.get() // the spatial adapter's grid
                    require(index < slots.size) { DAMAGED }
                    if (flags and 1 != 0) {
                        val (a, aShape) = take(buffer)
                        val (b, _) = take(buffer)
                        val (u, uShape) = take(buffer)
                        val (mu, _) = take(buffer)
                        val (sd, _) = take(buffer)
                        val (maxDelta, _) = take(buffer)
                        val xRange = range(take(buffer))
                        val fRange = range(take(buffer))
                        val d = mu.size
                        require(
                            aShape.contentEquals(intArrayOf(2, 2)) && b.size == 2 && uShape.contentEquals(intArrayOf(d, 2)) &&
                                sd.size == d && maxDelta.size == 1
                        ) { DAMAGED }
                        slots[index] = Adapter(a, b, u, mu, sd, maxDelta[0], xRange, fRange)
                    }
                    // A desktop payload may carry a spatial adapter: read past it.
                    if (flags and 2 != 0) repeat(9) { take(buffer) }
                }
                require(!buffer.hasRemaining()) { DAMAGED }
                return State(key, featDim, slots)
            }

            /** IEEE half precision from a float, to nearest, ties to even (numpy's float16). */
            fun toHalf(value: Float): Short {
                val bits = value.toRawBits()
                val sign = bits ushr 31
                var e = (bits ushr 23) and 0xFF
                var m = bits and 0x7FFFFF
                var outE = 0
                var outM = 0
                if (e == 0xFF) {
                    outE = 0x1F
                    outM = if (m != 0) 0x200 else 0
                } else {
                    e = e - 127 + 15
                    if (e >= 0x1F) {
                        outE = 0x1F
                    } else if (e <= 0) {
                        if (e >= -10) {
                            m = m or 0x800000
                            val shift = 14 - e
                            outM = m shr shift
                            if ((m and ((1 shl shift) - 1)) + (outM and 1) > (1 shl (shift - 1))) outM++
                        }
                    } else {
                        outE = e
                        outM = m shr 13
                        if ((m and 0x1FFF) + (outM and 1) > 0x1000) outM++
                    }
                }
                // A mantissa rounded up past its ten bits carries into the exponent.
                return ((sign shl 15) or ((outE shl 10) + outM)).toShort()
            }

            fun fromHalf(bits: Int): Float {
                val e = (bits ushr 10) and 0x1F
                val m = bits and 0x3FF
                val magnitude = when (e) {
                    0 -> Math.scalb(m.toFloat(), -24)
                    0x1F -> if (m == 0) Float.POSITIVE_INFINITY else Float.NaN
                    else -> Math.scalb((m or 0x400).toFloat(), e - 25)
                }
                return if (bits and 0x8000 != 0) -magnitude else magnitude
            }
        }
    }

    // ── Where each dot should read ───────────────────────────────────────────

    /**
     * invert_mapping: the raw gaze that [toTangents] maps onto [target], by
     * damped Gauss-Newton from [start]. Null when it does not get there inside
     * the model's range.
     */
    fun invertMapping(toTangents: (Double, Double) -> DoubleArray, target: DoubleArray, start: DoubleArray): DoubleArray? {
        val p = doubleArrayOf(start[0].coerceIn(-0.98, 0.98), start[1].coerceIn(-0.98, 0.98))
        val h = 1e-4
        repeat(30) {
            val f0 = toTangents(p[0], p[1])
            val r = doubleArrayOf(f0[0] - target[0], f0[1] - target[1])
            if (!r[0].isFinite() || !r[1].isFinite()) return null
            if (max(abs(r[0]), abs(r[1])) < 1e-5) return p
            val fx = toTangents(p[0] + h, p[1])
            val fy = toTangents(p[0], p[1] + h)
            val j = arrayOf(
                doubleArrayOf((fx[0] - f0[0]) / h + 1e-9, (fy[0] - f0[0]) / h),
                doubleArrayOf((fx[1] - f0[1]) / h, (fy[1] - f0[1]) / h + 1e-9),
            )
            val step = runCatching { solve(j, arrayOf(doubleArrayOf(r[0]), doubleArrayOf(r[1]))) }.getOrNull() ?: return null
            for (i in 0..1) p[i] = clip(p[i] - clip(step[i][0], -0.25, 0.25), -0.98, 0.98)
        }
        val f0 = toTangents(p[0], p[1])
        return if (max(abs(f0[0] - target[0]), abs(f0[1] - target[1])) < 1e-3) p else null
    }

    /**
     * The targets of fit_session_gaze_refinement for the shared gaze: per dot,
     * the raw gaze that the Smart Calib mapping now in use ([sources], one per
     * calibrated eye) reads as that dot, so refined gaze goes through that
     * mapping as raw gaze did.
     */
    fun targets(
        dotFrames: Map<Int, List<Record>>, tangents: List<DoubleArray>, sources: List<SmartCal.Fit>, limits: SmartCal.Limits,
    ): Map<Int, DoubleArray> {
        val targets = LinkedHashMap<Int, DoubleArray>()
        if (sources.isEmpty()) return targets
        for (dot in dotFrames.keys.sorted()) {
            if (dot !in tangents.indices) continue
            val open = dotFrames.getValue(dot).filter { it.vec.size >= 8 && min(it.lid(0), it.lid(1)) >= MIN_LID }
            if (open.isEmpty()) continue
            val start = doubleArrayOf(SmartCal.median(open.map { it.vec[6] }), SmartCal.median(open.map { it.vec[7] }))
            val found = sources.mapNotNull { fit ->
                invertMapping({ x, y -> SmartCal.currentGazeTangents(fit, x, y, limits) }, tangents[dot], start)
            }
            if (found.isNotEmpty()) targets[dot] = doubleArrayOf(found.sumOf { it[0] } / found.size, found.sumOf { it[1] } / found.size)
        }
        return targets
    }

    // ── The fit ──────────────────────────────────────────────────────────────

    /**
     * fit_gaze_refinement: the three slots from each dot's passes and target.
     * Returns the state as it is stored (null when no slot was worth keeping)
     * and each slot's report.
     */
    fun fit(dotFrames: Map<Int, List<Record>>, dotTargets: Map<Int, DoubleArray>, model: String, featDim: Int): Pair<State?, List<Report>> {
        // Dots shown at the same place (the layout repeats the centre) are one
        // target: a held-out target is then never also a training one.
        val places = LinkedHashMap<Pair<Long, Long>, Int>()
        fun place(target: DoubleArray) = Pair(Math.rint(target[0] * 1e6).toLong(), Math.rint(target[1] * 1e6).toLong())
        val dots = dotFrames.keys.sorted().filter { dotTargets[it] != null }
        for (dot in dots) places.getOrPut(place(dotTargets.getValue(dot))) { places.size }

        val slots = arrayOfNulls<Adapter>(SLOT_NAMES.size)
        val reports = ArrayList<Report>()
        for (slot in SLOT_NAMES.indices) {
            val eyes = if (slot == FUSED) intArrayOf(0, 1) else intArrayOf(slot - 1)
            val col = 6 + 2 * slot
            val z = ArrayList<DoubleArray>()
            val residual = ArrayList<DoubleArray>()
            val groups = ArrayList<Int>()
            val features = ArrayList<DoubleArray>()
            for (dot in dots) {
                val target = dotTargets.getValue(dot)
                // _slot_data: a pass counts when the slot's eyes were seen and open.
                val frames = dotFrames.getValue(dot).filter { fr ->
                    fr.vec.size >= col + 2 && fr.feat.size == 2 * featDim && eyes.all { fr.valid(it) && fr.lid(it) >= MIN_LID }
                }
                if (frames.size < MIN_FRAMES_PER_TARGET) continue
                val want = doubleArrayOf(preTanh(target[0]), preTanh(target[1]))
                for (fr in frames) {
                    val zf = doubleArrayOf(preTanh(fr.vec[col]), preTanh(fr.vec[col + 1]))
                    val f = DoubleArray(eyes.size * featDim) { fr.feat[eyes[it / featDim] * featDim + it % featDim].toDouble() }
                    if (!zf.all { it.isFinite() } || !want.all { it.isFinite() } || !f.all { it.isFinite() }) continue
                    z += zf
                    residual += doubleArrayOf(want[0] - zf[0], want[1] - zf[1])
                    groups += places.getValue(place(target))
                    features += f
                }
            }
            if (z.isEmpty()) {
                reports += Report(NONE, Double.POSITIVE_INFINITY)
                continue
            }
            val (adapter, report) = fitAdapter(z, residual, groups, features)
            reports += report
            slots[slot] = adapter
        }
        if (slots.all { it == null }) return Pair(null, reports)
        return Pair(State.fromPayload(State(modelKey(model), featDim, slots).toPayload()), reports)
    }

    /**
     * fit_gaze_adapter: the ridge residual  R ~ z A + b + std(f) U  with A and
     * b free, its strength chosen by leaving one dot out at a time, and kept
     * only when that beats leaving the gaze alone. [z] is the pre-tanh model
     * gaze of each pass, [residual] how far it is from where it should be,
     * [groups] its dot and [features] its features.
     */
    fun fitAdapter(
        z: List<DoubleArray>, residual: List<DoubleArray>, groups: List<Int>, features: List<DoubleArray>,
    ): Pair<Adapter?, Report> {
        val n = z.size
        val report = Report(NONE, if (n == 0) Double.POSITIVE_INFINITY else residual.sumOf { abs(it[0]) + abs(it[1]) } / (2.0 * n))
        report.frames = n
        val members = groups.indices.groupBy { groups[it] }.toSortedMap().values.map { it.toIntArray() }
        report.targets = members.size
        val d = if (n == 0) 0 else features[0].size
        if (report.targets < MIN_TARGETS || d == 0) return Pair(null, report)
        report.lotoNone = members.sumOf { k -> k.sumOf { abs(residual[it][0]) + abs(residual[it][1]) } / (2.0 * k.size) } / members.size

        // _L1Kernel: the features standardized over every pass, as their kernel.
        val mu = DoubleArray(d) { j -> features.sumOf { it[j] } / n }
        val sd = DoubleArray(d) { j ->
            val s = sqrt(features.sumOf { (it[j] - mu[j]) * (it[j] - mu[j]) } / n)
            if (s > 1e-6) s else 1.0
        }
        val fs = Array(n) { i -> DoubleArray(d) { j -> (features[i][j] - mu[j]) / sd[j] } }
        val k = Array(n) { DoubleArray(n) }
        for (i in 0 until n) for (j in i until n) {
            var dot = 0.0
            val a = fs[i]
            val b = fs[j]
            for (c in 0 until d) dot += a[c] * b[c]
            k[i][j] = dot
            k[j][i] = dot
        }
        val energy = (0 until n).sumOf { k[it][it] }.let { if (it == 0.0) 1.0 else it / n }

        // The free part: z and a constant. H projects onto it, P solves for it.
        val x0 = Array(n) { doubleArrayOf(z[it][0], z[it][1], 1.0) }
        val svd = Linear.svd(x0)
        val cutoff = 1e-15 * n * svd.s[0]
        val rank = (0 until 3).filter { svd.s[it] > cutoff }
        val ux = Array(n) { i -> DoubleArray(rank.size) { svd.u[i][rank[it]] } }
        fun project(values: Array<DoubleArray>): Array<DoubleArray> { // H @ values
            val inner = Array(rank.size) { r -> DoubleArray(values[0].size) { c -> (0 until n).sumOf { ux[it][r] * values[it][c] } } }
            return Array(n) { i -> DoubleArray(values[0].size) { c -> rank.indices.sumOf { ux[i][it] * inner[it][c] } } }
        }

        // IH K IH, the kernel of what z and the constant do not explain.
        val kt = Array(n) { k[it].copyOf() }
        val hk = project(k)
        for (i in 0 until n) for (j in 0 until n) kt[i][j] -= hk[i][j]
        val right = Array(n) { i -> DoubleArray(rank.size) { r -> (0 until n).sumOf { kt[i][it] * ux[it][r] } } }
        for (i in 0 until n) for (j in 0 until n) kt[i][j] -= rank.indices.sumOf { right[i][it] * ux[j][it] }
        for (i in 0 until n) for (j in i + 1 until n) {
            val mean = 0.5 * (kt[i][j] + kt[j][i])
            kt[i][j] = mean
            kt[j][i] = mean
        }
        val q = kt // its eigenvectors, one per column
        val values = Eigen.symmetric(q)
        for (i in 0 until n) values[i] = max(values[i], 0.0)

        val r = Array(n) { residual[it].copyOf() }
        val hr = project(r)
        val qtr = Array(n) { i -> DoubleArray(2) { c -> (0 until n).sumOf { q[it][i] * r[it][c] } } }

        // loo: each pass's delta from the fit without its own dot, in closed form.
        var best = Double.POSITIVE_INFINITY
        var bestAlpha = ALPHAS[0]
        val w = DoubleArray(n)
        for (alpha in ALPHAS) {
            for (i in 0 until n) w[i] = values[i] / (values[i] + alpha * energy)
            var total = 0.0
            for (group in members) {
                val m = group.size
                val s = Array(m) { DoubleArray(m) }
                val rhs = Array(m) { DoubleArray(2) }
                for (a in 0 until m) {
                    val qa = q[group[a]]
                    for (c in 0..1) {
                        var fitted = hr[group[a]][c]
                        for (i in 0 until n) fitted += qa[i] * w[i] * qtr[i][c]
                        rhs[a][c] = r[group[a]][c] - fitted
                    }
                    for (b in a until m) {
                        val qb = q[group[b]]
                        var smooth = 0.0
                        for (i in 0 until n) smooth += qa[i] * w[i] * qb[i]
                        for (i in rank.indices) smooth += ux[group[a]][i] * ux[group[b]][i]
                        s[a][b] = -smooth
                        s[b][a] = -smooth
                    }
                    s[a][a] += 1.0
                }
                val left = solve(s, rhs)
                var error = 0.0
                for (a in 0 until m) for (c in 0..1) {
                    val truth = r[group[a]][c]
                    error += abs(clip(truth - left[a][c], -MAX_DZ, MAX_DZ) - truth)
                }
                total += error / (2.0 * m)
            }
            val error = total / members.size
            if (error < best) {
                best = error
                bestAlpha = alpha
            }
        }
        report.lotoL1 = best
        report.alpha = bestAlpha
        if (!(best <= KEEP_IF_BELOW * report.lotoNone)) return Pair(null, report)
        report.kind = L1

        // _fit_l1 on every pass, in the kernel form: U = Fs^T v, [A; b] = P (R - K v).
        val lambda = bestAlpha * energy
        val ihr = Array(n) { i -> doubleArrayOf(r[i][0] - hr[i][0], r[i][1] - hr[i][1]) }
        val inner = Array(n) { i -> DoubleArray(2) { c -> (0 until n).sumOf { q[it][i] * ihr[it][c] } / (values[i] + lambda) } }
        val solved = Array(n) { i -> DoubleArray(2) { c -> (0 until n).sumOf { q[i][it] * inner[it][c] } } }
        val hs = project(solved)
        val v = Array(n) { i -> doubleArrayOf(solved[i][0] - hs[i][0], solved[i][1] - hs[i][1]) }
        val u = DoubleArray(2 * d)
        for (i in 0 until n) for (j in 0 until d) {
            u[2 * j] += fs[i][j] * v[i][0]
            u[2 * j + 1] += fs[i][j] * v[i][1]
        }
        val term = Array(n) { i -> DoubleArray(2) { c -> (0 until n).sumOf { k[i][it] * v[it][c] } } }
        val free = Array(3) { DoubleArray(2) } // rows: A (two), then b
        for (c in 0..1) for (j in rank.indices) {
            val along = (0 until n).sumOf { svd.u[it][rank[j]] * (r[it][c] - term[it][c]) } / svd.s[rank[j]]
            for (i in 0 until 3) free[i][c] += svd.v[i][rank[j]] * along
        }
        val middle = members.map { group ->
            doubleArrayOf(SmartCal.median(group.map { z[it][0] }), SmartCal.median(group.map { z[it][1] }))
        }
        val adapter = Adapter(
            a = doubleArrayOf(free[0][0], free[0][1], free[1][0], free[1][1]),
            b = free[2],
            u = u,
            mu = mu,
            sd = sd,
            xRange = heldRange(middle),
            fRange = heldRange(term.asList()),
        )
        return Pair(adapter, report)
    }

    /** held_range: low x, low y, high x, high y of [rows], a tenth of the span wider on each side. */
    fun heldRange(rows: List<DoubleArray>): DoubleArray {
        val out = DoubleArray(4)
        for (c in 0..1) {
            val low = rows.minOf { it[c] }
            val high = rows.maxOf { it[c] }
            val pad = HOLD_MARGIN * (high - low)
            out[c] = low - pad
            out[2 + c] = high + pad
        }
        return out
    }

    /** np.linalg.solve(a, b) for a square [a], by elimination with row pivoting. Both are overwritten. */
    private fun solve(a: Array<DoubleArray>, b: Array<DoubleArray>): Array<DoubleArray> {
        val n = a.size
        for (col in 0 until n) {
            var pivot = col
            for (row in col + 1 until n) if (abs(a[row][col]) > abs(a[pivot][col])) pivot = row
            if (a[pivot][col] == 0.0) throw ArithmeticException("singular matrix")
            if (pivot != col) {
                a[col] = a[pivot].also { a[pivot] = a[col] }
                b[col] = b[pivot].also { b[pivot] = b[col] }
            }
            for (row in col + 1 until n) {
                val factor = a[row][col] / a[col][col]
                if (factor == 0.0) continue
                for (c in col until n) a[row][c] -= factor * a[col][c]
                for (c in b[row].indices) b[row][c] -= factor * b[col][c]
            }
        }
        for (row in n - 1 downTo 0) {
            for (c in b[row].indices) {
                var sum = b[row][c]
                for (j in row + 1 until n) sum -= a[row][j] * b[j][c]
                b[row][c] = sum / a[row][row]
            }
        }
        return b
    }
}

/** Eigenvalues and eigenvectors of a symmetric matrix (EISPACK's tred2 and tql2). */
object Eigen {
    /**
     * [v] = Q diag(values) Q^T. Returns the eigenvalues; [v] becomes Q, the
     * eigenvector of values[i] in column i.
     */
    fun symmetric(v: Array<DoubleArray>): DoubleArray {
        val n = v.size
        val d = DoubleArray(n)
        val e = DoubleArray(n)
        if (n == 0) return d
        tridiagonal(v, d, e)
        diagonal(v, d, e)
        return d
    }

    /** Householder reduction to tridiagonal form: d the diagonal, e the off-diagonal, [v] the transform. */
    private fun tridiagonal(v: Array<DoubleArray>, d: DoubleArray, e: DoubleArray) {
        val n = v.size
        for (j in 0 until n) d[j] = v[n - 1][j]
        for (i in n - 1 downTo 1) {
            var scale = 0.0
            var h = 0.0
            for (k in 0 until i) scale += abs(d[k])
            if (scale == 0.0) {
                e[i] = d[i - 1]
                for (j in 0 until i) {
                    d[j] = v[i - 1][j]
                    v[i][j] = 0.0
                    v[j][i] = 0.0
                }
            } else {
                for (k in 0 until i) {
                    d[k] /= scale
                    h += d[k] * d[k]
                }
                var f = d[i - 1]
                var g = sqrt(h)
                if (f > 0) g = -g
                e[i] = scale * g
                h -= f * g
                d[i - 1] = f - g
                for (j in 0 until i) e[j] = 0.0
                for (j in 0 until i) {
                    f = d[j]
                    v[j][i] = f
                    g = e[j] + v[j][j] * f
                    for (k in j + 1 until i) {
                        g += v[k][j] * d[k]
                        e[k] += v[k][j] * f
                    }
                    e[j] = g
                }
                f = 0.0
                for (j in 0 until i) {
                    e[j] /= h
                    f += e[j] * d[j]
                }
                val hh = f / (h + h)
                for (j in 0 until i) e[j] -= hh * d[j]
                for (j in 0 until i) {
                    f = d[j]
                    g = e[j]
                    for (k in j until i) v[k][j] -= f * e[k] + g * d[k]
                    d[j] = v[i - 1][j]
                    v[i][j] = 0.0
                }
            }
            d[i] = h
        }
        for (i in 0 until n - 1) {
            v[n - 1][i] = v[i][i]
            v[i][i] = 1.0
            val h = d[i + 1]
            if (h != 0.0) {
                for (k in 0..i) d[k] = v[k][i + 1] / h
                for (j in 0..i) {
                    var g = 0.0
                    for (k in 0..i) g += v[k][i + 1] * v[k][j]
                    for (k in 0..i) v[k][j] -= g * d[k]
                }
            }
            for (k in 0..i) v[k][i + 1] = 0.0
        }
        for (j in 0 until n) {
            d[j] = v[n - 1][j]
            v[n - 1][j] = 0.0
        }
        v[n - 1][n - 1] = 1.0
        e[0] = 0.0
    }

    /** The tridiagonal form to its eigenvalues by implicit QL, turning [v] with it. */
    private fun diagonal(v: Array<DoubleArray>, d: DoubleArray, e: DoubleArray) {
        val n = v.size
        for (i in 1 until n) e[i - 1] = e[i]
        e[n - 1] = 0.0
        var f = 0.0
        var tst1 = 0.0
        val eps = Math.ulp(1.0)
        for (l in 0 until n) {
            tst1 = max(tst1, abs(d[l]) + abs(e[l]))
            var m = l
            while (m < n - 1 && abs(e[m]) > eps * tst1) m++
            if (m > l) {
                var turns = 0
                do {
                    if (++turns > 200) throw ArithmeticException("eigenvalues did not converge")
                    var g = d[l]
                    var p = (d[l + 1] - g) / (2.0 * e[l])
                    var r = hypot(p, 1.0)
                    if (p < 0) r = -r
                    d[l] = e[l] / (p + r)
                    d[l + 1] = e[l] * (p + r)
                    val dl1 = d[l + 1]
                    var h = g - d[l]
                    for (i in l + 2 until n) d[i] -= h
                    f += h
                    p = d[m]
                    var c = 1.0
                    var c2 = c
                    var c3 = c
                    val el1 = e[l + 1]
                    var s = 0.0
                    var s2 = 0.0
                    for (i in m - 1 downTo l) {
                        c3 = c2
                        c2 = c
                        s2 = s
                        g = c * e[i]
                        h = c * p
                        r = hypot(p, e[i])
                        e[i + 1] = s * r
                        s = e[i] / r
                        c = p / r
                        p = c * d[i] - s * g
                        d[i + 1] = h + s * (c * g + s * d[i])
                        for (row in v) {
                            h = row[i + 1]
                            row[i + 1] = s * row[i] + c * h
                            row[i] = c * row[i] - s * h
                        }
                    }
                    p = -s * s2 * c3 * el1 * e[l] / dl1
                    e[l] = s * p
                    d[l] = c * p
                } while (abs(e[l]) > eps * tst1)
            }
            d[l] += f
            e[l] = 0.0
        }
    }
}

/**
 * The passes of a Smart Calib run as the model gave them, for the refinement
 * fit (next_refinement's recording). The tracking thread adds, the run takes.
 */
class PassRecorder(private val clock: () -> Double = { System.nanoTime() / 1e9 }) {
    private val held = ArrayDeque<GazeRefine.Record>()
    @Volatile private var closed = false

    fun add(pass: NextPass) {
        val feat = pass.feat ?: return
        if (closed) return
        val vec = DoubleArray(NEXT_OUTPUTS) { pass.raw[it].toDouble() }
        for (i in NEXT_GAZE_Y) vec[i] = -vec[i]
        val record = GazeRefine.Record(clock(), vec, feat.copyOf(), pass.valid[LEFT], pass.valid[RIGHT])
        synchronized(held) {
            held.addLast(record)
            // A wait on the scene or the user holds far fewer than this.
            if (held.size > MOST_HELD) held.removeFirst()
        }
    }

    /** The passes inside [window] (start, end); everything held so far is then let go. */
    fun take(window: DoubleArray?): List<GazeRefine.Record> = synchronized(held) {
        val taken = if (window == null) emptyList() else held.filter { it.t in window[0]..window[1] }
        held.clear()
        taken
    }

    fun close() {
        closed = true
        take(null)
    }

    private companion object {
        const val MOST_HELD = 600
    }
}
