package org.eyetrackvr.quest

import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.DataInputStream
import java.net.InetAddress
import java.net.Socket
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.util.Base64

/** The camera stream to the PC: what is on the wire, and that a slow link drops pictures instead of delaying them. */
class StreamTest {
    /** Cameras whose pictures are their own name and the quality they were encoded at. */
    private class Cameras : StreamFrames {
        private val lock = Object()
        private val frames = arrayOfNulls<StreamFrame>(2)
        private val counts = LongArray(2)

        fun put(side: Int, name: String, timeNs: Long = 0L) = synchronized(lock) {
            frames[side] = object : StreamFrame {
                override val timeNs = timeNs
                override fun jpeg(quality: Int) = "$name@$quality".toByteArray()
            }
            counts[side]++
            lock.notifyAll()
        }

        override fun awaitAny(after: Long, timeoutMs: Long): Long = synchronized(lock) {
            if (counts[0] + counts[1] == after) lock.wait(timeoutMs)
            counts[0] + counts[1]
        }

        override fun latest(side: Int) = synchronized(lock) { frames[side] }
        override fun count(side: Int) = synchronized(lock) { counts[side] }
    }

    private class Received(val side: Int, val codec: Int, val seq: Int, val captureUs: Long, val picture: String)

    private val cameras = Cameras()
    private val server = StreamServer(cameras, port = 0, address = InetAddress.getLoopbackAddress()).apply { start() }
    private val pc = Socket(InetAddress.getLoopbackAddress(), server.boundPort).apply { soTimeout = 2000 }
    private val input = DataInputStream(pc.getInputStream())

    @After
    fun close() {
        pc.close()
        server.stop()
    }

    private fun hello(eyes: Int) = pc.getOutputStream().write(byteArrayOf('E'.code.toByte(), 'T'.code.toByte(), 'V'.code.toByte(), 'S'.code.toByte(), 1, eyes.toByte(), 0, 0))

    private fun ack(seq: Int) = pc.getOutputStream().write(ByteBuffer.allocate(4).putInt(seq).array())

    private fun read(): Received {
        val header = ByteArray(STREAM_HEADER)
        input.readFully(header)
        val b = ByteBuffer.wrap(header)
        assertEquals(1, b.get().toInt())
        val side = b.get().toInt()
        val codec = b.get().toInt()
        b.get()
        val seq = b.getInt()
        val captureUs = b.getLong()
        b.getLong()
        val picture = ByteArray(b.getInt())
        input.readFully(picture)
        return Received(side, codec, seq, captureUs, String(picture))
    }

    private fun nothingArrives(): Boolean {
        pc.soTimeout = 300
        return try {
            input.readByte()
            false
        } catch (e: SocketTimeoutException) {
            true
        } finally {
            pc.soTimeout = 2000
        }
    }

    @Test
    fun aFrameIsWhatThePcParses() {
        val case = JSONObject(javaClass.getResource("/golden.json")!!.readText()).getJSONObject("stream")
        val picture = Base64.getDecoder().decode(case.getString("picture"))
        val frame = streamFrame(case.getInt("side"), case.getInt("seq"), case.getLong("capture_ns"), case.getLong("send_ns"), picture)
        assertArrayEquals(Base64.getDecoder().decode(case.getString("bytes")), frame)
        assertEquals(case.getInt("header"), STREAM_HEADER)
    }

    @Test
    fun aSlowLinkDropsPicturesInsteadOfDelayingThem() {
        hello(3)
        cameras.put(LEFT, "1", timeNs = 7_000_000L)
        val first = read()
        assertEquals("1@75", first.picture)
        assertEquals(listOf(LEFT, 1, 1, 7000L), listOf(first.side, first.codec, first.seq, first.captureUs))
        cameras.put(LEFT, "2")
        assertEquals("2@75", read().picture)
        // Two of this eye's frames are unanswered: the next pictures stay on the Quest.
        for (name in listOf("3", "4", "5")) cameras.put(LEFT, name)
        assertTrue(nothingArrives())
        // The other eye is not held up by it.
        cameras.put(RIGHT, "r1")
        val right = read()
        assertEquals(listOf(RIGHT, 3, "r1@75"), listOf(right.side, right.seq, right.picture))
        // The PC answers: the newest picture goes out, the skipped ones never do, and it is made smaller.
        ack(2)
        val newest = read()
        assertEquals(listOf(LEFT, 4, "5@65"), listOf(newest.side, newest.seq, newest.picture))
        assertTrue(nothingArrives())
    }

    @Test
    fun onlyTheEyesThePcAskedForAreSent() {
        hello(2)
        cameras.put(LEFT, "l")
        cameras.put(RIGHT, "r")
        assertEquals(RIGHT, read().side)
        assertTrue(nothingArrives())
    }

    @Test
    fun aStrangerIsHungUpOn() {
        pc.getOutputStream().write("GET /left".toByteArray())
        val got = try {
            input.read()
        } catch (e: java.net.SocketException) {
            -1 // closed with our request unread: a reset
        }
        assertEquals(-1, got)
    }

    @Test
    fun theWindowCountsEachEyeAndSurvivesTheCounterWrapping() {
        val window = StreamWindow()
        window.sent(LEFT, Int.MAX_VALUE, 0L)
        assertTrue(window.canSend(LEFT))
        window.sent(LEFT, Int.MIN_VALUE, 0L) // the frame after it
        assertFalse(window.canSend(LEFT))
        assertTrue(window.canSend(RIGHT))
        window.acked(Int.MAX_VALUE)
        assertTrue(window.canSend(LEFT))
        assertFalse(window.stalled(2_000_000_000L))
        assertTrue(window.stalled(4_000_000_000L))
        window.acked(Int.MIN_VALUE)
        assertFalse(window.stalled(4_000_000_000L))
    }

    @Test
    fun qualityFollowsTheLink() {
        val quality = StreamQuality()
        val second = 1_000_000_000L
        quality.dropped(0L)
        quality.dropped(second / 10) // the same hiccup
        assertEquals(65, quality.current)
        quality.dropped(second)
        quality.dropped(2 * second)
        quality.dropped(3 * second)
        assertEquals(StreamQuality.MIN, quality.current)
        quality.sent(4 * second) // not calm for long enough yet
        assertEquals(StreamQuality.MIN, quality.current)
        for (i in 5..20) quality.sent(i * second)
        assertEquals(StreamQuality.MAX, quality.current)
    }
}
