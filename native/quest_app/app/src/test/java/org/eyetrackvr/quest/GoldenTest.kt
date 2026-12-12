package org.eyetrackvr.quest

import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.Base64
import kotlin.math.abs

/**
 * The Quest's ports against the desktop app's Python: golden.json holds what
 * the Python gives for fixed inputs (tools/make_golden.py writes it), and the
 * Kotlin must give the same.
 */
class GoldenTest {
    private val golden = JSONObject(javaClass.getResource("/golden.json")!!.readText())
    private val limits = SmartCal.Limits()
    private val problems = ArrayList<String>()

    private fun JSONArray.doubles() = DoubleArray(length()) { getDouble(it) }
    private fun JSONArray.rows() = List(length()) { getJSONArray(it).doubles() }
    private fun JSONObject.number(key: String): Double? = if (isNull(key)) null else getDouble(key)
    private fun JSONObject.text(key: String): String? = if (isNull(key)) null else getString(key)
    private fun JSONObject.array(key: String): DoubleArray? = if (isNull(key)) null else getJSONArray(key).doubles()

    private fun close(a: Double?, b: Double?, tolerance: Double = 1e-5): Boolean =
        if (a == null || b == null) a == b else abs(a - b) <= tolerance * (1.0 + abs(b))

    private fun close(a: DoubleArray?, b: DoubleArray?, tolerance: Double = 1e-5): Boolean =
        if (a == null || b == null) a === b else a.size == b.size && a.indices.all { close(a[it], b[it], tolerance) }

    private fun check(what: String, ok: Boolean, detail: () -> String = { "" }) {
        if (!ok) problems += "$what ${detail()}".trim()
    }

    private fun done() = assertTrue(problems.joinToString("\n"), problems.isEmpty())

    // ── Smart Calib ──────────────────────────────────────────────────────────

    @Test
    fun smartCalFitsMatchTheDesktop() {
        val cases = golden.getJSONArray("smartcal")
        for (i in 0 until cases.length()) {
            val case = cases.getJSONObject(i)
            val name = case.getString("name")
            val samples = HashMap<Int, List<DoubleArray>>()
            val held = case.getJSONObject("samples")
            for (dot in held.keys()) samples[dot.toInt()] = held.getJSONArray(dot).rows()
            val layout = if (case.isNull("layout")) SmartCal.DOTS else case.getJSONArray("layout").rows()
            val unrested = case.getJSONArray("unrested").doubles().map { it.toInt() }
            val current = case.optJSONObject("current")?.let {
                SmartCal.Fit(it.getJSONArray("w").doubles(), it.getJSONArray("b").doubles())
            }
            val (result, fit) = SmartCal.fitEye(samples, unrested, current, case.array("range"), limits, layout)
            val (lid, brow) = SmartCal.fitNeutrals(samples)

            val want = case.getJSONObject("expect")
            check("$name: outcome", result.outcome == want.getString("outcome")) { "${result.outcome}/${result.reason}" }
            check("$name: reason", result.reason == want.text("reason")) { "${result.reason}" }
            check("$name: full fit", result.fullFit == want.text("full_fit")) { "${result.fullFit}" }
            check("$name: dots used", result.dotsUsed == want.getInt("dots_used")) { "${result.dotsUsed}" }
            val dropped = want.getJSONArray("dropped").rows()
            check("$name: dropped", result.dropped.map { it.first } == dropped.map { it[0].toInt() }) { "${result.dropped}" }
            for ((k, pair) in result.dropped.withIndex()) {
                if (k < dropped.size) check("$name: dropped error $k", close(pair.second, dropped[k][1], 1e-4)) { "${pair.second}" }
            }
            check("$name: unrested", result.unrested == want.getJSONArray("unrested").doubles().map { it.toInt() }) { "${result.unrested}" }
            check("$name: fit error", close(result.fitError, want.number("fit_error"), 1e-4)) { "${result.fitError}" }
            check("$name: held-out mean", close(result.heldoutMean, want.number("heldout_mean"), 1e-4)) { "${result.heldoutMean}" }
            check("$name: held-out worst", close(result.heldoutWorst, want.number("heldout_worst"), 1e-4)) { "${result.heldoutWorst}" }
            check("$name: current mean", close(result.currentMean, want.number("current_mean"), 1e-4)) { "${result.currentMean}" }
            check("$name: w", close(fit?.w, want.array("w"))) { "${fit?.w?.toList()} wanted ${want.array("w")?.toList()}" }
            check("$name: b", close(fit?.b, want.array("b"))) { "${fit?.b?.toList()} wanted ${want.array("b")?.toList()}" }
            check("$name: lid", close(lid, want.number("lid"), 1e-9)) { "$lid" }
            check("$name: brow", close(brow, want.number("brow"), 1e-9)) { "$brow" }
            // The saved fit as it is used on every frame afterwards.
            val saved = want.array("w")?.let { SmartCal.Fit(it, want.array("b")!!) }
            for (row in want.getJSONArray("gaze").rows()) {
                val gaze = SmartCal.gaze(saved!!, row[0], row[1], limits)
                check("$name: gaze at ${row[0]}, ${row[1]}", close(gaze, doubleArrayOf(row[2], row[3]), 1e-9)) { "${gaze.toList()}" }
            }
        }
        done()
    }

