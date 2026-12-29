package ng.kithso.android.playback

import android.content.Context
import android.content.Intent
import androidx.annotation.OptIn
import androidx.media3.common.util.UnstableApi
import androidx.media3.session.MediaButtonReceiver
import ng.kithso.android.KithsongApp

/**
 * A play button (Bluetooth, say) with the process gone, which starts [PlaybackService], but not
 * with the library closed ([KithsongApp.closed]): the service would have nothing to play, and one
 * started so that doesn't soon show its notification crashes the app.
 */
@OptIn(UnstableApi::class)
class PlayButtonReceiver : MediaButtonReceiver() {
    override fun shouldStartForegroundService(context: Context, intent: Intent): Boolean =
        !(context.applicationContext as KithsongApp).closed && super.shouldStartForegroundService(context, intent)
}
