package org.eyetrackvr.quest

import android.Manifest
import android.app.Activity
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.Drawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.LayerDrawable
import android.graphics.drawable.StateListDrawable
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.Spinner
import android.widget.TextView

/**
 * The whole panel: the setup wizard (setup -> cameras -> PC or calibrate) and
 * one status page. It looks like the desktop app: ui_theme.py's dark colours,
 * sv_ttk's buttons and radio buttons, setup_wizard.py's page layout. All the
 * work happens in [TrackerService].
 */
class MainActivity : Activity() {
    private enum class Screen { MODE, CAMERAS, FACE, PC, CALIBRATE, STATUS }

    private lateinit var settings: Settings
    private val handler = Handler(Looper.getMainLooper())
    private var onTick: (() -> Unit)? = null
    private var tickMs = TICK_MS
    private var screen = Screen.MODE
    private val service get() = TrackerService.instance

    private val ticker = object : Runnable {
        override fun run() {
            if (service != null) onTick?.invoke()
            handler.postDelayed(this, tickMs)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        settings = Settings(this)
        val wanted = mutableListOf(Manifest.permission.CAMERA)
        if (hasUsbCameraPermission) wanted += USB_CAMERA
        if (Build.VERSION.SDK_INT >= 33) wanted += Manifest.permission.POST_NOTIFICATIONS
        val missing = wanted.filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isEmpty()) TrackerService.start(this) else requestPermissions(missing.toTypedArray(), 1)
        show(if (settings.setupDone && settings.mode.isNotEmpty()) Screen.STATUS else Screen.MODE)
    }

    /** Horizon OS (Quest) has its own permission for USB cameras; other headsets only know Android's. */
    private val hasUsbCameraPermission: Boolean by lazy {
        runCatching { packageManager.getPermissionInfo(USB_CAMERA, 0) }.isSuccess
    }