    @Test
    fun smartCalHelpersMatchTheDesktop() {
        val f = golden.getJSONObject("functions")
        check("dots", f.getJSONArray("dots").rows().map { it.toList() } == SmartCal.DOTS.map { it.toList() })
        val parse = f.getJSONArray("parse")
        for (i in 0 until parse.length()) {
            val case = parse.getJSONObject(i)
            val range = SmartCal.parseOverlayGazeRange(case.getString("log"))
            check("parse $i", close(range, case.array("range"), 1e-12)) { "${range?.toList()}" }
        }
        val tangents = f.getJSONArray("tangents")
        for (i in 0 until tangents.length()) {
            val case = tangents.getJSONObject(i)
            val got = SmartCal.dotTangents(case.array("range"))
            val want = case.getJSONArray("tangents").rows()
            check("tangents $i", got.size == want.size && got.indices.all { close(got[it], want[it], 1e-12) })
        }
        val sane = f.getJSONArray("sane")
        for (i in 0 until sane.length()) {
            val case = sane.getJSONObject(i)
            val got = SmartCal.transformIsSane(case.getJSONArray("w").doubles(), case.getJSONArray("b").doubles())
            check("sane $i", got == case.getBoolean("sane")) { "$got" }
        }
        val neutral = f.getJSONArray("neutral")
        for (i in 0 until neutral.length()) {
            val row = neutral.getJSONArray(i)
            val got = SmartCal.neutralApply(row.getDouble(0), if (row.isNull(1)) null else row.getDouble(1), row.getDouble(2))
            check("neutral $i", close(got, row.getDouble(3), 1e-12)) { "$got" }
        }
        val args = f.getJSONArray("range_args")
        for (i in 0 until args.length()) {
            val case = args.getJSONObject(i)
            val want = case.getJSONArray("args").let { a -> List(a.length()) { a.getString(it) } }
            val got = SmartCal.calibrationRangeArgs()
            check("range args $i", got == want) { "$got" }
        }
        for (row in f.getJSONArray("tangents_to_gaze").rows()) {
            check("tangents to gaze", close(SmartCal.tangentsToGaze(row[0], row[1], limits), doubleArrayOf(row[2], row[3]), 1e-12))
            check("gaze to tangents", close(SmartCal.gazeToTangents(row[0], row[1], limits), doubleArrayOf(row[4], row[5]), 1e-12))
        }
        done()
    }

    // ── Gaze capture ─────────────────────────────────────────────────────────

