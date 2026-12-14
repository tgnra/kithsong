package ng.kithso.android.ui.theme

import android.content.Context
import android.provider.Settings
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.platform.LocalContext
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.currentStateAsState
import ng.kithso.android.KithsongApp
import ng.kithso.android.cast.Glow
import ng.kithso.android.cast.MusicMotion
import ng.kithso.playback.CoreMediaPlayer

/**
 * Where [ArtBackdrop]'s glows are as they move to the music, as the cast's video moves them
 * ([MusicMotion]): see [rememberMusicGlows]. Read [frame] while drawing, to draw again as they
 * move.
 */
@Stable
class MusicGlows internal constructor() {
    internal val glows = BackdropCorners.map { Glow(it.x, it.y) }
    internal var frame by mutableLongStateOf(0L)

    private var motion: MusicMotion? = null
    private var motionRate = 0
    // How far the glows are from still (0) to moving (1): they ease into it as the music starts
    // and back as it stops, so the backdrop is still as it always was while nothing plays.
    private var amount = 0f
    private val sound = ShortArray(READ_FRAMES * 2)
    private val rate = IntArray(1)
    // What's been read and not yet given to motion. The core hands its device a period (about
    // 100 ms) at a time, and the tap fills as it does, so a burst comes many frames apart: given
    // out a frame's worth each frame, as it plays, the glows move smoothly and in time with it.
    private val queued = ShortArray(QUEUE_FRAMES * 2)
    private var queuedFrames = 0
    private var owed = 0f

    /**
     * Moves the glows each frame, hearing what [app]'s player plays while [playing]. Not
     * playing, it eases them back to still and returns.
     */
    internal suspend fun run(app: KithsongApp, playing: Boolean) {
        var watched: CoreMediaPlayer? = null
        var watch: AutoCloseable? = null
        try {
            var last = withFrameNanos { it }
            while (true) {
                val now = withFrameNanos { it }
                val seconds = ((now - last) / 1e9f).coerceIn(0f, MAX_STEP_S)
                last = now
                // Looked up each frame: the player goes with the service, and comes back with it.
                val player = app.mediaPlayer
                if (player !== watched) {
                    watch?.close()
                    watch = if (playing) player?.watchSound() else null
                    watched = player
                }
                if (playing && player != null) hear(player)
                feed(seconds)
                motion?.advance(seconds)
                amount = (amount + (if (playing) seconds else -seconds) / EASE_S).coerceIn(0f, 1f)
                place()
                frame++
                if (!playing && amount == 0f) return
            }
        } finally {
            watch?.close()
        }
    }

    private fun hear(player: CoreMediaPlayer) {
        while (true) {
            val frames = player.readWatched(sound, rate)
            if (frames <= 0) return
            val heardAt = rate[0]
            if (heardAt > 0 && heardAt != motionRate) {
                motion = MusicMotion(heardAt, BackdropCorners.map { it.x to it.y })
                motionRate = heardAt
                queuedFrames = 0
                owed = 0f
            }
            queue(frames)
            if (frames < READ_FRAMES) return
        }
    }

    // Behind by more than a few periods (the screen paused, say), the oldest go.
    private fun queue(frames: Int) {
        val most = minOf(QUEUE_FRAMES, (motionRate * MAX_QUEUED_S).toInt().coerceAtLeast(READ_FRAMES))
        val drop = (queuedFrames + frames - most).coerceIn(0, queuedFrames)
        if (drop > 0) {
            queued.copyInto(queued, 0, drop * 2, queuedFrames * 2)
            queuedFrames -= drop
        }
        val take = minOf(frames, most - queuedFrames)
        sound.copyInto(queued, queuedFrames * 2, (frames - take) * 2, frames * 2)
        queuedFrames += take
    }

    // A frame's worth of what's queued, at the rate it plays.
    private fun feed(seconds: Float) {
        val motion = motion ?: return
        owed += motionRate * seconds
        val frames = minOf(owed.toInt(), queuedFrames)
        owed = if (frames < queuedFrames) owed - frames else 0f
        if (frames == 0) return
        motion.hear(queued, 0, frames)
        queued.copyInto(queued, 0, frames * 2, queuedFrames * 2)
        queuedFrames -= frames
    }

    // Between still, in its corner at the app's size and strength, and where the music has it.
    private fun place() {
        val eased = amount * amount * (3 - 2 * amount)
        for (i in glows.indices) {
            val glow = glows[i]
            val home = BackdropCorners[i]
            val moved = motion?.glows?.get(i)
            glow.x = home.x + ((moved?.x ?: home.x) - home.x) * eased
            glow.y = home.y + ((moved?.y ?: home.y) - home.y) * eased
            glow.size = 1f + ((moved?.size ?: 1f) - 1f) * eased
            glow.strength = 1f + ((moved?.strength ?: 1f) - 1f) * eased
        }
    }

    private companion object {
        // CorePlayer.readTap's most at once.
        const val READ_FRAMES = 4096
        // A frame late after a pause in drawing doesn't jump the glows.
        const val MAX_STEP_S = 0.1f
        const val EASE_S = 0.8f
        // Twice the core's period, and what holds it at 96 kHz.
        const val MAX_QUEUED_S = 0.25f
        const val QUEUE_FRAMES = 24_576
    }
}

/**
 * Glows for [ArtBackdrop] that move to what plays while [playing], and are still otherwise; and
 * while the screen isn't in front, so it doesn't spend the battery on nothing seen. Null, so the
 * backdrop is still, with animations turned off in the system's settings.
 */
@Composable
fun rememberMusicGlows(playing: Boolean): MusicGlows? {
    val context = LocalContext.current
    if (remember { animationsOff(context) }) return null
    val glows = remember { MusicGlows() }
    val app = context.applicationContext as KithsongApp
    val state by LocalLifecycleOwner.current.lifecycle.currentStateAsState()
    val resumed = state.isAtLeast(Lifecycle.State.RESUMED)
    LaunchedEffect(playing, resumed) {
        if (resumed) glows.run(app, playing)
    }
    return glows
}

private fun animationsOff(context: Context) =
    Settings.Global.getFloat(context.contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f) == 0f