    private fun cameraBlocked(): Boolean =
        checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED ||
            (hasUsbCameraPermission && checkSelfPermission(USB_CAMERA) != PackageManager.PERMISSION_GRANTED)

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<String>, grantResults: IntArray) {
        // Started either way: serial trackers work without the camera permissions.
        TrackerService.start(this)
        // Cameras that were refused before the permission was given get another go.
        handler.postDelayed({ service?.restartCameras() }, 1500)
    }

    override fun onResume() {
        super.onResume()
        // Back from the calibration scene: its result is on the calibrate page.
        if (service?.calibrationShown == false && screen != Screen.CALIBRATE) show(Screen.CALIBRATE)
        handler.removeCallbacks(ticker)
        handler.post(ticker)
    }

    override fun onPause() {
        handler.removeCallbacks(ticker)
        super.onPause()
    }

    // ---- the desktop app's look --------------------------------------------

    private fun dp(value: Int) = (value * resources.displayMetrics.density).toInt()

    private fun label(content: CharSequence = "", muted: Boolean = false, small: Boolean = false) = TextView(this).apply {
        text = content
        textSize = if (small) CAPTION else BODY
        setTextColor(if (muted) MUTED else FG)
    }

    private fun fill(colour: Int, border: Int) = GradientDrawable().apply {
        cornerRadius = dp(4).toFloat()
        setColor(colour)
        setStroke(dp(1), border)
    }

    private fun states(vararg pairs: Pair<Int, Drawable>, rest: Drawable) = StateListDrawable().apply {
        for ((state, drawable) in pairs) addState(intArrayOf(state), drawable)
        addState(intArrayOf(), rest)
    }

    private fun colours(disabled: Int, pressed: Int, rest: Int) = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf(android.R.attr.state_pressed), intArrayOf()),
        intArrayOf(disabled, pressed, rest),
    )

    /** sv_ttk's TButton, or its Accent.TButton. */
    private fun button(label: CharSequence, accent: Boolean = false, onClick: () -> Unit) = Button(this).apply {
        text = label
        isAllCaps = false
        textSize = BODY
        typeface = Typeface.DEFAULT
        stateListAnimator = null
        minHeight = dp(36)
        minimumHeight = 0
        minWidth = dp(72)
        minimumWidth = 0
        setPadding(dp(14), dp(4), dp(14), dp(5))
        if (accent) {
            background = states(
                -android.R.attr.state_enabled to fill(0xFF3A393F.toInt(), 0xFF3A393F.toInt()),
                android.R.attr.state_pressed to fill(0xFF9584C4.toInt(), 0xFF9584C4.toInt()),
                rest = fill(ACCENT, 0xFFB9A6EF.toInt()),
            )
            setTextColor(colours(0xFF9A989F.toInt(), 0xFF463D5E.toInt(), BG))
        } else {
            background = states(
                -android.R.attr.state_enabled to fill(0xFF2A292E.toInt(), 0xFF2C2B30.toInt()),
                android.R.attr.state_pressed to fill(0xFF1F1E23.toInt(), 0xFF2C2B30.toInt()),
                rest = fill(0xFF252429.toInt(), 0xFF2C2B30.toInt()),
            )
            setTextColor(colours(0xFF717076.toInt(), 0xFFC3C1C8.toInt(), FG))
        }
        setOnClickListener { onClick() }
    }

    /** sv_ttk's TRadiobutton: an accent ring with a dark centre when chosen. */
    private fun radio(label: CharSequence) = RadioButton(this).apply {
        id = View.generateViewId()
        text = label
        textSize = BODY
        setTextColor(FG)
        val size = dp(20)
        val off = GradientDrawable().apply {
            shape = GradientDrawable.OVAL
            setColor(0xFF151419.toInt())
            setStroke(dp(1), 0xFF88868D.toInt())
            setSize(size, size)
        }
        val ring = GradientDrawable().apply {
            shape = GradientDrawable.OVAL
            setColor(ACCENT)
            setSize(size, size)
        }
        val centre = GradientDrawable().apply {
            shape = GradientDrawable.OVAL
            setColor(BG)
        }
        val on = LayerDrawable(arrayOf(ring, centre)).apply { setLayerInset(1, dp(5), dp(5), dp(5), dp(5)) }
        buttonDrawable = states(android.R.attr.state_checked to on, rest = off)
        background = null
        setPadding(dp(8), dp(6), 0, dp(2))
    }

    /** sv_ttk's TCombobox: a button-like box that drops a list. */
    private fun dropdown(onPick: (Int) -> Unit) = Spinner(this, Spinner.MODE_DROPDOWN).apply {
        background = states(
            android.R.attr.state_pressed to fill(0xFF1F1E23.toInt(), 0xFF2C2B30.toInt()),
            rest = fill(0xFF252429.toInt(), 0xFF2C2B30.toInt()),
        )
        setPopupBackgroundDrawable(fill(SURFACE, BORDER))
        setPadding(0, 0, 0, 0)
        onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
            override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) = onPick(position)
            override fun onNothingSelected(parent: AdapterView<*>?) {}
        }
    }

    /** The lines of a [dropdown]: the chosen one carries the arrow. */
    private fun choices(items: List<String>) = object : ArrayAdapter<String>(this, 0, items) {
        private fun line(text: String, vertical: Int) = label(text).apply {
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            setPadding(dp(12), dp(vertical), dp(12), dp(vertical))
        }

        override fun getView(position: Int, convertView: View?, parent: ViewGroup): View =
            line("${getItem(position)}  \u25BE", 8)

        override fun getDropDownView(position: Int, convertView: View?, parent: ViewGroup): View =
            line(getItem(position) ?: "", 11).apply { minWidth = dp(EYE) }
    }

    /** A radio choice's description: small, muted, under its label. */
    private fun description(content: CharSequence) = label(content, muted = true, small = true).apply {
        layoutParams = RadioGroup.LayoutParams(MATCH, WRAP).apply { marginStart = dp(28) }
    }

    private fun separator() = View(this).apply {
        setBackgroundColor(SEPARATOR)
        layoutParams = LinearLayout.LayoutParams(MATCH, dp(1)).apply {
            topMargin = dp(12)
            bottomMargin = dp(12)
        }
    }

    private fun row(build: LinearLayout.() -> Unit) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        build()
    }

    private fun spacer() = View(this).apply { layoutParams = LinearLayout.LayoutParams(0, 0, 1f) }

    private fun LinearLayout.add(view: View, top: Int = 0, start: Int = 0, width: Int = WRAP) {
        val params = (view.layoutParams as? LinearLayout.LayoutParams) ?: LinearLayout.LayoutParams(width, WRAP)
        params.topMargin = dp(top)
        if (start != 0) params.marginStart = dp(start)
        addView(view, params)
    }

    /**
     * setup_wizard.py's page: a fixed-width column with the header, the title,
     * the body, and a footer that stays at the bottom.
     */
    private fun page(
        header: (LinearLayout.() -> Unit)?, title: CharSequence,
        footer: LinearLayout.() -> Unit, body: LinearLayout.() -> Unit,
    ) {
        onTick = null
        tickMs = TICK_MS
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(24), dp(24), dp(24), dp(24))
            if (header != null) addView(row(header), LinearLayout.LayoutParams(MATCH, WRAP))
            add(TextView(this@MainActivity).apply {
                text = title
                textSize = TITLE
                setTextColor(HEADING)
            }, top = 2)
            val content = LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(0, dp(12), 0, 0)
                body()
            }
            addView(ScrollView(this@MainActivity).apply { addView(content) }, LinearLayout.LayoutParams(MATCH, 0, 1f))
            addView(separator())
            addView(row(footer), LinearLayout.LayoutParams(MATCH, WRAP))
        }
        setContentView(FrameLayout(this).apply {
            setBackgroundColor(BG)
            val width = minOf(dp(COLUMN), resources.displayMetrics.widthPixels)
            addView(column, FrameLayout.LayoutParams(width, MATCH, Gravity.CENTER_HORIZONTAL))
        })
    }

    private fun steps(): List<Screen> {
        // The face camera step only with more cameras than eyes (and while it is open, should one go).
        val face = (service?.cameras?.size ?: 0) > 2 || screen == Screen.FACE
        val cameras = if (face) listOf(Screen.CAMERAS, Screen.FACE) else listOf(Screen.CAMERAS)
        return listOf(Screen.MODE) + cameras + when (settings.mode) {
            Mode.PC -> listOf(Screen.PC)
            Mode.STANDALONE -> listOf(Screen.CALIBRATE)
            else -> emptyList<Screen>()
        }
    }

    /** The step after [step], decided now: a camera may have come or gone since its page opened. */
    private fun forward(step: Screen) {
        val steps = steps()
        val next = steps.getOrNull(steps.indexOf(step) + 1)
        if (next == null) finishSetup() else show(next)
    }

    /** One wizard step. Returns its Next (or Finish) button. */
    private fun wizardPage(step: Screen, title: Int, onNext: () -> Unit, body: LinearLayout.() -> Unit): Button {
        val steps = steps()
        val index = steps.indexOf(step)
        val last = step != Screen.MODE && index == steps.size - 1
        val next = button(getString(if (last) R.string.wizard_finish else R.string.wizard_next), accent = true, onClick = onNext)
        page(
            header = {
                addView(label(getString(R.string.wizard_title), muted = true, small = true))
                addView(spacer())
                addView(label(getString(R.string.wizard_step_of, index + 1, steps.size), muted = true, small = true))
            },
            title = getString(title),
            footer = {
                // Nothing to skip to before a setup has been chosen.
                if (settings.mode.isNotEmpty()) addView(button(getString(R.string.wizard_skip)) { finishSetup() })
                addView(spacer())
                add(button(getString(R.string.wizard_back)) { show(steps[index - 1]) }.apply { isEnabled = index > 0 })
                add(next, start = 8)
            },
            body = body,
        )
        return next
    }

    private fun show(next: Screen) {
        screen = next
        when (next) {
            Screen.MODE -> showMode()
            Screen.CAMERAS -> showCameras()
            Screen.FACE -> showFace()
            Screen.PC -> showPc()
            Screen.CALIBRATE -> showCalibrate()
            Screen.STATUS -> showStatus()
        }
    }

    private fun finishSetup() {
        settings.setupDone = true
        show(Screen.STATUS)
    }

    // ---- screens ---------------------------------------------------------

    private fun showMode() {
        // "Quest only" (Mode.STANDALONE) is not offered for now; everything behind it stays.
        val choices = listOf(
            Triple(Mode.STREAM, R.string.mode_stream, R.string.mode_stream_desc),
            Triple(Mode.PC, R.string.mode_pc, R.string.mode_pc_desc),
        )
        val group = RadioGroup(this)
        val ids = HashMap<Int, String>()
        lateinit var next: Button
        next = wizardPage(Screen.MODE, R.string.mode_title, onNext = {
            settings.mode = ids.getValue(group.checkedRadioButtonId)
            service?.refresh()
            show(Screen.CAMERAS)
        }) {
            addView(label(getString(R.string.mode_intro)))
            for ((mode, name, text) in choices) {
                val choice = radio(getString(name))
                ids[choice.id] = mode
                group.addView(choice, RadioGroup.LayoutParams(WRAP, WRAP).apply { topMargin = dp(6) })
                group.addView(description(getString(text)))
                if (mode == settings.mode) group.check(choice.id)
            }
            add(group, top = 4, width = MATCH)
        }
        next.isEnabled = group.checkedRadioButtonId != View.NO_ID
        group.setOnCheckedChangeListener { _, id -> next.isEnabled = id != View.NO_ID }
    }

    private fun showCameras() {
        val tracks = Mode.tracks(settings.mode)
        val previews = arrayOf(ImageView(this), ImageView(this))
        val captions = arrayOf(label(muted = true, small = true), label(muted = true, small = true))
        val bitmap = Array(2) { Bitmap.createBitmap(PREVIEW, PREVIEW, Bitmap.Config.ARGB_8888) }
        val resizers = Array(2) { AreaResizer(PREVIEW) }
        val plane = FloatArray(PREVIEW * PREVIEW)
        val pixels = IntArray(PREVIEW * PREVIEW)
        // The cameras each dropdown offers: "none" first, then what is plugged in.
        var keys = listOf(CAMERA_NONE)
        var listed: List<String>? = null
        fun chosen(side: Int) = keys.indexOf(settings.cameraKey(side)).coerceAtLeast(0)
        val pickers = Array(2) { side ->
            dropdown { position ->
                // Only the user's own pick: showing the current camera also lands here.
                if (position != chosen(side) && position < keys.size) service?.selectCamera(side, keys[position])
            }
        }

        val built = steps()
        val next = wizardPage(Screen.CAMERAS, R.string.cameras_title, onNext = { forward(Screen.CAMERAS) }) {
            addView(label(getString(if (tracks) R.string.cameras_intro_track else R.string.cameras_intro_stream)))
            // As wide as the two eyes, so Swap sits centred under them.
            add(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                addView(row {
                    gravity = Gravity.TOP
                    for (side in 0..1) {
                        val eye = LinearLayout(this@MainActivity).apply {
                            orientation = LinearLayout.VERTICAL
                            addView(label(getString(if (side == LEFT) R.string.camera_left else R.string.camera_right)))
                            addView(pickers[side], LinearLayout.LayoutParams(dp(EYE), WRAP).apply { topMargin = dp(4) })
                            previews[side].background = fill(SURFACE, BORDER)
                            previews[side].setPadding(dp(1), dp(1), dp(1), dp(1))
                            addView(previews[side], LinearLayout.LayoutParams(dp(EYE), dp(EYE)).apply { topMargin = dp(8) })
                            addView(captions[side], LinearLayout.LayoutParams(dp(EYE), WRAP).apply { topMargin = dp(4) })
                            if (tracks) {
                                add(button(getString(R.string.rotate)) {
                                    settings.setRotation(side, (settings.rotation(side) + 90) % 360)
                                }, top = 6)
                            }
                        }
                        add(eye, start = if (side == LEFT) 0 else 16)
                    }
                }, LinearLayout.LayoutParams(WRAP, WRAP)) // its own width, not the button's
                add(button(getString(R.string.swap)) { service?.swapCameras() }, top = 10)
            }, top = 12)
        }

        // The previews move at about 30 pictures a second; a picture is only drawn once.
        tickMs = PREVIEW_TICK_MS
        val drawn = arrayOfNulls<Frame>(2)
        val drawnRotation = IntArray(2)
        onTick = tick@{
            // A third camera plugged in adds the face step: the header and Next/Finish change with it.
            if (steps() != built) {
                show(Screen.CAMERAS)
                return@tick
            }
            val s = service!!
            var any = false
            val plugged = s.cameras
            val now = plugged.map { "${it.key} ${it.label}" }
            if (now != listed) {
                listed = now
                keys = listOf(CAMERA_NONE) + plugged.map { it.key }
                val names = listOf(getString(R.string.camera_choice_none)) + plugged.map { it.label }
                for (side in 0..1) pickers[side].adapter = choices(names)
            }
            for (side in 0..1) {
                if (pickers[side].selectedItemPosition != chosen(side)) pickers[side].setSelection(chosen(side))
                val camera = plugged.firstOrNull { it.key == settings.cameraKey(side) }
                val frame = s.hub.latest(side)
                val fps = s.hub.fps(side)
                val text = caption(s, side, camera, fps)
                if (captions[side].text.toString() != text) captions[side].text = text
                val shown = if (frame != null && fps > 0f) frame else null
                if (shown != null) any = true
                val rotation = if (tracks) settings.rotation(side) else 0
                if (shown === drawn[side] && rotation == drawnRotation[side] && previews[side].drawable != null) continue
                drawn[side] = shown
                drawnRotation[side] = rotation
                paint(shown, rotation, resizers[side], plane, pixels, bitmap[side], previews[side])
            }
            next.isEnabled = any
        }
    }

    /** What a camera of [slot] is doing, under its preview. */
    private fun caption(s: TrackerService, slot: Int, camera: CameraDevice?, fps: Float): String {
        val error = s.cameraError(slot)
        return when {
            camera == null -> getString(R.string.camera_none)
            error != null -> error
            fps <= 0f && camera.uvc && cameraBlocked() -> getString(R.string.camera_blocked)
            fps <= 0f -> s.cameraStatus(slot) ?: getString(R.string.camera_waiting)
            else -> getString(R.string.camera_fps, camera.label, fps.toInt())
        }
    }

    /** Draws [frame] (null: nothing) into a PREVIEW x PREVIEW preview. */
    private fun paint(
        frame: Frame?, rotation: Int, resizer: AreaResizer, plane: FloatArray, pixels: IntArray,
        bitmap: Bitmap, view: ImageView,
    ) {
        if (frame != null) {
            resizer.resize(frame, rotation, plane)
            for (i in pixels.indices) {
                val v = plane[i].toInt().coerceIn(0, 255)
                pixels[i] = Color.rgb(v, v, v)
            }
            bitmap.setPixels(pixels, 0, PREVIEW, 0, 0, PREVIEW, PREVIEW)
        } else {
            bitmap.eraseColor(SURFACE)
        }
        view.setImageBitmap(bitmap)
        view.invalidate()
    }

    private var address: String? = null
    private var addressMs = 0L

    private fun faceUrl(): String {
        // Looked up every few seconds, not on every tick.
        val now = System.currentTimeMillis()
        if (now - addressMs > 3000) {
            address = MjpegServer.localAddress()
            addressMs = now
        }
        return getString(R.string.face_url, address ?: "<headset IP>", MJPEG_PORT)
    }

    private fun showFace() {
        val preview = ImageView(this)
        val status = label(muted = true, small = true)
        val url = label(small = true)
        val bitmap = Bitmap.createBitmap(PREVIEW, PREVIEW, Bitmap.Config.ARGB_8888)
        val resizer = AreaResizer(PREVIEW)
        val plane = FloatArray(PREVIEW * PREVIEW)
        val pixels = IntArray(PREVIEW * PREVIEW)
        // "none" first, then the cameras neither eye uses.
        var keys = listOf(CAMERA_NONE)
        var listed: List<String>? = null
        fun chosen() = keys.indexOf(settings.cameraKey(FACE)).coerceAtLeast(0)
        val picker = dropdown { position ->
            if (position != chosen() && position < keys.size) service?.selectCamera(FACE, keys[position])
        }

        wizardPage(Screen.FACE, R.string.face_title, onNext = { forward(Screen.FACE) }) {
            addView(label(getString(R.string.face_intro)))
            add(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                addView(picker, LinearLayout.LayoutParams(dp(EYE), WRAP))
                preview.background = fill(SURFACE, BORDER)
                preview.setPadding(dp(1), dp(1), dp(1), dp(1))
                addView(preview, LinearLayout.LayoutParams(dp(EYE), dp(EYE)).apply { topMargin = dp(8) })
                addView(status, LinearLayout.LayoutParams(dp(EYE), WRAP).apply { topMargin = dp(4) })
            }, top = 12)
            add(url, top = 10, width = MATCH)
        }

        tickMs = PREVIEW_TICK_MS
        var drawn: Frame? = null
        onTick = {
            val s = service!!
            val eyes = setOf(settings.cameraKey(LEFT), settings.cameraKey(RIGHT))
            val free = s.cameras.filter { it.key !in eyes }
            val now = free.map { "${it.key} ${it.label}" }
            if (now != listed) {
                listed = now
                keys = listOf(CAMERA_NONE) + free.map { it.key }
                picker.adapter = choices(listOf(getString(R.string.camera_choice_none)) + free.map { it.label })
            }
            if (picker.selectedItemPosition != chosen()) picker.setSelection(chosen())
            val camera = free.firstOrNull { it.key == settings.cameraKey(FACE) }
            val fps = s.faceHub.fps(0)
            val text = caption(s, FACE, camera, fps)
            if (status.text.toString() != text) status.text = text
            val streaming = if (camera != null) faceUrl() else ""
            if (url.text.toString() != streaming) url.text = streaming
            val frame = s.faceHub.latest(0)
            val shown = if (frame != null && fps > 0f) frame else null
            if (shown !== drawn || preview.drawable == null) {
                drawn = shown
                paint(shown, 0, resizer, plane, pixels, bitmap, preview)
            }
        }
    }

    private fun showPc() {
        val group = RadioGroup(this)
        val searching = label(getString(R.string.pc_searching), muted = true)
        val names = HashMap<Int, String>()
        var shown: List<String>? = null
        var chosen = settings.pcName
        lateinit var next: Button
        next = wizardPage(Screen.PC, R.string.pc_title, onNext = {
            // Eye data goes to this PC and no other.
            settings.pcName = chosen
            finishSetup()
        }) {
            addView(label(getString(R.string.pc_intro)))
            add(searching, top = 10)
            add(group, top = 4, width = MATCH)
        }
        next.isEnabled = false
        group.setOnCheckedChangeListener { _, id ->
            names[id]?.let { chosen = it }
            next.isEnabled = id != View.NO_ID
        }
        onTick = {
            val pcs = service!!.link.pcs()
            val list = pcs.map { "${it.name}\n${it.address.hostAddress}" }
            if (list != shown) {
                shown = list
                searching.visibility = if (pcs.isEmpty()) View.VISIBLE else View.GONE
                group.clearCheck()
                group.removeAllViews()
                names.clear()
                for (pc in pcs) {
                    val choice = radio(pc.name)
                    names[choice.id] = pc.name
                    group.addView(choice, RadioGroup.LayoutParams(WRAP, WRAP).apply { topMargin = dp(6) })
                    group.addView(description(pc.address.hostAddress ?: ""))
                    if (pc.name == chosen) group.check(choice.id)
                }
            }
        }
    }

    private fun showCalibrate() {
        val status = label()
        var problem = 0
        lateinit var start: Button
        lateinit var clear: Button
        wizardPage(Screen.CALIBRATE, R.string.calibrate_title, onNext = { finishSetup() }) {
            addView(label(getString(R.string.calibrate_intro)))
            add(row {
                start = button(getString(R.string.calibrate_start)) {
                    val s = service
                    if (s != null) {
                        if (s.startCalibration()) {
                            // The dots take over the whole headset; this panel comes back with the result.
                            startActivity(CalibrationActivity.intent(this@MainActivity, SmartCalRun.overlayArgs(s.calibration.limits)))
                            finishAndRemoveTask()
                        } else {
                            problem = R.string.calibrate_busy
                        }
                    }
                }
                clear = button(getString(R.string.calibrate_clear)) { service?.calibration?.reset() }
                addView(start)
                add(clear, start = 8)
            }, top = 12)
            add(status, top = 12, width = MATCH)
        }
        onTick = {
            val s = service!!
            val run = s.smartCal
            val running = run != null && !run.finished
            if (!running) s.calibrationShown = true
            val eyes = s.hub.fps(LEFT) > 0f || s.hub.fps(RIGHT) > 0f
            val error = s.trackerError
            start.isEnabled = eyes && !running && error == null
            clear.visibility = if (s.calibration.calibrated()) View.VISIBLE else View.GONE
            status.setTextColor(if (error != null || problem != 0) DANGER else FG)
            status.text = when {
                error != null -> getString(R.string.status_error, error)
                problem != 0 -> getString(problem)
                !eyes -> getString(R.string.calibrate_no_eyes)
                run != null && run.finished && run.report.isNotEmpty() -> run.report
                s.calibration.calibrated() -> getString(R.string.calibrate_saved)
                else -> getString(R.string.calibrate_none)
            }
        }
    }

    private fun showStatus() {
        val headline = label()
        val hint = label(muted = true, small = true)
        val rates = label(muted = true, small = true)
        val face = label(muted = true, small = true)
        val mode = settings.mode
        page(
            header = null,
            title = getString(R.string.app_name),
            footer = {
                addView(button(getString(R.string.status_stop)) {
                    TrackerService.stop(this@MainActivity)
                    finishAndRemoveTask()
                })
                addView(spacer())
                add(button(getString(R.string.status_setup)) { show(Screen.MODE) })
                if (mode == Mode.STANDALONE) {
                    add(button(getString(R.string.status_calibrate), accent = true) { show(Screen.CALIBRATE) }, start = 8)
                }
            },
        ) {
            addView(headline)
            add(hint, top = 4, width = MATCH)
            add(rates, top = 10)
            add(face, top = 4, width = MATCH)
        }
        onTick = {
            val s = service!!
            val left = s.hub.fps(LEFT).toInt()
            val right = s.hub.fps(RIGHT).toInt()
            rates.text = getString(R.string.status_fps, left, right)
            val faceText = if (s.mjpeg.running) getString(R.string.status_face, s.faceHub.fps(0).toInt(), faceUrl()) else ""
            if (face.text.toString() != faceText) face.text = faceText
            val error = s.trackerError
            headline.setTextColor(if (error != null) DANGER else FG)
            when {
                left == 0 && right == 0 -> {
                    headline.text = getString(R.string.status_no_cameras)
                    hint.text = ""
                }
                error != null -> {
                    headline.text = getString(R.string.status_error, error)
                    hint.text = ""
                }
                mode == Mode.STREAM -> {
                    headline.text = getString(R.string.status_stream)
                    hint.text = getString(R.string.status_stream_hint)
                }
                mode == Mode.PC && s.link.subscribed() -> {
                    headline.text = getString(R.string.status_pc_sending, settings.pcName)
                    hint.text = getString(R.string.status_pc_sending_hint)
                }
                mode == Mode.PC -> {
                    headline.text = getString(R.string.status_pc_waiting, settings.pcName)
                    hint.text = getString(R.string.status_pc_hint)
                }
                else -> {
                    headline.text = getString(R.string.status_standalone)
                    hint.text = getString(R.string.status_standalone_hint)
                }
            }
        }
    }

    private companion object {
        const val PREVIEW = 160
        const val TICK_MS = 200L // how often a page looks at the service
        const val PREVIEW_TICK_MS = 33L // the cameras page: its previews
        const val EYE = 150 // an eye's column on the cameras page, in dp: both fit the panel without scrolling
        const val MATCH = ViewGroup.LayoutParams.MATCH_PARENT
        const val WRAP = ViewGroup.LayoutParams.WRAP_CONTENT

        // Horizon OS's permission for USB cameras; unknown elsewhere (see hasUsbCameraPermission).
        const val USB_CAMERA = "horizonos.permission.USB_CAMERA"

        // ui_theme.py DARK and sv_ttk's dark theme.
        val BG = 0xFF18171C.toInt()
        val FG = 0xFFEBE9F0.toInt()
        val MUTED = 0xFF9A98A2.toInt()
        val ACCENT = 0xFFB5A0EE.toInt()
        val HEADING = 0xFFFFFFFF.toInt()
        val DANGER = 0xFFFF8F8F.toInt()
        val SEPARATOR = 0xFF2A292E.toInt()
        val SURFACE = 0xFF211F27.toInt()
        val BORDER = 0xFF3D3A47.toInt()

        // setup_wizard.py: column width and font sizes.
        const val COLUMN = 680
        const val BODY = 14f
        const val CAPTION = 12f
        const val TITLE = 28f
    }
}
