package ng.kithso.android.sync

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
import ng.kithso.android.MainActivity
import ng.kithso.android.KithsongApp
import ng.kithso.android.R
import kotlinx.coroutines.MainScope
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch

/**
 * Keeps the process, and so sync, running while a session or a pairing is under way, as a
 * foreground service of the dataSync type with a wake lock, so leaving the app or turning the
 * screen off doesn't cut it off halfway. It stops itself once [Syncer] is idle. Most sessions
 * take a second or two, and Android 12+ holds back a foreground service's notification for
 * the first few seconds, so it's seldom seen.
 *
 * It only ever finishes what began on screen: it's started as a session the app shows or a
 * pairing begins, or as Background is pressed ([Syncer.keepInBackground]), which happen only
 * while the app is on screen, and once the app has left, [Syncer] has the core start nothing
 * new by itself. A file transfer cut off would leave the rest for the next time the app is
 * opened, and a pairing cut off would have to start over, so letting them finish is worth the
 * notification; starting sessions from the background isn't done at all.
 *
 * Transcoding for another member goes on meanwhile while the phone is plugged in, or after
 * Background was pressed ([SyncStatus.background]); the service then stays until that's over,
 * and its notification says it's transcoding. Being a foreground service also keeps the
 * process off the little cores Android gives apps in the background. Cancel sync ends both.
 */
