package org.eyetrackvr.quest

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.DataInputStream
import java.net.InetAddress
import java.net.Socket

/** The face camera's HTTP MJPEG stream, as a viewer (OpenCV, a browser) reads it. */
class MjpegTest {
    private class Face : StreamFrames {
        private val lock = Object()
        private var frame: StreamFrame? = null
        private var count = 0L

        fun put(name: String) = synchronized(lock) {
            frame = object : StreamFrame {
                override val timeNs = 0L
                override fun jpeg(quality: Int) = name.toByteArray()
            }
            count++
            lock.notifyAll()
        }

        override fun awaitAny(after: Long, timeoutMs: Long): Long = synchronized(lock) {
            if (count == after) lock.wait(timeoutMs)
            count
        }

        override fun latest(side: Int) = synchronized(lock) { frame }
        override fun count(side: Int) = synchronized(lock) { count }
    }

    private val face = Face()
    private val server = MjpegServer(face, port = 0, address = InetAddress.getLoopbackAddress()).apply { start() }

    @After
    fun close() = server.stop()

    private class Viewer(port: Int, path: String) {
        val socket = Socket(InetAddress.getLoopbackAddress(), port).apply { soTimeout = 2000 }
        val input = DataInputStream(socket.getInputStream())

        init {
            socket.getOutputStream().write("GET $path HTTP/1.1\r\nHost: x\r\n\r\n".toByteArray())
        }

        fun line(): String {
            val out = StringBuilder()
            while (true) {
                val c = input.read()
                if (c < 0 || c == '\n'.code) return out.toString().trimEnd('\r')
                out.append(c.toChar())
            }
        }

        fun headers(): List<String> = generateSequence { line() }.takeWhile { it.isNotEmpty() }.toList()

        fun picture(): String {
            assertEquals("--${MjpegServer.BOUNDARY}", line())
            val length = headers().first { it.startsWith("Content-Length:") }.substringAfter(':').trim().toInt()
            val bytes = ByteArray(length)
            input.readFully(bytes)
            line()
            return String(bytes)
        }
    }

    @Test
    fun aViewerGetsEachNewPictureAsAPart() {
        face.put("a")
        val viewer = Viewer(server.boundPort, "/")
        val status = viewer.headers()
        assertEquals("HTTP/1.0 200 OK", status[0])
        assertTrue(status.contains("Content-Type: multipart/x-mixed-replace; boundary=${MjpegServer.BOUNDARY}"))
        assertEquals("a", viewer.picture())
        face.put("b")
        assertEquals("b", viewer.picture())
    }

    @Test
    fun aViewerThatLeftDoesNotStopTheNext() {
        face.put("a")
        Viewer(server.boundPort, "/face").apply { headers(); picture(); socket.close() }
        face.put("b")
        val next = Viewer(server.boundPort, "/face")
        next.headers()
        assertEquals("b", next.picture())
    }

    @Test
    fun otherPathsAreNotFound() {
        assertEquals("HTTP/1.0 404 Not Found", Viewer(server.boundPort, "/favicon.ico").line())
    }
}