    @Test
    fun restDetectionMatchesTheDesktop() {
        val capture = golden.getJSONObject("capture")
        val lids = capture.getJSONArray("open_lid")
        for (i in 0 until lids.length()) {
            val case = lids.getJSONObject(i)
            val got = GazeCapture.openLid(case.getJSONArray("lids").doubles().toList())
            check("open lid $i", close(got, case.getDouble("level"), 1e-12)) { "$got" }
        }
        val scatters = capture.getJSONArray("scatter")
        for (i in 0 until scatters.length()) {
            val case = scatters.getJSONObject(i)
            val got = GazeCapture.scatter(case.getJSONArray("frames").rows(), case.getDouble("min_lid"))
            val want = case.number("scatter")
            check("scatter $i", if (want == null) got.isInfinite() else close(got, want, 1e-12)) { "$got" }
        }
        val traces = capture.getJSONArray("traces")
        for (i in 0 until traces.length()) {
            val case = traces.getJSONObject(i)
            val name = "trace $i (${case.getString("name")})"
            var now = 0.0
            val trace = GazeTrace(clock = { now }, sleep = { now += it / 1000.0 })
            val frames = case.getJSONObject("frames")
            for (side in frames.keys()) {
                for (frame in frames.getJSONArray(side).rows()) {
                    now = frame[0]
                    trace.add(side.toInt(), frame[1], frame[2], frame[3], frame[4])
                }
            }
            now = 100.0
            val waits = case.getJSONArray("waits")
            for (k in 0 until waits.length()) {
                val wait = waits.getJSONObject(k)
                val ok = if (wait.isNull("rest")) trace.waitUntilResting(wait.getDouble("timeout"))
                else trace.waitUntilResting(wait.getDouble("timeout"), wait.getDouble("rest"))
                check("$name wait $k: rested", ok == wait.getBoolean("ok")) { "$ok" }
                check("$name wait $k: stretch", close(trace.steadiestStretch(), wait.array("stretch"), 1e-9)) {
                    "${trace.steadiestStretch()?.toList()}"
                }
                check("$name wait $k: ended", close(now, wait.getDouble("now"), 1e-9)) { "$now" }
            }
        }
        done()
    }

    // ── Gaze refinement ────────────────────────────────────────────────────────

    private fun record(row: JSONArray) = GazeRefine.Record(
        row.getDouble(0),
        row.getJSONArray(3).doubles(),
        row.getJSONArray(4).doubles().let { f -> FloatArray(f.size) { f[it].toFloat() } },
        row.getBoolean(1),
        row.getBoolean(2),
    )