class SyncService : Service() {
    private val scope = MainScope()
    private var wakeLock: PowerManager.WakeLock? = null
    private var foreground = false
    private var lastStartId = 0
    // What the notification last said, for leaving it alone until that changes.
    private var shown: List<Any?>? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        lastStartId = startId
        val syncer = (application as KithsongApp).syncer
        if (intent?.action == ACTION_CANCEL) syncer.cancelPairing()
        if (intent?.action == ACTION_CANCEL_SYNC) {
            syncer.endBackground()
            syncer.cancelSync()
        }
        if (!foreground) {
            foreground = true
            createChannel(this)
            ServiceCompat.startForeground(
                this,
                NOTIFICATION_ID,
                notification(syncer.status.value),
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC else 0,
            )
            val lock = getSystemService(PowerManager::class.java)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "kithsong:sync")
                .apply { setReferenceCounted(false) }
            wakeLock = lock
            syncer.hold(HOLDER)
            scope.launch {
                syncer.status.collect { status ->
                    if (!status.busy) {
                        stopIfNotStarted()
                    } else {
                        // Renewed as sync goes on, so a long file transfer keeps it.
                        lock.acquire(WAKE_LOCK_TIMEOUT_MS)
                        val notification = notification(status)
                        val says = notification.says()
                        if (says != shown) {
                            shown = says
                            NotificationManagerCompat.from(this@SyncService).notifyIfAllowed(notification)
                        }
                    }
                }
            }
        } else if (!syncer.status.value.busy) {
            // What it was started for is over already, which the collector may not hear of.
            stopIfNotStarted()
        }
        return START_NOT_STICKY
    }

    // Android 15 limits data sync services to 6 hours a day: everything stops, transcoding too,
    // and what's left waits for next time.
    override fun onTimeout(startId: Int, fgsType: Int) {
        val syncer = (application as KithsongApp).syncer
        syncer.cancelPairing()
        syncer.endBackground()
        syncer.cancelSync()
        stop()
    }

    override fun onDestroy() {
        if (foreground) {
            val syncer = (application as KithsongApp).syncer
            // Without the service nothing keeps the process going off screen.
            syncer.endBackground()
            syncer.release(HOLDER)
        }
        wakeLock?.takeIf { it.isHeld }?.release()
        scope.cancel()
        super.onDestroy()
    }

    // It's over: stops, unless it was started again meanwhile for more. Stopping then, before that
    // start has arrived, would crash the app, as a service started so must go to the foreground.
    private fun stopIfNotStarted() {
        if (stopSelfResult(lastStartId)) ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
    }

    private fun stop() {
        ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun notification(status: SyncStatus): Notification {
        val pairing = status.pairing
        val names = status.members.filter { it.uid in status.syncing }.map { it.name }
        val title = when (pairing) {
            is Pairing.EnterCode -> getString(R.string.sync_notification_pairing_with, pairing.peer)
            is Pairing.ShowCode -> getString(R.string.sync_notification_wants_to_pair, pairing.peer)
            else -> when {
                status.transcoding && names.isEmpty() -> getString(R.string.sync_transcoding_title)
                status.transcoding -> getString(R.string.sync_notification_transcoding_for, names.joinToString())
                names.isEmpty() -> getString(R.string.syncing)
                else -> getString(R.string.sync_notification_syncing_with, names.joinToString())
            }
        }
        val builder = NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(title)
            .setContentIntent(openApp())
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setSilent(true)
            .setCategory(NotificationCompat.CATEGORY_PROGRESS)
        if (pairing is Pairing.ShowCode) builder.setContentText(getString(R.string.sync_notification_see_code))
        // Files being fetched or sent, in every session at once; usually there's just one.
        val files = status.sessions.values.filter { it.moving > 0 }
        val filesDone = files.sumOf { it.filesDone }
        val filesTotal = files.sumOf { it.filesTotal }
        val moved = files.sumOf { it.moved }
        val moving = files.sumOf { it.moving }
        if (pairing is Pairing.EnterCode || pairing is Pairing.ShowCode) {
            builder.addAction(0, getString(R.string.cancel), cancel(ACTION_CANCEL))
        } else {
            if (moving > 0) {
                val text = if (files.all { it.sending }) {
                    val sendsDone = files.sumOf { it.sendsDone }
                    val sendsTotal = files.sumOf { it.sendsTotal }
                    resources.getQuantityString(R.plurals.sync_notification_files_sent, sendsTotal, sendsDone, sendsTotal)
                } else {
                    resources.getQuantityString(R.plurals.sync_notification_files, filesTotal, filesDone, filesTotal)
                }
                // Of several sessions, the speed of none: it would be neither one's nor the sum.
                val pace = files.singleOrNull()?.pace.orEmpty()
                builder.setContentText(if (pace.isEmpty()) text else text + getString(R.string.separator_dot) + pace)
                builder.setProgress(moving, moved, false)
            } else {
                builder.setProgress(0, 0, true)
            }
            if (status.syncing.isNotEmpty() || status.background) {
                builder.addAction(0, getString(R.string.cancel_sync), cancel(ACTION_CANCEL_SYNC))
            }
        }
        return builder.build()
    }

    // Its text and buttons, and whether its bar is a moving one. The bar's place alone doesn't
    // count: during a file that changes twice a second.
    private fun Notification.says(): List<Any?> = listOf(
        extras.getCharSequence(Notification.EXTRA_TITLE)?.toString(),
        extras.getCharSequence(Notification.EXTRA_TEXT)?.toString(),
        extras.getBoolean(Notification.EXTRA_PROGRESS_INDETERMINATE),
        extras.getInt(Notification.EXTRA_PROGRESS_MAX) > 0,
        actions?.size ?: 0,
    )

    private fun openApp() = PendingIntent.getActivity(
        this,
        0,
        Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
        PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
    )

    // Distinct request codes, so the two actions' intents don't stand in for each other.
    private fun cancel(action: String) = PendingIntent.getService(
        this,
        if (action == ACTION_CANCEL_SYNC) 1 else 0,
        Intent(this, SyncService::class.java).setAction(action),
        PendingIntent.FLAG_IMMUTABLE,
    )

    private fun NotificationManagerCompat.notifyIfAllowed(notification: Notification) {
        if (areNotificationsEnabled()) {
            try {
                notify(NOTIFICATION_ID, notification)
            } catch (e: SecurityException) {
                Log.w(TAG, "Can't post the sync notification", e)
            }
        }
    }

    companion object {
        private const val TAG = "kithsong"
        private const val HOLDER = "service"
        private const val CHANNEL_ID = "sync"
        private const val NOTIFICATION_ID = 4
        private const val ACTION_CANCEL = "ng.kithso.android.sync.CANCEL"
        private const val ACTION_CANCEL_SYNC = "ng.kithso.android.sync.CANCEL_SYNC"
        // A safety net, if sync goes this long without a step forward: the service releases it
        // once sync is idle.
        private const val WAKE_LOCK_TIMEOUT_MS = 30 * 60 * 1000L

        /**
         * Starts the service as a session or pairing begins, while the app is on screen. If the
         * system won't let it start even so (the app was just leaving), nothing holds sync once
         * the app has gone, and it stops there, cutting off what was under way.
         */
        fun start(context: Context) {
            try {
                ContextCompat.startForegroundService(context, Intent(context, SyncService::class.java))
            } catch (e: IllegalStateException) {
                // ForegroundServiceStartNotAllowedException, from Android 12, is one of these.
                Log.w(TAG, "Couldn't start the sync service", e)
            }
        }

        private fun createChannel(context: Context) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
            val channel = NotificationChannel(CHANNEL_ID, context.getString(R.string.sync), NotificationManager.IMPORTANCE_LOW)
            context.getSystemService(NotificationManager::class.java).createNotificationChannel(channel)
        }
    }
}
