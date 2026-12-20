package org.eyetrackvr.quest

// What tells one plugged-in camera from the others
class CameraId(
    // Vendor, product and name: the same for identical cameras
    val model: String,
    // Its place among the identical ones plugged in now, from 1, in the order they were plugged in
    val ordinal: Int,
    // Its USB serial number. Empty: it has none, or an identical camera has the same. Null: not read yet
    val serial: String?,
    // Where it is plugged in (boot and USB address): the same until it is unplugged, new after that
    val port: String,
) {
    val key: String get() = "$model#$ordinal"
}

// The camera a slot was given. [key] is a [CameraId.key], [CAMERA_NONE], or empty for a slot never chosen
class SavedCamera(val key: String, val serial: String = "", val port: String = "") {
    val wanted: Boolean get() = key.isNotEmpty() && key != CAMERA_NONE
    val model: String get() = key.substringBeforeLast('#')
    val ordinal: Int get() = key.substringAfterLast('#').toIntOrNull() ?: 1
}

// [cameras]: for each slot the index of its camera among the plugged-in ones, -1 for none.
// [unread]: cameras whose serial number has to be read before the slots waiting on them get one
class CameraBinding(val cameras: IntArray, val unread: List<Int>)

// The plugged-in cameras in the order they were plugged in, from what USB says of each
fun cameraIds(models: List<String>, serials: List<String?>, ports: List<String>): List<CameraId> {
    val seen = HashMap<String, Int>()
    return models.indices.map { i ->
        val ordinal = (seen[models[i]] ?: 0) + 1
        seen[models[i]] = ordinal
        val serial = serials[i]?.trim()
        // A serial number identical cameras share (cheap ones do) tells them no better apart than none
        val shared = !serial.isNullOrEmpty() &&
            models.indices.any { it != i && models[it] == models[i] && serials[it]?.trim() == serial }
        CameraId(models[i], ordinal, if (shared) "" else serial, ports[i])
    }
}

// Which plugged-in camera each slot (left, right, face) gets. A slot keeps the camera it was given:
// the one still plugged in where it was, else the one with its serial number, else, for cameras
// without one, the one at its place among the identical ones. A camera that is not plugged in is
// waited for, never replaced: only an eye that was never chosen takes whichever camera is free
fun bindCameras(saved: List<SavedCamera>, plugged: List<CameraId>): CameraBinding {
    val cameras = IntArray(saved.size) { -1 }
    val taken = BooleanArray(plugged.size)
    fun give(slot: Int, camera: Int) {
        cameras[slot] = camera
        taken[camera] = true
    }
    fun waiting() = saved.indices.filter { saved[it].wanted && cameras[it] < 0 }
    fun free(model: String) = plugged.indices.filter { !taken[it] && plugged[it].model == model }

    // Not unplugged since: the same camera, whatever came or went around it
    for (slot in waiting()) {
        val want = saved[slot]
        if (want.port.isEmpty()) continue
        free(want.model).firstOrNull {
            val serial = plugged[it].serial
            plugged[it].port == want.port && (serial.isNullOrEmpty() || want.serial.isEmpty() || serial == want.serial)
        }?.let { give(slot, it) }
    }
    for (slot in waiting()) {
        val want = saved[slot]
        if (want.serial.isEmpty()) continue
        free(want.model).firstOrNull { plugged[it].serial == want.serial }?.let { give(slot, it) }
    }

    val unread = ArrayList<Int>()
    for (model in waiting().map { saved[it].model }.distinct()) {
        // One of these may be a camera another slot knows by its serial number: find out first
        val unknown = free(model).filter { plugged[it].serial == null }
        if (unknown.isNotEmpty()) {
            unread += unknown
            continue
        }
        // A camera with a serial number other than the slot's is another camera
        fun fits(slot: Int, camera: Int) = saved[slot].serial.isEmpty() || plugged[camera].serial.isNullOrEmpty()
        val slots = waiting().filter { saved[it].model == model }.sortedBy { saved[it].ordinal }
        for (slot in slots) {
            free(model).firstOrNull { fits(slot, it) && plugged[it].ordinal == saved[slot].ordinal }?.let { give(slot, it) }
        }
        // Fewer of them plugged in than when the slot was chosen: the places have moved up
        for (slot in slots) {
            if (cameras[slot] < 0) free(model).firstOrNull { fits(slot, it) }?.let { give(slot, it) }
        }
    }

    // The face camera is only ever chosen
    for (slot in saved.indices) {
        if (slot >= FACE || saved[slot].key.isNotEmpty()) continue
        plugged.indices.firstOrNull { !taken[it] && it !in unread }?.let { give(slot, it) }
    }
    return CameraBinding(cameras, unread)
}