    @Test
    fun gazeRefinementMatchesTheDesktop() {
        val cases = golden.getJSONArray("refine")
        for (i in 0 until cases.length()) {
            val case = cases.getJSONObject(i)
            val name = case.getString("name")
            val featDim = case.getInt("feat_dim")
            val fits = case.getJSONArray("fits")
            val sources = (0 until fits.length()).mapNotNull { fits.optJSONObject(it) }
                .map { SmartCal.Fit(it.getJSONArray("w").doubles(), it.getJSONArray("b").doubles()) }
            val frames = HashMap<Int, List<GazeRefine.Record>>()
            val held = case.getJSONObject("frames")
            for (dot in held.keys()) frames[dot.toInt()] = held.getJSONArray(dot).let { rows -> List(rows.length()) { record(rows.getJSONArray(it)) } }
            val want = case.getJSONObject("expect")

            // Where each dot should read, then the fit, as SmartCalRun does them.
            val targets = GazeRefine.targets(frames, SmartCal.dotTangents(null), sources, limits)
            val wantTargets = want.getJSONObject("targets")
            check("$name: dots targeted", targets.keys.map { it.toString() }.toSet() == wantTargets.keys().asSequence().toSet()) { "${targets.keys}" }
            for ((dot, target) in targets) {
                if (wantTargets.has("$dot")) check("$name: target $dot", close(target, wantTargets.getJSONArray("$dot").doubles(), 1e-7)) { "${target.toList()}" }
            }
            val (state, reports) = if (targets.isEmpty()) Pair(null, emptyList()) else GazeRefine.fit(frames, targets, NEXT_MODEL, featDim)
            val wantReports = want.getJSONArray("reports")
            for (slot in GazeRefine.SLOT_NAMES.indices) {
                val slotName = "$name ${GazeRefine.SLOT_NAMES[slot]}"
                val wanted = wantReports.optJSONObject(slot)
                val got = reports.getOrNull(slot)
                check("$slotName: fitted at all", (got == null) == (wanted == null))
                if (got == null || wanted == null) continue
                check("$slotName: kind", got.kind == wanted.getString("kind")) { got.kind }
                check("$slotName: frames", got.frames == wanted.getInt("frames")) { "${got.frames}" }
                check("$slotName: dots", got.targets == wanted.getInt("dots")) { "${got.targets}" }
                check("$slotName: held-out without", close(got.lotoNone.takeIf { it.isFinite() }, wanted.number("heldout_none"), 1e-9)) { "${got.lotoNone}" }
                check("$slotName: held-out", close(got.lotoL1, wanted.number("heldout"), 1e-6)) { "${got.lotoL1} wanted ${wanted.number("heldout")}" }
                check("$slotName: alpha", close(got.alpha, wanted.number("alpha"), 1e-9)) { "${got.alpha} wanted ${wanted.number("alpha")}" }
                val adapter = state?.slots?.get(slot)
                check("$slotName: kept", (adapter != null) == !wanted.isNull("a"))
                if (adapter == null || wanted.isNull("a")) continue
                check("$slotName: A", close(adapter.a, wanted.array("a"), 1e-5)) { "${adapter.a.toList()} wanted ${wanted.array("a")?.toList()}" }
                check("$slotName: b", close(adapter.b, wanted.array("b"), 1e-5)) { "${adapter.b.toList()} wanted ${wanted.array("b")?.toList()}" }
                check("$slotName: model range", close(adapter.xRange, wanted.array("x_range"), 1e-6)) { "${adapter.xRange?.toList()}" }
                check("$slotName: feature range", close(adapter.fRange, wanted.array("f_range"), 1e-5)) { "${adapter.fRange?.toList()} wanted ${wanted.array("f_range")?.toList()}" }
            }
            check("$name: kept", (state == null) == want.isNull("payload"))
            if (want.isNull("payload")) continue

            // The desktop's stored form reads, applies and writes back the same.
            val payload = want.getString("payload")
            val stored = GazeRefine.State.fromPayload(payload)
            check("$name: model", stored.model == GazeRefine.modelKey(NEXT_MODEL) && stored.featDim == featDim) { stored.model }
            check("$name: payload written back", stored.toPayload() == payload)
            val probes = want.getJSONArray("probes")
            var worst = 0.0
            for (k in 0 until probes.length()) {
                val probe = probes.getJSONArray(k)
                val pass = record(probe)
                val out = probe.getJSONArray(5).doubles()
                val read = pass.vec.copyOf()
                stored.apply(read, pass.feat, pass.validL, pass.validR)
                check("$name: probe $k from the desktop's payload", close(read, out, 1e-9)) { "${read.toList()} wanted ${out.toList()}" }
                // The Quest's own fit of the same run.
                val own = pass.vec.copyOf()
                state?.apply(own, pass.feat, pass.validL, pass.validR)
                worst = maxOf(worst, own.indices.maxOf { abs(own[it] - out[it]) })
                check("$name: probe $k from the Quest's fit", close(own, out, 2e-5)) { "${own.toList()} wanted ${out.toList()}" }
            }
            println("refine $name: worst difference of the Quest's fit $worst")
        }
        done()
    }

