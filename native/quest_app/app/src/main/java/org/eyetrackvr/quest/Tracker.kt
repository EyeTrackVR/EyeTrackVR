package org.eyetrackvr.quest

import ai.onnxruntime.OnnxTensor
import ai.onnxruntime.OrtEnvironment
import ai.onnxruntime.OrtSession
import ai.onnxruntime.TensorInfo
import android.content.Context
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.FloatBuffer
import kotlin.math.abs

const val NEXT_MODEL = "NEXT_ETVR_010127.onnx"
const val NEXT_OUTPUTS = 12

// The outputs the exports give the other way up: the gaze Y of the pair and of each eye
val NEXT_GAZE_Y = intArrayOf(7, 9, 11)

// One pass of the NEXT model, exactly as it came out
class NextPass {
    var seq = 0
    // brow, lid, squeeze per eye (left, right), shared gaze x, y, then each eye's own gaze
    val raw = FloatArray(NEXT_OUTPUTS)
    // The pupil head (left, right); NaN for a model without one
    val pupil = floatArrayOf(Float.NaN, Float.NaN)
    // Independent lower-lid squint head (left, right); NaN for a model without one
    val squint = floatArrayOf(Float.NaN, Float.NaN)
    // Each eye's tower features, left then right; null for a model without them
    var feat: FloatArray? = null
    // Which eyes had a fresh camera picture; the other was fed black
    val valid = BooleanArray(2)
    // When the newest picture in it was taken
    var frameNs = 0L
}

// The NEXT model as the desktop app runs it
class NextModel(context: Context) : AutoCloseable {
    private val session: OrtSession
    private val inputName: String
    private val outputName: String
    private val requestedOutputs: Set<String>
    private val size: Int
    private val hasPupil: Boolean
    private val hasSquint: Boolean
    private val featDim: Int
    private val input: FloatBuffer
    private val planes: Array<FloatArray>
    private val previous: Array<FloatArray>
    private val resizers: Array<AreaResizer>
    private val seen = arrayOfNulls<Frame>(2)
    private val motion = FloatArray(2)
    private var seq = 0

    init {
        val options = OrtSession.SessionOptions()
        options.setIntraOpNumThreads(2)
        options.setInterOpNumThreads(1)
        options.setOptimizationLevel(OrtSession.SessionOptions.OptLevel.ALL_OPT)
        val bytes = context.assets.open("models/$NEXT_MODEL").use { it.readBytes() }
        session = OrtEnvironment.getEnvironment().createSession(bytes, options)
        inputName = session.inputNames.first()
        outputName = session.outputNames.first()
        hasPupil = session.outputNames.contains("pupil")
        hasSquint = session.outputNames.contains("squint")
        // 'feat' is [1, 2, d]: what the gaze refinement reads
        val featShape = (session.outputInfo["feat"]?.info as? TensorInfo)?.shape
        featDim = if (featShape != null && featShape.size == 3 && featShape[1] == 2L && featShape[2] > 0) featShape[2].toInt() else 0
        // Fetch only the outputs Quest actually consumes (skip large unused spatial 'tap' map).
        requestedOutputs = buildSet {
            add(outputName)
            if (hasPupil) add("pupil")
            if (hasSquint) add("squint")
            if (featDim > 0) add("feat")
        }
        val shape = (session.inputInfo.getValue(inputName).info as TensorInfo).shape
        require(shape.size == 4 && shape[1] == 6L) { "NEXT model must take [1, 6, S, S], got ${shape.toList()}" }
        size = shape[3].toInt()
        input = ByteBuffer.allocateDirect(6 * size * size * 4).order(ByteOrder.nativeOrder()).asFloatBuffer()
        planes = Array(2) { FloatArray(size * size) }
        previous = Array(2) { FloatArray(size * size) }
        resizers = Array(2) { AreaResizer(size) }
    }

