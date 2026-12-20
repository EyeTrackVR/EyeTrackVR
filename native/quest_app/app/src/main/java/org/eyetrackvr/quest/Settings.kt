package org.eyetrackvr.quest

import android.content.Context
import android.content.SharedPreferences

// What the Quest does with its cameras
object Mode {
    const val STREAM = "stream" // send the pictures to the PC
    const val PC = "pc" // run the model here, the PC does the rest
    const val STANDALONE = "standalone" // track here, send to VRChat on this headset
    fun tracks(mode: String) = mode == PC || mode == STANDALONE
}

// The camera key of an eye the user chose to leave without a camera
const val CAMERA_NONE = "none"

/** The face camera's slot, after the two eyes: it has a camera key, nothing else. */
const val FACE = 2
private val SLOT_NAMES = arrayOf("left", "right", "face")

class Settings(context: Context) {
    val prefs: SharedPreferences = context.getSharedPreferences("etvr", Context.MODE_PRIVATE)

    var mode: String
        get() = prefs.getString("mode", "") ?: ""
        set(value) = prefs.edit().putString("mode", value).apply()

    var setupDone: Boolean
        get() = prefs.getBoolean("setup_done", false)
        set(value) = prefs.edit().putBoolean("setup_done", value).apply()

    // The PC the user confirmed; eye data goes nowhere else
    var pcName: String
        get() = prefs.getString("pc_name", "") ?: ""
        set(value) = prefs.edit().putString("pc_name", value).apply()

    // The camera of an eye or of [FACE]. Its key is [CAMERA_NONE], or empty to take whichever is free (an eye) or none (the face)
    fun camera(slot: Int): SavedCamera {
        val name = "camera_${SLOT_NAMES[slot]}"
        fun text(key: String) = prefs.getString(key, "") ?: ""
        return SavedCamera(text(name), text("${name}_serial"), text("${name}_port"))
    }

    fun setCamera(slot: Int, camera: SavedCamera) {
        val name = "camera_${SLOT_NAMES[slot]}"
        prefs.edit()
            .putString(name, camera.key)
            .putString("${name}_serial", camera.serial)
            .putString("${name}_port", camera.port)
            .apply()
    }

    fun rotation(side: Int): Int = prefs.getInt("rotation_${SIDE_NAMES[side]}", 0)

    fun setRotation(side: Int, degrees: Int) = prefs.edit().putInt("rotation_${SIDE_NAMES[side]}", degrees).apply()
}
