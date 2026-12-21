package org.eyetrackvr.quest

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayOutputStream

/** hmd-etvr-face.local on the wire: what a PC's mDNS resolver asks and must be told. */
class MdnsTest {
    private val ip = byteArrayOf(192.toByte(), 168.toByte(), 1, 42)
    private val answers = MdnsAnswers("hmd-etvr-face", ip)

    private fun name(vararg labels: String) = ByteArrayOutputStream().apply {
        for (label in labels) {
            write(label.length)
            write(label.toByteArray())
        }
        write(0)
    }.toByteArray()

    private val ours = name("hmd-etvr-face", "local")

    private fun query(id: Int, vararg questions: ByteArray): ByteArray = ByteArrayOutputStream().apply {
        write(byteArrayOf((id shr 8).toByte(), id.toByte(), 0, 0, 0, questions.size.toByte(), 0, 0, 0, 0, 0, 0))
        for (q in questions) write(q)
    }.toByteArray()

    private fun question(name: ByteArray, type: Int, cls: Int = 1) =
        name + byteArrayOf((type shr 8).toByte(), type.toByte(), (cls shr 8).toByte(), cls.toByte())

    private fun reply(query: ByteArray, legacy: Boolean = false) = answers.answer(query, query.size, legacy)

    @Test
    fun anAQuestionGetsTheAddressSentToEveryone() {
        val r = reply(query(0, question(ours, 1)))!!
        val expected = byteArrayOf(0, 0, 0x84.toByte(), 0, 0, 0, 0, 1, 0, 0, 0, 0) + ours +
            byteArrayOf(0, 1, 0x80.toByte(), 1, 0, 0, 0, 120, 0, 4) + ip
        assertArrayEquals(expected, r.bytes)
        assertFalse(r.unicast)
    }

    @Test
    fun otherNamesAndOtherRespondersAreIgnored() {
        assertNull(reply(query(0, question(name("other", "local"), 1))))
        val response = query(0, question(ours, 1)).also { it[2] = 0x84.toByte() }
        assertNull(reply(response))
    }

    @Test
    fun aCompressedNameIsRecognised() {
        // Second question: "hmd-etvr-face" then a pointer to the first question's "local" (offset 12 + 6).
        val first = question(name("other", "local"), 1)
        val second = byteArrayOf(13) + "hmd-etvr-face".toByteArray() + byteArrayOf(0xC0.toByte(), 18, 0, 1, 0, 1)
        assertTrue(reply(query(0, first, second))!!.bytes.takeLast(4) == ip.toList())
    }

    @Test
    fun anAaaaQuestionIsToldThereIsOnlyA() {
        val bytes = reply(query(0, question(ours, 28)))!!.bytes
        assertEquals(listOf<Byte>(0, 1, 0, 0, 0, 1), bytes.slice(6..11)) // one answer, one additional
        val type = 12 + ours.size
        assertEquals(listOf<Byte>(0, 47), bytes.slice(type..type + 1)) // NSEC
        assertEquals(ip.toList(), bytes.takeLast(4))
    }

    @Test
    fun aPlainDnsQueryGetsItsIdAndQuestionBackWithoutCacheFlush() {
        val q = question(ours, 1)
        val bytes = reply(query(0x1234, q), legacy = true)!!.let {
            assertTrue(it.unicast)
            it.bytes
        }
        assertEquals(listOf<Byte>(0x12, 0x34, 0x84.toByte(), 0, 0, 1, 0, 1), bytes.slice(0..7))
        assertEquals(q.toList(), bytes.slice(12 until 12 + q.size))
        val cls = 12 + q.size + ours.size + 2
        assertEquals(listOf<Byte>(0, 1, 0, 0, 0, 10), bytes.slice(cls..cls + 5)) // class IN, TTL 10
    }
}
