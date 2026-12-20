package org.eyetrackvr.quest

import org.junit.Assert.assertEquals
import org.junit.Test

// Which camera is the left eye's, the right eye's and the face's, each time the cameras are plugged in
class CameraBindingTest {
    private val eye = "1a86:5678:Eye camera"
    private val face = "0c45:6366:Face camera"
    private val none = SavedCamera(CAMERA_NONE)
    private val unset = SavedCamera("")

    // Cameras as "model/serial/port" in the order they were plugged in ("?": serial not read yet)
    private fun plugged(vararg cameras: String): List<CameraId> {
        val parts = cameras.map { it.split('/') }
        return cameraIds(parts.map { it[0] }, parts.map { if (it[1] == "?") null else it[1] }, parts.map { it[2] })
    }

    // The port of each slot's camera, "-" for none
    private fun ports(saved: List<SavedCamera>, plugged: List<CameraId>): List<String> =
        bindCameras(saved, plugged).cameras.map { if (it < 0) "-" else plugged[it].port }

    @Test
    fun eyesNeverChosenTakeTheFreeCamerasAndTheFaceTakesNone() {
        val cameras = plugged("$eye//a", "$eye//b", "$face//c")
        assertEquals(listOf("a", "b", "-"), ports(listOf(unset, unset, unset), cameras))
        assertEquals(listOf("-", "a", "-"), ports(listOf(none, unset, unset), cameras))
    }

    @Test
    fun oneEyeCameraAndAFaceCameraStayWhatTheyAre() {
        val saved = listOf(SavedCamera("$eye#1", "E1"), none, SavedCamera("$face#1"))
        assertEquals(listOf("b", "-", "a"), ports(saved, plugged("$face//a", "$eye/E1/b")))
        // Waking up, the face camera is back first: the eye waits for its own
        assertEquals(listOf("-", "-", "a"), ports(saved, plugged("$face//a")))
    }

    @Test
    fun aSerialNumberTellsIdenticalCamerasApartWhateverOrderTheyComeBackIn() {
        val saved = listOf(SavedCamera("$eye#1", "L"), SavedCamera("$eye#2", "R"), none)
        assertEquals(listOf("a", "b", "-"), ports(saved, plugged("$eye/L/a", "$eye/R/b")))
        assertEquals(listOf("b", "a", "-"), ports(saved, plugged("$eye/R/a", "$eye/L/b")))
        assertEquals(listOf("-", "a", "-"), ports(saved, plugged("$eye/R/a")))
    }

    @Test
    fun aCameraThatIsNotPluggedInIsNotReplaced() {
        val saved = listOf(SavedCamera("$eye#1", "L"), none, unset)
        assertEquals(listOf("-", "-", "-"), ports(saved, plugged("$face//a")))
        // Nor by an identical camera that is known to be another one
        assertEquals(listOf("-", "-", "-"), ports(saved, plugged("$eye/X/a")))
    }

    @Test
    fun serialNumbersAreReadBeforeIdenticalCamerasAreGivenAway() {
        val saved = listOf(SavedCamera("$eye#1", "L"), unset, none)
        val cameras = plugged("$eye/?/a", "$eye/?/b")
        val binding = bindCameras(saved, cameras)
        assertEquals(listOf(-1, -1, -1), binding.cameras.toList())
        assertEquals(listOf(0, 1), binding.unread)
        // Read: the left eye has its own, the eye never chosen the other
        assertEquals(listOf("b", "a", "-"), ports(saved, plugged("$eye/R/a", "$eye/L/b")))
    }

    @Test
    fun aCameraThatStayedPluggedInKeepsItsEye() {
        val saved = listOf(SavedCamera("$eye#1", "", "a"), SavedCamera("$eye#2", "", "b"), none)
        // The left one was plugged in again: it is now the second of the two
        assertEquals(listOf("-", "b", "-"), ports(saved, plugged("$eye//b")))
        assertEquals(listOf("c", "b", "-"), ports(saved, plugged("$eye//b", "$eye//c")))
        // No access yet to read a serial number: still the camera that was there
        assertEquals(listOf("-", "b", "-"), ports(saved, plugged("$eye/?/b")))
    }

    @Test
    fun withoutSerialNumbersIdenticalCamerasGoByTheirPlace() {
        // Swapped by the user: the left eye has the second one
        val saved = listOf(SavedCamera("$eye#2", "", "old"), SavedCamera("$eye#1", "", "older"), none)
        assertEquals(listOf("b", "a", "-"), ports(saved, plugged("$eye//a", "$eye//b")))
        // A third identical camera nobody uses is left alone
        val one = listOf(SavedCamera("$eye#2"), none, none)
        assertEquals(listOf("b", "-", "-"), ports(one, plugged("$eye//a", "$eye//b")))
        // Only one of them left: it is the first now
        assertEquals(listOf("a", "-", "-"), ports(one, plugged("$eye//a")))
    }

    @Test
    fun camerasSavedBeforeSerialNumbersWereKeepTheirEyes() {
        val saved = listOf(SavedCamera("$eye#2"), SavedCamera("$eye#1"), SavedCamera("$face#1"))
        assertEquals(listOf("b", "a", "c"), ports(saved, plugged("$eye/R/a", "$eye/L/b", "$face/F/c")))
    }

    @Test
    fun aPortFromBeforeDoesNotBeatTheSerialNumber() {
        // The address the left camera had now belongs to the right one
        val saved = listOf(SavedCamera("$eye#1", "L", "a"), SavedCamera("$eye#2", "R", "b"), none)
        assertEquals(listOf("b", "a", "-"), ports(saved, plugged("$eye/R/a", "$eye/L/b")))
    }

    @Test
    fun aNameTellsCamerasApartThatShareASerialNumber() {
        // The same vendor, product and serial number: only the names differ
        val one = "1a86:5678:Camera A"
        val two = "1a86:5678:Camera B"
        val saved = listOf(SavedCamera("$one#1", "SN0001"), SavedCamera("$two#1", "SN0001"), none)
        assertEquals(listOf("a", "b", "-"), ports(saved, plugged("$one/SN0001/a", "$two/SN0001/b")))
        assertEquals(listOf("b", "a", "-"), ports(saved, plugged("$two/SN0001/a", "$one/SN0001/b")))
        // Each keeps its serial number: it is only dropped between cameras of the same name
        assertEquals(listOf("SN0001", "SN0001"), plugged("$two/SN0001/a", "$one/SN0001/b").map { it.serial })
        // Only one of them back: the other eye does not take it
        assertEquals(listOf("-", "a", "-"), ports(saved, plugged("$two/SN0001/a")))
    }

    @Test
    fun aSerialNumberIdenticalCamerasShareCountsAsNone() {
        val cameras = plugged("$eye/SN0001/a", "$eye/SN0001/b", "$face/SN0001/c", "$eye/?/d")
        assertEquals(listOf("", "", "SN0001", null), cameras.map { it.serial })
        assertEquals(listOf("$eye#1", "$eye#2", "$face#1", "$eye#3"), cameras.map { it.key })
        // The eye that saved it while its camera was the only one plugged in still has a camera
        val saved = listOf(SavedCamera("$eye#1", "SN0001"), SavedCamera("$eye#2"), none)
        assertEquals(listOf("a", "b", "-"), ports(saved, plugged("$eye/SN0001/a", "$eye/SN0001/b")))
    }
}
