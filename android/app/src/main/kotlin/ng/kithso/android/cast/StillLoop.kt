package ng.kithso.android.cast

/**
 * Finds a segment of the still picture worth repeating, of the ones an encoder makes of it: its
 * frames can then go out again and again, as they are, with the encoder at rest. The picture is
 * steady, where segments encoded one by one would differ, and so is its size.
 *
 * [target] is the bytes a segment should be. How many an encoder makes for a bit rate isn't known
 * beforehand, being given so few frames, so [ask] is the rate to ask it for, which changes from
 * one segment to the next until one comes near. After a few, the best of them will do.
 */
class StillLoop(private val segmentUs: Long, private val target: Int, private val firstAsk: Int) {
    /** A frame, [us] into its segment. */
    class Frame(val data: ByteArray, val us: Long, val key: Boolean)

    var ask = firstAsk
        private set

    /** The segment to repeat, once there is one. */
    var frames: List<Frame>? = null
        private set

    private var segment = -1L
    private var making = ArrayList<Frame>()
    private var best: List<Frame>? = null
    private var tries = 0

    /** The picture has changed: there's nothing to repeat till there's one of the new picture. */
    fun reset() {
        ask = firstAsk
        frames = null
        segment = -1
        making = ArrayList()
        best = null
        tries = 0
    }

    /** A frame from the encoder, at [us] in the stream, with its parameter sets first if it's a [key] frame. */
    fun add(data: ByteArray, us: Long, key: Boolean) {
        if (frames != null) return
        if (us / segmentUs != segment) {
            finish()
            segment = us / segmentUs
        }
        making += Frame(data, us % segmentUs, key)
    }

    private fun finish() {
        val made = making
        making = ArrayList()
        // One that isn't whole: the picture changed in it, say.
        if (made.isEmpty() || !made[0].key || made[0].us != 0L) return
        tries++
        val size = sizeOf(made)
        val before = best
        if (before == null || better(size, sizeOf(before))) best = made
        if (size in target * 6 / 10..most || tries >= TRIES) frames = best
        else ask = (if (size < target) ask * 4 / 3 else ask * 3 / 4).coerceIn(ASKS)
    }

    private val most get() = target * 16 / 10

    // The most that isn't too much, or if all are, the least.
    private fun better(size: Int, than: Int) = if (size <= most) than > most || size > than else size < than

    private fun sizeOf(frames: List<Frame>) = frames.sumOf { it.data.size }

    private companion object {
        const val TRIES = 6
        val ASKS = 100_000..1_500_000
    }
}