    // Fills [pass] from the newest frames
    fun run(frames: Array<Frame?>, rotations: IntArray, nowNs: Long, pass: NextPass): Boolean {
        // A picture that would not decode (no size) counts as no picture
        val fresh = BooleanArray(2) {
            val frame = frames[it]
            frame != null && nowNs - frame.timeNs <= STALE_NS && frame.width > 0
        }
        for (side in 0..1) {
            val frame = frames[side]
            if (!fresh[side] || frame == null || frame === seen[side]) continue
            val hadPrevious = seen[side] != null
            System.arraycopy(planes[side], 0, previous[side], 0, planes[side].size)
            resizers[side].resize(frame, rotations[side], planes[side])
            seen[side] = frame
            motion[side] = if (hadPrevious) difference(planes[side], previous[side]) else 0f
        }
        // Camera timing, as the desktop decides it
        val valid = fresh.copyOf()
        if (fresh[LEFT] && fresh[RIGHT]) {
            val skew = frames[LEFT]!!.timeNs - frames[RIGHT]!!.timeNs
            if (abs(skew) > SYNC_NS && maxOf(motion[LEFT], motion[RIGHT]) > STABLE_MOTION) {
                valid[LEFT] = skew > 0
                valid[RIGHT] = skew <= 0
            }
        }
        if (!valid[LEFT] && !valid[RIGHT]) return false

        input.clear()
        for (side in 0..1) {
            repeat(3) {
                if (valid[side]) input.put(planes[side]) else repeat(size * size) { input.put(0f) }
            }
        }
        input.rewind()
        val shape = longArrayOf(1, 6, size.toLong(), size.toLong())
        OnnxTensor.createTensor(OrtEnvironment.getEnvironment(), input, shape).use { tensor ->
            session.run(mapOf(inputName to tensor), requestedOutputs).use { result ->
                @Suppress("UNCHECKED_CAST")
                val row = (result.get(outputName).get().value as Array<FloatArray>)[0]
                require(row.size >= NEXT_OUTPUTS) { "NEXT model must give $NEXT_OUTPUTS outputs, got ${row.size}" }
                System.arraycopy(row, 0, pass.raw, 0, NEXT_OUTPUTS)
                if (hasPupil) {
                    @Suppress("UNCHECKED_CAST")
                    val pupil = (result.get("pupil").get().value as Array<FloatArray>)[0]
                    pass.pupil[0] = pupil[0]
                    pass.pupil[1] = pupil[1]
                }
                if (hasSquint) {
                    @Suppress("UNCHECKED_CAST")
                    val squint = (result.get("squint").get().value as Array<FloatArray>)[0]
                    pass.squint[0] = squint[0]
                    pass.squint[1] = squint[1]
                }
                if (featDim > 0) {
                    val feat = pass.feat?.takeIf { it.size == 2 * featDim } ?: FloatArray(2 * featDim).also { pass.feat = it }
                    (result.get("feat").get() as OnnxTensor).floatBuffer.get(feat)
                }
            }
        }
        pass.seq = ++seq
        pass.valid[LEFT] = valid[LEFT]
        pass.valid[RIGHT] = valid[RIGHT]
        pass.frameNs = maxOf(
            if (valid[LEFT]) frames[LEFT]!!.timeNs else 0L,
            if (valid[RIGHT]) frames[RIGHT]!!.timeNs else 0L,
        )
        return true
    }

    // Mean brightness change between two pictures, 0..1 (sampled)
    private fun difference(a: FloatArray, b: FloatArray): Float {
        var sum = 0f
        var count = 0
        var i = 0
        while (i < a.size) {
            sum += abs(a[i] - b[i])
            count++
            i += 7
        }
        return sum / count / 255f
    }

    override fun close() = session.close()

    private companion object {
        const val STALE_NS = 250_000_000L // _STALE_AFTER_S
        const val SYNC_NS = 35_000_000L // _SYNC_WINDOW_S
        const val STABLE_MOTION = 0.012f // _STABLE_MOTION
    }
}

// One eye after the filters, before calibration
class RawEye {
    var valid = false
    var gazeX = 0f
    var gazeY = 0f
    // The same gaze before any filtering: what Smart Calib captures
    var rawGazeX = 0f
    var rawGazeY = 0f
    var lid = 0f
    var brow = 0f
    var squeeze = 0f
    var squint = Float.NaN
    var pupil = Float.NaN
}

