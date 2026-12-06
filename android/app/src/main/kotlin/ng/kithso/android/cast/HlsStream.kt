package ng.kithso.android.cast

import android.content.Context
import android.media.MediaCodec
import android.media.MediaCodecInfo.CodecCapabilities
import android.media.MediaCodecInfo.CodecProfileLevel
import android.media.MediaCodecInfo.EncoderCapabilities
import android.media.MediaFormat
import android.os.Bundle
import android.util.Log
import android.view.Surface
import ng.kithso.android.ui.theme.BackdropCorners
import java.io.IOException
import java.net.InetAddress
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Locale
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference

/**
 * The phone's sound as a live video (HLS, H.264 and AAC), for a Cast device with a screen: the art
 * backdrop moving to the music ([MusicMotion]) behind what's playing ([show]). The picture is made
 * from the sound at its own place in the stream, so the two stay together however far behind the
 * phone the device plays.
 *
 * The bit rate follows what the network takes ([StreamRate]), without a break in the stream: the
 * picture is made with less, and at the least of it, it's frozen, changing only with the track,
 * as a still picture takes next to nothing ([StillLoop]), and the sound is made with less too.
 *
 * [source] is as [WavServer]'s, and silence fills in as there; it's only called from one thread,
 * and never once [close] has returned. If it can't go on (no encoder for it, say), it calls
 * [onFailed] once, on its thread; it still needs closing.
 */
