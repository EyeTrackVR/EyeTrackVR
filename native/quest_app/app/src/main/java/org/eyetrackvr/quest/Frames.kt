package org.eyetrackvr.quest

import android.graphics.BitmapFactory
import android.graphics.ImageFormat
import android.graphics.Rect
import android.graphics.YuvImage
import java.io.ByteArrayOutputStream

const val LEFT = 0
const val RIGHT = 1
val SIDE_NAMES = arrayOf("left", "right")

/**
 * One camera picture. [luma] starts with width*height brightness bytes; for a
 * UVC camera it is the whole NV21 buffer, for a camera that sends JPEG the
 * decoded picture. A JPEG is only decoded when something looks at the picture
 * (the tracker, the cameras page): streaming to the PC sends it as it came.
 * A JPEG that cannot be decoded has no size and no brightness.
 */
class Frame(
    pixels: ByteArray?,
    pixelsWidth: Int,
    pixelsHeight: Int,
    override val timeNs: Long,
    private val nv21: Boolean,
    private val ownJpeg: ByteArray?,
) : StreamFrame {
    private class Picture(val luma: ByteArray, val width: Int, val height: Int)

    private val picture: Picture by lazy {
        if (pixels != null) Picture(pixels, pixelsWidth, pixelsHeight) else decode() ?: Picture(ByteArray(0), 0, 0)
    }
    val luma: ByteArray get() = picture.luma
    val width: Int get() = picture.width
    val height: Int get() = picture.height
    private var gray = false

    /** A camera's own JPEG, decoded on first use. */
    constructor(jpeg: ByteArray, timeNs: Long) : this(null, 0, 0, timeNs, false, jpeg)

    private fun decode(): Picture? {
        val jpeg = ownJpeg ?: return null
        val bitmap = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size) ?: return null
        val w = bitmap.width
        val h = bitmap.height
        val colours = IntArray(w * h)
        bitmap.getPixels(colours, 0, w, 0, 0, w, h)
        bitmap.recycle()
        val luma = ByteArray(w * h)
        for (i in colours.indices) {
            val p = colours[i]
            luma[i] = ((((p shr 16) and 0xFF) * 77 + ((p shr 8) and 0xFF) * 150 + (p and 0xFF) * 29) shr 8).toByte()
        }
        return Picture(luma, w, h)
    }

    /**
     * The picture as JPEG: the tracker's own bytes when it sent JPEG, else
     * encoded now. The cameras are infrared, so the colour planes are levelled
     * first: they then cost a byte or so per 16x16 block instead of carrying
     * the camera's colour noise.
     */
    @Synchronized
    override fun jpeg(quality: Int): ByteArray? {
        ownJpeg?.let { return it }
        if (!nv21) return null
        if (!gray) {
            java.util.Arrays.fill(luma, width * height, luma.size, 128.toByte())
            gray = true
        }
        val out = ByteArrayOutputStream(width * height / 8)
        YuvImage(luma, ImageFormat.NV21, width, height, null).compressToJpeg(Rect(0, 0, width, height), quality, out)
        return out.toByteArray()
    }
}

/** The newest frame of each eye, with a counter so readers can wait for the next one. */
class FrameHub : StreamFrames {
    private val lock = Object()
    private val frames = arrayOfNulls<Frame>(2)
    private val counts = LongArray(2)
    private val rateStart = LongArray(2)
    private val rateCount = IntArray(2)
    private val rates = FloatArray(2)

    fun put(side: Int, frame: Frame) {
        synchronized(lock) {
            frames[side] = frame
            counts[side]++
            rateCount[side]++
            val elapsed = frame.timeNs - rateStart[side]
            if (elapsed >= 1_000_000_000L) {
                rates[side] = rateCount[side] * 1e9f / elapsed
                rateStart[side] = frame.timeNs
                rateCount[side] = 0
            }
            lock.notifyAll()
        }
    }

    fun clear(side: Int) {
        synchronized(lock) {
            frames[side] = null
            rates[side] = 0f
            rateCount[side] = 0
        }
    }

    override fun latest(side: Int): Frame? = synchronized(lock) { frames[side] }

    override fun count(side: Int): Long = synchronized(lock) { counts[side] }

    /** Frames per second of [side]; 0 once its camera has gone quiet. */
    fun fps(side: Int): Float = synchronized(lock) {
        val frame = frames[side] ?: return 0f
        if (System.nanoTime() - frame.timeNs > 1_000_000_000L) 0f else rates[side]
    }

    /** Blocks until either eye has a new frame, or the timeout passes. Returns the new total. */
    override fun awaitAny(after: Long, timeoutMs: Long): Long = synchronized(lock) {
        if (counts[0] + counts[1] == after) lock.wait(timeoutMs)
        counts[0] + counts[1]
    }
}