    @Test
    fun aDamagedOrForeignRefinementIsRefused() {
        val payload = golden.getJSONArray("refine").getJSONObject(0).getJSONObject("expect").getString("payload")
        val bytes = Base64.getDecoder().decode(payload)
        bytes[40] = (bytes[40] + 1).toByte()
        for (bad in listOf(Base64.getEncoder().encodeToString(bytes), payload.dropLast(8), "", "AAAA")) {
            check("refused ${bad.take(12)}", runCatching { GazeRefine.State.fromPayload(bad) }.isFailure)
        }
        check("model key", GazeRefine.modelKey("NEXT_ETVR_121126.onnx").length == 16)
        // numpy's float16, at the edges of its rounding.
        for ((value, bits) in listOf(1.0f to 0x3C00, -2.0f to 0xC000, 65504f to 0x7BFF, 1e-8f to 0x0000, 5.9604645e-8f to 0x0001,
            2.9802322e-8f to 0x0000, 1.0004883f to 0x3C00, 1.0014648f to 0x3C02, 0.33333334f to 0x3555)) {
            val got = GazeRefine.State.toHalf(value).toInt() and 0xFFFF
            check("half of $value", got == bits) { Integer.toHexString(got) }
        }
        for (bits in listOf(0x0000, 0x0001, 0x03FF, 0x0400, 0x3C00, 0x3555, 0x7BFF, 0xC000)) {
            val back = GazeRefine.State.toHalf(GazeRefine.State.fromHalf(bits)).toInt() and 0xFFFF
            check("half $bits there and back", back == bits) { "$back" }
        }
        done()
    }

    @Test
    fun eigenvectorsRebuildTheMatrix() {
        val n = 40
        var seed = 12345L
        fun next(): Double {
            seed = (seed * 6364136223846793005L + 1442695040888963407L)
            return ((seed ushr 11).toDouble() / (1L shl 53)) - 0.5
        }
        // Rank 12, as the kernel of fewer features than passes is.
        val factors = Array(n) { DoubleArray(12) { next() } }
        val a = Array(n) { i -> DoubleArray(n) { j -> (0 until 12).sumOf { factors[i][it] * factors[j][it] } } }
        val q = Array(n) { a[it].copyOf() }
        val values = Eigen.symmetric(q)
        var worst = 0.0
        for (i in 0 until n) for (j in 0 until n) {
            val rebuilt = (0 until n).sumOf { q[i][it] * values[it] * q[j][it] }
            val unit = (0 until n).sumOf { q[it][i] * q[it][j] }
            worst = maxOf(worst, abs(rebuilt - a[i][j]), abs(unit - if (i == j) 1.0 else 0.0))
        }
        assertTrue("worst difference $worst", worst < 1e-10)
        assertEquals(12, values.count { it > 1e-9 })
    }

    // ── Gaze smoothing ───────────────────────────────────────────────────────

    @Test
    fun gazeSmoothingMatchesTheDesktop() {
        val steps = golden.getJSONArray("smooth")
        val smoother = GazeSmoother()
        var worst = 0.0
        for (i in 0 until steps.length()) {
            val step = steps.getJSONArray(i)
            val valid = step.getJSONArray(2)
            val got = smoother.filter(step.getDouble(0), step.getJSONArray(1).doubles(), valid.getBoolean(0), valid.getBoolean(1))
            val want = step.getJSONArray(3).doubles()
            worst = maxOf(worst, abs(got[0] - want[0]), abs(got[1] - want[1]))
            // The Python hands its result back as float32.
            if (problems.size < 5) check("step $i", close(got, want, 1e-6)) { "${got.toList()} wanted ${want.toList()}" }
        }
        assertTrue("worst difference $worst\n" + problems.joinToString("\n"), problems.isEmpty())
    }

    // ── Everything between the model and the calibration ─────────────────────

