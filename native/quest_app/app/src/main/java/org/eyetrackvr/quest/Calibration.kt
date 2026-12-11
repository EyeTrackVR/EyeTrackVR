package org.eyetrackvr.quest

import android.content.SharedPreferences

/** One eye as it is sent: gaze -1..1 (right and up positive), lid 0..1 with 0.75 = normally open. */
class EyeOut {
    var valid = false
    var x = 0f
    var y = 0f
    var lid = 0.75f
    var brow = 0.5f
    var squeeze = 0f
    var pupil = Float.NaN
}

/**
 * The saved Smart Calib of each eye and what it does to a tracked eye, as the
 * desktop's _next_apply: the gaze fit, then the lid and brow anchors. Also the
 * gaze refinement fitted on the same run, which corrects the model's gaze
 * before the filters and the gaze fit read it.
 */
class Calibration(private val prefs: SharedPreferences) {
    val limits = SmartCal.Limits()
    private val fits = arrayOfNulls<SmartCal.Fit>(2)
    private val lidNeutral = arrayOfNulls<Double>(2)
    private val browNeutral = arrayOfNulls<Double>(2)
    @Volatile private var refinement: GazeRefine.State? = null
    private val refineVec = DoubleArray(NEXT_OUTPUTS)

    init {
        for (side in 0..1) {
            val name = SIDE_NAMES[side]
            val w = numbers(prefs.getString("smartcal_${name}_w", null))
            val b = numbers(prefs.getString("smartcal_${name}_b", null))
            // A fit that fails the bounds is ignored, as on the desktop.
            if (w != null && b != null && SmartCal.transformIsSane(w, b)) fits[side] = SmartCal.Fit(w, b)
            lidNeutral[side] = prefs.getString("smartcal_${name}_lid", null)?.toDoubleOrNull()
            browNeutral[side] = prefs.getString("smartcal_${name}_brow", null)?.toDoubleOrNull()
        }
        // A damaged entry, or one fitted on another model, is ignored.
        refinement = prefs.getString(REFINE_KEY, null)
            ?.let { text -> runCatching { GazeRefine.State.fromPayload(text) }.getOrNull() }
            ?.takeIf { it.model == GazeRefine.modelKey(NEXT_MODEL) }
    }

    private fun numbers(text: String?): DoubleArray? {
        val parts = text?.split(',')?.map { it.toDoubleOrNull() } ?: return null
        return if (parts.isEmpty() || parts.any { it == null }) null else parts.map { it!! }.toDoubleArray()
    }

    @Synchronized fun fit(side: Int): SmartCal.Fit? = fits[side]

    @Synchronized fun calibrated(): Boolean = fits.any { it != null }

    @Synchronized
    fun save(side: Int, fit: SmartCal.Fit?, lid: Double?, brow: Double?) {
        val name = SIDE_NAMES[side]
        val edit = prefs.edit()
        if (fit != null) {
            fits[side] = fit
            edit.putString("smartcal_${name}_w", fit.w.joinToString(","))
            edit.putString("smartcal_${name}_b", fit.b.joinToString(","))
        }
        if (lid != null) {
            lidNeutral[side] = lid
            edit.putString("smartcal_${name}_lid", lid.toString())
        }
        if (brow != null) {
            browNeutral[side] = brow
            edit.putString("smartcal_${name}_brow", brow.toString())
        }
        edit.apply()
    }

    /** The gaze refinement of a run; null clears it. */
    fun saveRefinement(state: GazeRefine.State?) {
        refinement = state
        val edit = prefs.edit()
        if (state == null) edit.remove(REFINE_KEY) else edit.putString(REFINE_KEY, state.toPayload())
        edit.apply()
    }

    /**
     * NextRefinement.process: the gaze of a pass refined in place, in the
     * model's own convention. Tracking thread only.
     */
    fun refine(pass: NextPass) {
        val state = refinement ?: return
        val feat = pass.feat ?: return
        if (feat.size != 2 * state.featDim) return
        for (i in 0 until NEXT_OUTPUTS) refineVec[i] = pass.raw[i].toDouble()
        for (i in NEXT_GAZE_Y) refineVec[i] = -refineVec[i]
        state.apply(refineVec, feat, pass.valid[LEFT], pass.valid[RIGHT])
        for (i in NEXT_GAZE_Y) refineVec[i] = -refineVec[i]
        for (i in 6 until NEXT_OUTPUTS) pass.raw[i] = refineVec[i].toFloat()
    }

    /** reset_next_smartcal. */
    @Synchronized
    fun reset() {
        val edit = prefs.edit()
        for (side in 0..1) {
            fits[side] = null
            lidNeutral[side] = null
            browNeutral[side] = null
            for (key in arrayOf("w", "b", "lid", "brow")) edit.remove("smartcal_${SIDE_NAMES[side]}_$key")
        }
        // The gaze refinement was fitted against these fits.
        refinement = null
        edit.remove(REFINE_KEY)
        edit.apply()
    }

    @Synchronized
    fun apply(side: Int, raw: RawEye, out: EyeOut) {
        out.valid = raw.valid
        if (!raw.valid) return
        val fit = fits[side]
        if (fit != null) {
            val gaze = SmartCal.gaze(fit, raw.gazeX.toDouble(), raw.gazeY.toDouble(), limits)
            out.x = gaze[0].coerceIn(-1.0, 1.0).toFloat()
            out.y = gaze[1].coerceIn(-1.0, 1.0).toFloat()
        } else {
            out.x = raw.gazeX.coerceIn(-1f, 1f)
            out.y = raw.gazeY.coerceIn(-1f, 1f)
        }
        val open = openness(raw)
        val lid = SmartCal.neutralApply(open, lidNeutral[side], SmartCal.LID_TARGET).toFloat()
        // Near zero is a blink: report a clean 0 instead of jitter just above closed.
        out.lid = if (lid < 0.08f) 0f else lid
        out.brow = SmartCal.neutralApply(raw.brow.toDouble(), browNeutral[side], SmartCal.BROW_TARGET).toFloat()
        out.squeeze = raw.squeeze
        out.pupil = raw.pupil
    }

    companion object {
        private const val REFINE_KEY = "refine_gaze"

        /** Lid aperture scaled down by squeeze: the openness every consumer works on. */
        fun openness(raw: RawEye): Double = raw.lid.toDouble() * maxOf(0.0, 1.0 - raw.squeeze.toDouble())
    }
}
