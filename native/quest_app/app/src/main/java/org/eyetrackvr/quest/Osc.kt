package org.eyetrackvr.quest

import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer

/** Minimal OSC 1.0 message encoder (float, int, string and bool arguments). */
object Osc {
    fun message(address: String, vararg args: Any): ByteArray {
        val out = ByteArrayOutputStream(64)
        val tags = StringBuilder(",")
        for (arg in args) {
            tags.append(
                when (arg) {
                    is Float -> 'f'
                    is Int -> 'i'
                    is String -> 's'
                    is Boolean -> if (arg) 'T' else 'F'
                    else -> throw IllegalArgumentException("Unsupported OSC argument: $arg")
                }
            )
        }
        writeString(out, address)
        writeString(out, tags.toString())
        val four = ByteBuffer.allocate(4)
        for (arg in args) {
            four.clear()
            when (arg) {
                is Float -> out.write(four.putFloat(arg).array(), 0, 4)
                is Int -> out.write(four.putInt(arg).array(), 0, 4)
                is String -> writeString(out, arg)
                else -> Unit
            }
        }
        return out.toByteArray()
    }

    private fun writeString(out: ByteArrayOutputStream, text: String) {
        val bytes = text.toByteArray(Charsets.US_ASCII)
        out.write(bytes, 0, bytes.size)
        // NUL terminated, padded to a multiple of four.
        repeat(4 - bytes.size % 4) { out.write(0) }
    }
}