/**
 * A camera picture squashed to a size x size square the way the desktop app
 * feeds NEXT: cv2.resize(..., INTER_AREA) (every source pixel weighted by how
 * much of it falls in the target pixel, rounded to a whole brightness level),
 * then turned by the camera rotation in quarter turns counter-clockwise.
 * One per user: it keeps its buffers.
 */
class AreaResizer(val size: Int) {
    private class Table(val start: IntArray, val index: IntArray, val weight: FloatArray)

    private var tableX: Table? = null
    private var tableY: Table? = null
    private var tableW = 0
    private var tableH = 0
    private var rows = FloatArray(0)
    private val square = FloatArray(size * size)

    /** OpenCV's computeResizeAreaTab. */
    private fun table(source: Int): Table {
        val scale = source.toDouble() / size
        val start = IntArray(size + 1)
        val index = ArrayList<Int>()
        val weight = ArrayList<Float>()
        for (d in 0 until size) {
            val f1 = d * scale
            val f2 = f1 + scale
            val cell = minOf(scale, source - f1)
            val s2 = minOf(kotlin.math.floor(f2).toInt(), source - 1)
            val s1 = minOf(kotlin.math.ceil(f1).toInt(), s2)
            if (s1 - f1 > 1e-3) {
                index += s1 - 1
                weight += ((s1 - f1) / cell).toFloat()
            }
            for (s in s1 until s2) {
                index += s
                weight += (1.0 / cell).toFloat()
            }
            if (f2 - s2 > 1e-3) {
                index += s2
                weight += (minOf(minOf(f2 - s2, 1.0), cell) / cell).toFloat()
            }
            start[d + 1] = index.size
        }
        return Table(start, index.toIntArray(), weight.toFloatArray())
    }

    /** [luma] holds width*height brightness bytes; [out] gets size*size values 0..255. */
    fun resize(luma: ByteArray, width: Int, height: Int, rotation: Int, out: FloatArray) {
        if (width % size == 0 && height % size == 0) {
            whole(luma, width, height)
        } else {
            fractional(luma, width, height)
        }
        val last = size - 1
        when (((rotation % 360) + 360) % 360) {
            90 -> for (y in 0 until size) for (x in 0 until size) out[y * size + x] = square[x * size + (last - y)]
            180 -> for (i in 0 until size * size) out[i] = square[size * size - 1 - i]
            270 -> for (y in 0 until size) for (x in 0 until size) out[y * size + x] = square[(last - x) * size + y]
            else -> System.arraycopy(square, 0, out, 0, size * size)
        }
    }

    /** A whole number of source pixels per cell: OpenCV sums them as integers (ResizeAreaFast). */
    private fun whole(luma: ByteArray, width: Int, height: Int) {
        val fx = width / size
        val fy = height / size
        val scale = 1f / (fx * fy)
        for (y in 0 until size) {
            for (x in 0 until size) {
                var sum = 0
                for (j in 0 until fy) {
                    val row = (y * fy + j) * width + x * fx
                    for (i in 0 until fx) sum += luma[row + i].toInt() and 0xFF
                }
                // Halving rounds a half up; every other ratio rounds it to even.
                square[y * size + x] =
                    if (fx == 2 && fy == 2) ((sum + 2) shr 2).toFloat() else Math.rint((sum * scale).toDouble()).toFloat()
            }
        }
    }

    private fun fractional(luma: ByteArray, width: Int, height: Int) {
        if (tableW != width || tableX == null) {
            tableX = table(width)
            tableW = width
        }
        if (tableH != height || tableY == null) {
            tableY = table(height)
            tableH = height
        }
        if (rows.size < height * size) rows = FloatArray(height * size)
        val tx = tableX!!
        val ty = tableY!!
        for (y in 0 until height) {
            val row = y * width
            for (x in 0 until size) {
                var sum = 0f
                for (k in tx.start[x] until tx.start[x + 1]) sum += tx.weight[k] * (luma[row + tx.index[k]].toInt() and 0xFF)
                rows[y * size + x] = sum
            }
        }
        for (y in 0 until size) {
            for (x in 0 until size) {
                var sum = 0f
                for (k in ty.start[y] until ty.start[y + 1]) sum += ty.weight[k] * rows[ty.index[k] * size + x]
                square[y * size + x] = Math.rint(sum.toDouble()).toFloat()
            }
        }
    }

    /** A frame without a picture (a JPEG that would not decode) comes out black. */
    fun resize(frame: Frame, rotation: Int, out: FloatArray) {
        if (frame.width <= 0 || frame.height <= 0) {
            out.fill(0f, 0, size * size)
        } else {
            resize(frame.luma, frame.width, frame.height, rotation, out)
        }
    }
}
