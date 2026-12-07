package org.eyetrackvr.quest

import android.app.NativeActivity
import android.app.PendingIntent
import android.content.Context
import android.content.Intent

/**
 * The Smart Calib dots, full headset: the desktop calibration overlay's code
 * (src/main/cpp) as an immersive activity. [SmartCalRun] drives it over UDP.
 */
class CalibrationActivity : NativeActivity() {
    /** The scene is done (the native side calls this): the panel comes back. */
    override fun finish() {
        // Horizon OS reopens a panel through Home; starting it directly from an immersive activity is unreliable.
        val panel = PendingIntent.getActivity(
            this, 0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        runCatching {
            startActivity(
                Intent(Intent.ACTION_MAIN)
                    .addCategory(Intent.CATEGORY_HOME)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    .putExtra("extra_launch_in_home_pending_intent", panel)
            )
        }
        super.finish()
    }

    override fun onDestroy() {
        // Closed from the system menu mid-run: the run must not wait for dots that will never show.
        TrackerService.instance?.stopCalibration()
        super.onDestroy()
    }

    companion object {
        /** Starts the scene with the desktop overlay's command line ([SmartCalRun.overlayArgs]). */
        fun intent(context: Context, args: Array<String>): Intent =
            Intent(context, CalibrationActivity::class.java)
                .setAction(Intent.ACTION_MAIN)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .putExtra("args", args)
    }
}