class HlsStream private constructor(
    address: InetAddress,
    private val source: (ShortArray, IntArray) -> Int,
    private val onFailed: (HlsStream) -> Unit,
) : CastStream {
    private val rate = StreamRate(LEVELS.map { it.picture + it.sound }, nowMs())
    private val server = HlsServer(address, SEGMENT_S) { bytes, ms, more -> rate.sent(bytes, ms, nowMs(), unfinished = more) }
    /** It has called [onFailed], or is about to. */
    @Volatile var failed = false
        private set
    private val lock = Any()
    @Volatile private var closed = false
    private val next = AtomicReference<CastPicture?>()
    private val firstPicture = CountDownLatch(1)

    override val url get() = server.url
    override val contentType get() = server.contentType

    init {
        Thread({ run() }, "kithsong-cast-hls").apply { isDaemon = true }.start()
    }

    /** Shows [picture] from now on in the stream. From any thread. */
    fun show(picture: CastPicture) {
        next.set(picture)
        firstPicture.countDown()
    }

    /** The device has run out of stream to play. */
    fun stalled() = rate.stalled(nowMs())

    override fun close() {
        // Under the lock, so this waits for a read of the source under way.
        synchronized(lock) { closed = true }
        server.close()
        firstPicture.countDown()
    }

    private fun run() {
        var pipeline: Pipeline? = null
        try {
            pipeline = Pipeline()
            stream(pipeline)
        } catch (e: Exception) {
            if (!closed) {
                Log.w(TAG, "The cast's stream failed", e)
                failed = true
                onFailed(this)
            }
        } finally {
            pipeline?.release()
        }
    }

    private fun stream(pipeline: Pipeline) {
        val samples = ShortArray(CHUNK_FRAMES * 2)
        val rate = IntArray(1)
        val resampler = Resampler()
        val clock = StreamClock(QUIET_MS, nowMs())
        // So it opens on what's playing rather than on nothing, if that's soon found.
        firstPicture.await(FIRST_PICTURE_MS, TimeUnit.MILLISECONDS)
        // A player starts this far back from the newest segment, so give it that much at once.
        repeat(LEAD_CHUNKS) {
            if (closed) return
            pipeline.sound(ShortArray(CHUNK_FRAMES * 2), CHUNK_FRAMES, behind = false)
        }
        val silence = ShortArray(CHUNK_FRAMES * 2)
        // Full reads in a row: some are only what played while this started.
        var full = 0
        while (true) {
            // Under the lock, so close() waits for a read under way, and none starts after it.
            val frames = synchronized(lock) { if (closed) -1 else source(samples, rate) }
            if (frames < 0) return
            full = if (frames == CHUNK_FRAMES) full + 1 else 0
            if (frames > 0) {
                val sound = resampler.process(samples, frames, rate[0].takeIf { it > 0 } ?: STREAM_RATE)
                clock.sound(sound.size / 2, nowMs())
                pipeline.sound(sound, sound.size / 2, behind = full > BEHIND_READS)
            } else {
                var left = clock.silence(nowMs())
                while (left > 0 && !closed) {
                    val count = minOf(left, CHUNK_FRAMES)
                    pipeline.sound(silence, count, behind = false)
                    left -= count
                }
            }
            pipeline.drain()
            // A full read means there's more waiting.
            if (frames < CHUNK_FRAMES) Thread.sleep(TICK_MS)
        }
    }

    /** Bits a second of H.264 and of AAC. */
    private class Level(val picture: Int, val sound: Int, val frozen: Boolean = false)

    /** The encoders, and what draws for them. On the stream's thread, all of it. */
    private inner class Pipeline {
        private val info = MediaCodec.BufferInfo()
        private val segmenter = Segmenter(SEGMENT_US, server::add)
        private var audio: MediaCodec? = null
        private var video: MediaCodec? = null
        private var surface: Surface? = null
        private var renderer: CastRenderer? = null
        private var level = LEVELS.first()
        private val motion = MusicMotion(STREAM_RATE, HOMES)

        // Frames of sound given so far, frames of video, and of AAC taken.
        private var heard = 0L
        private var drawn = 0L
        private var lastDrawn = -1L
        private var aacFrames = 0L
        // The rate the video encoder was last asked for.
        private var asked = 0
        private val still = StillLoop(SEGMENT_US, LEVELS.last().picture / 8 * SEGMENT_S, FROZEN_FIRST_ASK)
        // Its frames are going out, rather than the encoder's.
        private var looping = false
        // After them, nothing of the encoder's goes out before a key frame at this time or later; -1 for anything.
        private var keyFromUs = -1L
        // H.264's parameter sets, which go before each key frame.
        private var parameters = ByteArray(0)

        init {
            try {
                startAudio()
                startVideo()
            } catch (e: Exception) {
                release()
                throw e
            }
        }

        private fun startAudio() {
            val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
            audio = codec
            val format = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, STREAM_RATE, 2)
            format.setInteger(MediaFormat.KEY_AAC_PROFILE, CodecProfileLevel.AACObjectLC)
            format.setInteger(MediaFormat.KEY_BIT_RATE, level.sound)
            format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, CHUNK_FRAMES * 4)
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            codec.start()
        }

        // The encoder can't change its rate as it goes, nor take a new one when it's started again,
        // so another takes its place: a blink of silence, at most. What's in the old one comes out first, up to what it has heard; the end it
        // pads that with is where the new one's frames go.
        private fun restartAudio() {
            val codec = audio ?: return
            val until = (heard + AAC_FRAMES - 1) / AAC_FRAMES
            val deadline = nowMs() + CODEC_END_MS
            var ended = false
            while (!closed && nowMs() < deadline) {
                if (!ended) {
                    val index = codec.dequeueInputBuffer(CODEC_WAIT_US)
                    if (index >= 0) {
                        codec.queueInputBuffer(index, 0, 0, heard * 1_000_000 / STREAM_RATE, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                        ended = true
                    }
                }
                if (take(codec) { data, _, config -> if (!config && aacFrames < until) sound(data) }) break
                Thread.sleep(1)
            }
            quietly { codec.stop() }
            quietly { codec.release() }
            startAudio()
            aacFrames = until
        }

        private fun sound(data: ByteArray) = segmenter.audio(data, aacFrames++ * AAC_FRAMES * 1_000_000 / STREAM_RATE)

        // In High profile where the encoder has it.
        private fun startVideo() {
            var failure: Exception? = null
            for (high in listOf(true, false)) {
                val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
                try {
                    val can = codec.codecInfo.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC)
                    check(!high || can.profileLevels.any { it.profile == CodecProfileLevel.AVCProfileHigh }) { "No High profile" }
                    val constant = can.encoderCapabilities?.isBitrateModeSupported(EncoderCapabilities.BITRATE_MODE_CBR) == true
                    val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, WIDTH, HEIGHT).apply {
                        setInteger(MediaFormat.KEY_COLOR_FORMAT, CodecCapabilities.COLOR_FormatSurface)
                        setInteger(MediaFormat.KEY_BIT_RATE, level.picture)
                        setInteger(MediaFormat.KEY_FRAME_RATE, FPS)
                        setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, SEGMENT_S)
                        // Constant where it can be, as the rate is for what the network takes.
                        setInteger(
                            MediaFormat.KEY_BITRATE_MODE,
                            if (constant) EncoderCapabilities.BITRATE_MODE_CBR else EncoderCapabilities.BITRATE_MODE_VBR,
                        )
                        // Presentation order is the only order the segments know.
                        setInteger(KEY_MAX_B_FRAMES, 0)
                        setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709)
                        setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
                        setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO)
                        if (high) {
                            setInteger(MediaFormat.KEY_PROFILE, CodecProfileLevel.AVCProfileHigh)
                            setInteger(MediaFormat.KEY_LEVEL, CodecProfileLevel.AVCLevel31)
                        }
                    }
                    codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                    val surface = codec.createInputSurface().also { this.surface = it }
                    codec.start()
                    video = codec
                    renderer = CastRenderer(surface, WIDTH, HEIGHT)
                    return
                } catch (e: Exception) {
                    failure = e
                    // With it goes what was made for it.
                    renderer = null
                    video = null
                    surface?.release()
                    surface = null
                    codec.release()
                }
            }
            throw failure ?: IOException("No video")
        }

        /**
         * [count] frames of stereo [samples], and the frames of video that go with them.
         * [behind]: the sound is getting ahead of the encoder, so every other frame of video is
         * left out, to catch up.
         */
        fun sound(samples: ShortArray, count: Int, behind: Boolean) {
            var at = 0
            while (at < count && !closed) {
                // Up to the next frame of video, so it's drawn from the sound before it.
                val until = (drawn + 1) * STREAM_RATE / FPS
                val part = minOf(count - at, (until - heard).toInt())
                encode(samples, at, part)
                motion.hear(samples, at, part)
                heard += part
                at += part
                if (heard == until) frame(behind)
            }
        }

        private fun frame(behind: Boolean) {
            val number = drawn++
            val us = number * 1_000_000 / FPS
            val segmentStart = number % (SEGMENT_S * FPS) == 0L
            changeLevel()
            val renderer = renderer ?: return
            val shown = if (renderer.fading) null else next.getAndSet(null)
            if (shown != null) renderer.show(shown, still = level.frozen)
            if (level.frozen) {
                if (shown != null) still.reset()
                val loop = still.frames
                if (loop != null && (looping || segmentStart)) {
                    looping = true
                    loop.firstOrNull { it.us == us % SEGMENT_US }?.let { segmenter.video(it.data, us, it.key) }
                    return
                }
                if (segmentStart && still.ask != asked) askRate(still.ask)
            } else {
                motion.advance(1f / FPS)
            }
            // The encoder's own frames go on from its last, so after others it's from a key frame.
            val resuming = looping
            if (resuming) {
                looping = false
                keyFromUs = us
            }
            val needed = segmentStart || resuming || shown != null
            if (!needed && (level.frozen && number % FROZEN_EVERY != 0L || behind && number % 2 == 1L)) return
            // Each segment starts on a key frame, so ask, in case its interval is inexact.
            if ((segmentStart || resuming) && number > 0) {
                video?.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
            }
            renderer.draw(motion.glows, (number - lastDrawn) / FPS.toFloat(), us)
            lastDrawn = number
            drain()
        }

        private fun askRate(bitRate: Int) {
            asked = bitRate
            video?.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, bitRate) })
        }

        private fun changeLevel() {
            val wanted = LEVELS[rate.level]
            if (wanted === level) return
            val before = level
            level = wanted
            Log.i(TAG, "The cast goes to ${if (wanted.frozen) "a frozen picture" else "${wanted.picture / 1000} kbps"}")
            still.reset()
            if (wanted.frozen) renderer?.finishFade()
            askRate(if (wanted.frozen) still.ask else wanted.picture)
            if (wanted.sound != before.sound) restartAudio()
        }

        private fun encode(samples: ShortArray, offset: Int, count: Int) {
            val codec = audio ?: return
            var at = 0
            while (at < count && !closed) {
                val index = codec.dequeueInputBuffer(CODEC_WAIT_US)
                if (index < 0) {
                    drain()
                    continue
                }
                val buffer = codec.getInputBuffer(index) ?: continue
                buffer.clear()
                val shorts = buffer.order(ByteOrder.LITTLE_ENDIAN).asShortBuffer()
                val frames = minOf(count - at, shorts.remaining() / 2)
                shorts.put(samples, (offset + at) * 2, frames * 2)
                codec.queueInputBuffer(index, 0, frames * 4, (heard + at) * 1_000_000 / STREAM_RATE, 0)
                at += frames
            }
        }

        /** Takes what the encoders have ready. */
        fun drain() {
            take(audio) { data, _, config ->
                if (!config) sound(data)
            }
            take(video) { data, us, config ->
                if (config) parameters(data)
                else {
                    val key = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                    if (keyFromUs >= 0 && key && us >= keyFromUs) keyFromUs = -1
                    // What it still had from before others' frames is too late.
                    if (!looping && keyFromUs < 0) {
                        val frame = if (key) parameters + data else data
                        if (level.frozen) still.add(frame, us, key)
                        segmenter.video(frame, us, key)
                    }
                }
            }
        }

        // Whether that was the last there'll be.
        private inline fun take(codec: MediaCodec?, each: (ByteArray, Long, Boolean) -> Unit): Boolean {
            codec ?: return false
            while (true) {
                val index = codec.dequeueOutputBuffer(info, 0)
                if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    // Where the parameter sets are said here too, they may not come as a buffer.
                    if (codec === video && parameters.isEmpty()) {
                        val format = codec.outputFormat
                        val sets = listOf("csd-0", "csd-1").mapNotNull { format.getByteBuffer(it)?.let(::bytes) }
                        if (sets.isNotEmpty()) parameters(sets.reduce(ByteArray::plus))
                    }
                    continue
                }
                if (index < 0) return false
                val buffer = codec.getOutputBuffer(index)
                if (buffer != null && info.size > 0) {
                    buffer.position(info.offset).limit(info.offset + info.size)
                    each(bytes(buffer), info.presentationTimeUs, info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0)
                }
                codec.releaseOutputBuffer(index, false)
                if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) return true
            }
        }

        private fun bytes(buffer: ByteBuffer) = ByteArray(buffer.remaining()).also { buffer.duplicate().get(it) }

        private fun parameters(sets: ByteArray) {
            parameters = sets
            val codec = h264Codec(sets) ?: return
            server.describe("$codec,$AAC_CODEC", LEVELS[0].picture * 2 + LEVELS[0].sound, WIDTH, HEIGHT, FPS)
        }

        fun release() {
            // Each on its own, as a codec that has failed throws at any of it.
            quietly { renderer?.release() }
            for (codec in listOf(video, audio)) {
                quietly { codec?.stop() }
                quietly { codec?.release() }
            }
            quietly { surface?.release() }
        }

        private fun quietly(block: () -> Unit) {
            try {
                block()
            } catch (e: RuntimeException) {
                Log.d(TAG, "Letting go of the cast's encoders", e)
            }
        }
    }

    companion object {
        private const val TAG = "kithsong"
        // The glows move slowly, and a beat's swell takes a few frames even at this.
        private const val FPS = 15
        private const val SEGMENT_S = 2
        private const val SEGMENT_US = SEGMENT_S * 1_000_000L
        /** The picture's size, which a [CastPicture] is best made at. */
        const val WIDTH = 1280
        const val HEIGHT = 720
        // What StreamRate picks from.
        private val LEVELS = listOf(
            Level(600_000, 256_000),
            Level(300_000, 256_000),
            Level(140_000, 128_000, frozen = true),
        )
        private const val FROZEN_FIRST_ASK = 300_000
        // Frames from one drawn to the next while it's frozen. Even unchanged, each takes a packet.
        private const val FROZEN_EVERY = 3L
        private const val AAC_CODEC = "mp4a.40.2"
        private const val AAC_FRAMES = 1024
        private const val CHUNK_FRAMES = 4096
        // A little over three segments of silence.
        private const val LEAD_CHUNKS = (3 * SEGMENT_S * STREAM_RATE + STREAM_RATE / 2) / CHUNK_FRAMES
        // Three and a half seconds' worth, of the tap's five.
        private const val BEHIND_READS = 40
        private const val TICK_MS = 20L
        private const val QUIET_MS = 200L
        private const val FIRST_PICTURE_MS = 1000L
        private const val CODEC_END_MS = 200L
        private const val CODEC_WAIT_US = 10_000L
        // MediaFormat's is only there from Android 10; before it, it's ignored.
        private const val KEY_MAX_B_FRAMES = "max-bframes"
        // Where ArtBackdrop has its glows.
        private val HOMES = BackdropCorners.map { it.x to it.y }

        /**
         * A stream on the phone's address towards [device] (see [LocalServer.localAddress]); null
         * if there's none, or no port. Opens a socket, so not on the main thread. The encoders
         * start after, on a thread of its own ([onFailed]).
         */
        fun start(
            context: Context,
            device: InetAddress?,
            source: (ShortArray, IntArray) -> Int,
            onFailed: (HlsStream) -> Unit,
        ): HlsStream? {
            val address = LocalServer.localAddress(context, device) ?: return null
            return try {
                HlsStream(address, source, onFailed)
            } catch (e: IOException) {
                Log.w(TAG, "Couldn't start the cast stream on $address", e)
                null
            }
        }

        private fun nowMs() = System.nanoTime() / 1_000_000

        /** The name in RFC 6381 of the H.264 whose parameter sets these are, or null without any. */
        internal fun h264Codec(sets: ByteArray): String? {
            for (i in 0 until sets.size - 6) {
                val startCode = sets[i].toInt() == 0 && sets[i + 1].toInt() == 0 && sets[i + 2].toInt() == 1
                if (startCode && sets[i + 3].toInt() and 0x1f == 7) {
                    return "avc1.%02x%02x%02x".format(Locale.ROOT, sets[i + 4], sets[i + 5], sets[i + 6])
                }
            }
            return null
        }
    }
}
