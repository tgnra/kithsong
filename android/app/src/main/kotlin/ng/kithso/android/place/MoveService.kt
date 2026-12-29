package ng.kithso.android.place

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import kotlinx.coroutines.MainScope
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.distinctUntilChangedBy
import kotlinx.coroutines.launch
import ng.kithso.android.KithsongApp
import ng.kithso.android.MainActivity
import ng.kithso.android.R

/**
 * Keeps the process running while [LibraryMover] moves the library, as ArchiveService does for an
 * export: a dataSync foreground service with a progress notification, and a wake lock. The process
 * goes with the end of the move, and the service with it.
 */
class MoveService : Service() {
    private val scope = MainScope()
    private var wakeLock: PowerManager.WakeLock? = null
    private var foreground = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val mover = (application as KithsongApp).mover
        if (foreground) return START_NOT_STICKY
        foreground = true
        createChannel(this)
        ServiceCompat.startForeground(
            this,
            NOTIFICATION_ID,
            progress(mover?.state?.value?.percent ?: 0),
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC else 0,
        )
        if (mover == null) {
            stopSelf()
            return START_NOT_STICKY
        }
        wakeLock = getSystemService(PowerManager::class.java)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "kithsong:move")
            .apply { acquire(WAKE_LOCK_TIMEOUT_MS) }
        scope.launch {
            mover.state.distinctUntilChangedBy { it.percent }.collect { post(this@MoveService, NOTIFICATION_ID, progress(it.percent)) }
        }
        return START_NOT_STICKY
    }

    // Android 15 limits data sync services to 6 hours a day.
    override fun onTimeout(startId: Int, fgsType: Int) {
        (application as KithsongApp).mover?.cancel()
        stopSelf()
    }

    override fun onDestroy() {
        wakeLock?.takeIf { it.isHeld }?.release()
        scope.cancel()
        super.onDestroy()
    }

    private fun progress(percent: Int): Notification = builder(this, getString(R.string.library_move_title))
        .setProgress(100, percent, false)
        .setOngoing(true)
        .setOnlyAlertOnce(true)
        .setCategory(NotificationCompat.CATEGORY_PROGRESS)
        .build()

    companion object {
        private const val TAG = "kithsong"
        private const val CHANNEL_ID = "move"
        private const val NOTIFICATION_ID = 8
        private const val OUTCOME_ID = 9
        // A safety net: the service releases it when the process goes.
        private const val WAKE_LOCK_TIMEOUT_MS = 6 * 60 * 60 * 1000L

        /** Starts the service; if the system won't let it start, the move still runs while the process does. */
        fun start(context: Context) {
            try {
                ContextCompat.startForegroundService(context, Intent(context, MoveService::class.java))
            } catch (e: IllegalStateException) {
                Log.w(TAG, "Couldn't start the move service", e)
            }
        }

        /** Says how the move ended, in a notification that opens the app. */
        fun showOutcome(context: Context, state: MoveState) {
            createChannel(context)
            val text = context.getString((state.result ?: return).text)
            post(context, OUTCOME_ID, builder(context, text).setAutoCancel(true).build())
        }

        private fun builder(context: Context, title: String) = NotificationCompat.Builder(context, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(title)
            .setSilent(true)
            .setContentIntent(
                PendingIntent.getActivity(
                    context,
                    0,
                    Intent(context, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
                    PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
                ),
            )

        private fun post(context: Context, id: Int, notification: Notification) {
            val manager = NotificationManagerCompat.from(context)
            if (!manager.areNotificationsEnabled()) return
            try {
                manager.notify(id, notification)
            } catch (e: SecurityException) {
                Log.w(TAG, "Can't post the move notification", e)
            }
        }

        private fun createChannel(context: Context) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
            val name = context.getString(R.string.library_move_title)
            context.getSystemService(NotificationManager::class.java)
                .createNotificationChannel(NotificationChannel(CHANNEL_ID, name, NotificationManager.IMPORTANCE_LOW))
        }
    }
}

/** How a move ended, in words. */
val MoveResult.text: Int
    get() = when (this) {
        MoveResult.Done -> R.string.place_moved
        MoveResult.Cancelled -> R.string.place_move_cancelled
        MoveResult.NoSpace -> R.string.place_move_no_space
        MoveResult.Failed -> R.string.place_move_failed
        MoveResult.Interrupted -> R.string.place_move_interrupted
    }