    @Test
    fun postProcessingMatchesTheDesktop() {
        val steps = golden.getJSONArray("post")
        val post = NextPost(startNs = 10_000_000_000L)
        val pass = NextPass()
        val eyes = Array(2) { RawEye() }
        var worst = 0.0
        fun same(what: String, got: Float, want: Double?) {
            if (want == null) {
                if (!got.isNaN() && problems.size < 8) problems += "$what $got wanted none"
                return
            }
            worst = maxOf(worst, abs(got - want))
            if (problems.size < 8) check(what, abs(got - want) <= 2e-5) { "$got wanted $want" }
        }
        for (i in 0 until steps.length()) {
            val step = steps.getJSONObject(i)
            step.getJSONArray("raw").doubles().forEachIndexed { k, v -> pass.raw[k] = v.toFloat() }
            for (side in 0..1) {
                pass.pupil[side] = step.getJSONArray("pupil").getDouble(side).toFloat()
                pass.valid[side] = step.getJSONArray("valid").getBoolean(side)
            }
            post.process(pass, Math.round(step.getDouble("t") * 1e9), eyes)
            val out = step.getJSONArray("out").doubles()
            val rawGaze = step.getJSONArray("raw_gaze").doubles()
            val pupil = step.getJSONArray("pupil_out")
            for (side in 0..1) {
                val eye = eyes[side]
                val name = "step $i ${SIDE_NAMES[side]}"
                same("$name brow", eye.brow, out[side * 3])
                same("$name lid", eye.lid, out[side * 3 + 1])
                same("$name squeeze", eye.squeeze, out[side * 3 + 2])
                same("$name gaze x", eye.gazeX, out[6])
                same("$name gaze y", eye.gazeY, out[7])
                same("$name raw gaze x", eye.rawGazeX, rawGaze[0])
                same("$name raw gaze y", eye.rawGazeY, rawGaze[1])
                same("$name pupil", eye.pupil, if (pupil.isNull(side)) null else pupil.getDouble(side))
            }
        }
        assertTrue("worst difference $worst\n" + problems.joinToString("\n"), problems.isEmpty())
    }

    // ── Model input ──────────────────────────────────────────────────────────

    @Test
    fun modelInputMatchesOpenCv() {
        val cases = golden.getJSONArray("resize")
        for (i in 0 until cases.length()) {
            val case = cases.getJSONObject(i)
            val width = case.getInt("width")
            val height = case.getInt("height")
            val size = case.getInt("size")
            // The picture tools/make_golden.py draws.
            val luma = ByteArray(width * height)
            for (y in 0 until height) for (x in 0 until width) {
                luma[y * width + x] = ((x * x * 3 + y * 7 + ((x * y) % 97) * 5) and 255).toByte()
            }
            val out = FloatArray(size * size)
            AreaResizer(size).resize(luma, width, height, case.getInt("rotation"), out)
            val want = Base64.getDecoder().decode(case.getString("expected"))
            var worst = 0f
            var off = 0
            for (k in out.indices) {
                val difference = abs(out[k] - (want[k].toInt() and 255))
                worst = maxOf(worst, difference)
                if (difference > 0.5f) off++
            }
            // OpenCV rounds its own float sums: a value on a .5 edge may land one level away.
            val name = "${width}x$height -> $size turned ${case.getInt("rotation")}"
            check("$name: worst", worst <= 1.001f) { "$worst" }
            check("$name: values a level off", off == 0) { "$off of ${out.size}" }
        }
        done()
    }

    // ── The pass sent to the PC ──────────────────────────────────────────────

    @Test
    fun passMessageIsWhatThePcParses() {
        val case = golden.getJSONObject("pass")
        val pass = NextPass()
        pass.seq = case.getInt("seq")
        pass.valid[LEFT] = case.getJSONArray("valid").getBoolean(0)
        pass.valid[RIGHT] = case.getJSONArray("valid").getBoolean(1)
        case.getJSONArray("raw").doubles().forEachIndexed { i, v -> pass.raw[i] = v.toFloat() }
        pass.pupil[0] = case.getJSONArray("pupil").getDouble(0).toFloat()
        pass.pupil[1] = case.getJSONArray("pupil").getDouble(1).toFloat()
        val now = 5_000_000_000L
        pass.frameNs = now - case.getLong("age_ms") * 1_000_000L
        assertEquals("NEXT_ETVR_121126.onnx", NEXT_MODEL)
        assertArrayEquals(Base64.getDecoder().decode(case.getString("bytes")), passMessage(pass, now))
    }
}
