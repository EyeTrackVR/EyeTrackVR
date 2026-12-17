package org.eyetrackvr.quest

import android.app.NativeActivity
import android.app.PendingIntent
import android.content.Context
import android.content.Intent

class CalibrationActivity : NativeActivity() {
    override fun finish() {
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
        TrackerService.instance?.stopCalibration()
        super.onDestroy()
    }

    companion object {
        fun intent(context: Context, args: Array<String>): Intent =
            Intent(context, CalibrationActivity::class.java)
                .setAction(Intent.ACTION_MAIN)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .putExtra("args", args)
    }
}