// What the desktop does to a pass before calibration
class NextPost(startNs: Long = System.nanoTime()) {
    private val values = FloatArray(8)
    private val pupils = FloatArray(2)
    private val vec = DoubleArray(NEXT_OUTPUTS)
    private val lastExpression = arrayOfNulls<FloatArray>(2)
    private val lastPupil = floatArrayOf(Float.NaN, Float.NaN)
    private val lastSquint = floatArrayOf(Float.NaN, Float.NaN)
    private val filter = OneEuro(8, 1.0, 0.0, startNs)
    private val squintFilters = arrayOf(OneEuro(1, BASE_CUTOFF * 5.0, BASE_BETA * 5.0, startNs), OneEuro(1, BASE_CUTOFF * 5.0, BASE_BETA * 5.0, startNs))
    private val squintValue = FloatArray(1)
    private val pupilMedians = arrayOf(TimedMedian(9), TimedMedian(9))
    private val pupilFilters = arrayOf(OneEuro(1, 1.0, 2.0), OneEuro(1, 1.0, 2.0))
    private val pupilValue = FloatArray(1)
    private val browMedians = arrayOf(TimedMedian(5), TimedMedian(5))
    private val smoother = GazeSmoother()

    init {
        for (i in 0 until 8) {
            filter.minCutoff[i] = BASE_CUTOFF * FILTER_MUL[i]
            filter.beta[i] = BASE_BETA * FILTER_MUL[i]
        }
    }

    fun process(pass: NextPass, nowNs: Long, out: Array<RawEye>) {
        System.arraycopy(pass.raw, 0, values, 0, 8)
        // The exports give gaze Y the other way up (SHARED_GAZE_Y_SIGN)
        values[7] = -values[7]
        val rawGazeX = values[6]
        val rawGazeY = values[7]
        for (side in 0..1) {
            val base = side * 3
            // The pupil cannot be read on a black picture or through a closed lid: keep the last value
            if (!pass.pupil[side].isNaN()) {
                if (pass.valid[side] && values[base + 1] >= PUPIL_LID_HOLD) {
                    pupilValue[0] = pupilMedians[side].filter(pass.pupil[side].coerceIn(0f, 1f), nowNs)
                    pupilFilters[side].filter(pupilValue, nowNs)
                    lastPupil[side] = pupilValue[0].coerceIn(0f, 1f)
                }
            }
            // Independent lower-lid squint: hold last value on blacked-out eye
            if (!pass.squint[side].isNaN() && pass.valid[side]) {
                squintValue[0] = pass.squint[side].coerceIn(0f, 1f)
                squintFilters[side].filter(squintValue, nowNs)
                lastSquint[side] = squintValue[0].coerceIn(0f, 1f)
            }
            // A blacked-out eye reads as shut with a dropped brow: hold its last real values
            if (pass.valid[side]) {
                lastExpression[side] = floatArrayOf(values[base], values[base + 1], values[base + 2])
            } else {
                lastExpression[side]?.let { System.arraycopy(it, 0, values, base, 3) }
            }
        }
        values[0] = browMedians[LEFT].filter(values[0], nowNs)
        values[3] = browMedians[RIGHT].filter(values[3], nowNs)
        // Raw lids drive the blink hold; each eye's own gaze bridges one-eye passes
        for (i in 0 until 6) vec[i] = values[i].toDouble()
        vec[6] = rawGazeX.toDouble()
        vec[7] = rawGazeY.toDouble()
        vec[8] = pass.raw[8].toDouble()
        vec[9] = -pass.raw[9].toDouble()
        vec[10] = pass.raw[10].toDouble()
        vec[11] = -pass.raw[11].toDouble()
        filter.filter(values, nowNs)
        val gaze = smoother.filter(nowNs / 1e9, vec, pass.valid[LEFT], pass.valid[RIGHT])

        for (side in 0..1) {
            val base = side * 3
            val eye = out[side]
            // Gaze is shared, so an eye without a camera still follows the other one
            eye.valid = lastExpression[side] != null
            eye.brow = values[base]
            eye.lid = values[base + 1]
            eye.squeeze = values[base + 2]
            eye.squint = lastSquint[side]
            eye.gazeX = gaze[0].toFloat()
            eye.gazeY = gaze[1].toFloat()
            eye.rawGazeX = rawGazeX
            eye.rawGazeY = rawGazeY
            eye.pupil = lastPupil[side]
        }
    }

    private companion object {
        const val PUPIL_LID_HOLD = 0.25f
        const val BASE_CUTOFF = 0.003162 // gui_min_cutoff default
        const val BASE_BETA = 1.525 // gui_speed_coefficient default

        // brow, lid, squeeze per eye, then gaze x, y (next_stereo_model._FILTER_MUL)
        val FILTER_MUL = doubleArrayOf(1.0, 10.0, 5.0, 1.0, 10.0, 5.0, 0.1, 0.1)
    }
}
