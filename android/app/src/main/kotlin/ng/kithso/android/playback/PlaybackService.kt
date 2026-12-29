package ng.kithso.android.playback

import android.app.PendingIntent
import android.content.Intent
import android.os.Bundle
import androidx.annotation.OptIn
import androidx.media3.common.MediaItem
import androidx.media3.common.Player
import androidx.media3.common.util.UnstableApi
import androidx.media3.session.CommandButton
import androidx.media3.session.DefaultMediaNotificationProvider
import androidx.media3.session.LibraryResult
import androidx.media3.session.MediaLibraryService
import androidx.media3.session.MediaLibraryService.LibraryParams
import androidx.media3.session.MediaLibraryService.MediaLibrarySession
import androidx.media3.session.MediaSession
import androidx.media3.session.MediaSession.MediaItemsWithStartPosition
import androidx.media3.session.SessionCommand
import androidx.media3.session.SessionError
import androidx.media3.session.SessionResult
import ng.kithso.android.MainActivity
import ng.kithso.android.KithsongApp
import ng.kithso.android.R
import ng.kithso.android.cast.CastController
import ng.kithso.playback.CoreMediaPlayer
import ng.kithso.playback.asRestored
import ng.kithso.playback.path
import ng.kithso.playback.playOrigin
import com.google.common.collect.ImmutableList
import com.google.common.util.concurrent.Futures
import com.google.common.util.concurrent.ListenableFuture
import com.google.common.util.concurrent.SettableFuture
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.MainScope
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

/**
 * Plays in the background: the media session around [CoreMediaPlayer], which gives the
 * notification, lock screen and headset controls, and which the app's UI connects to with a
 * MediaController ([SessionPlayback]). Media3 makes it a foreground service while playing.
 * The notification and the system's media controls have a shuffle button beside next.
 *
 * It's a library session, so Android Auto and other media browsers can browse the library
 * ([BrowseTree]) and play from it, by id or by voice search; the app's own queues come with
 * their files and are played as they are.
 *
 * The queue and the place in it are kept as they go along ([QueueMemory]), so the process can go
 * at any time. The next one starts paused where this left off, and a play button (Bluetooth, say)
 * that starts the process goes on from there. Up next isn't kept.
 *
 * The app's UI is in this process, so it reaches up next through [KithsongApp.mediaPlayer] rather
 * than the session, which has no way to say what plays next or to edit it: controllers see up
 * next's tracks as the queue's last items, and can't change them.
 *
 * While casting, the core plays on muted and [CastController] streams its sound to the device,
 * so plays count and scrobble as ever; the session's player then offers the device's volume.
 */
@OptIn(UnstableApi::class)
class PlaybackService : MediaLibraryService() {
    private val scope = MainScope()
    private var session: MediaLibrarySession? = null
    private var follower: Follower? = null
    private var cast: CastController? = null
    private lateinit var core: CoreMediaPlayer
    private lateinit var memory: QueueMemory
    private val saving = Dispatchers.IO.limitedParallelism(1)
    // Nothing is saved until what's kept has been read: the empty player would replace it.
    private var restored = false

    override fun onCreate() {
        super.onCreate()
        val app = application as KithsongApp
        // The library's card is out, or it's being moved: no session, so nothing to connect to.
        if (app.closed) return
        val settings = app.settings
        memory = QueueMemory(File(noBackupFilesDir, "queue"))
        val player = CoreMediaPlayer(
            this,
            settings.shuffle,
            settings.volume,
            onShuffleChanged = { settings.shuffle = it },
            onNowPlaying = { trackUid -> app.scrobbling.nowPlaying(trackUid) },
            onPlayEnded = { event -> app.library.logPlay(event) },
            onPlayStarted = { start -> app.library.noteStarted(start) },
            addedItems = { uids, origin, done ->
                scope.launch {
                    val tracks = app.library.tracks(uids)
                    // Finding a cover's URI touches the disk.
                    done(withContext(Dispatchers.IO) { addedItems(this@PlaybackService, uids, tracks, origin) })
                }
            },
            onUpNextChanged = { (app.playback as? SessionPlayback)?.upNextChanged() },
        ) { trackUid, startedMs ->
            app.library.recordPlay(trackUid)
            app.scrobbling.scrobble(trackUid, startedMs)
        }
        core = player
        app.mediaPlayer = player
        val openApp = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val tree = BrowseTree(this) { app.library }
        val session = MediaLibrarySession.Builder(this, player, Callback(tree))
            .setSessionActivity(openApp)
            .setBitmapLoader(ArtBitmapLoader(this, scope))
            .setMediaButtonPreferences(shuffleButtons(settings.shuffle))
            .build()
        this.session = session
        follower = Follower(session, settings.shuffle).also(player::addListener)
        // Casting sends the core's sound to the device while it lasts.
        cast = (app.playback as? SessionPlayback)?.castController
        cast?.attach(player)
        scope.launch {
            val items = try {
                savedItems()
            } finally {
                restored = true
            }
            if (items != null && player.mediaItemCount == 0) player.setMediaItems(items.mediaItems, items.startIndex, items.startPositionMs)
        }
        // Stopped is how the app quits with a track paused, which leaves nothing behind.
        setShowNotificationForIdlePlayer(SHOW_NOTIFICATION_FOR_IDLE_PLAYER_NEVER)
        setMediaNotificationProvider(
            DefaultMediaNotificationProvider.Builder(this).build().apply { setSmallIcon(R.drawable.ic_notification) },
        )
        // So browsers show the tabs again after a sync or an import. The library swapped in
        // for the made-up one isn't followed, as it doesn't change.
        scope.launch {
            app.library.library.filterNotNull().collect { library ->
                tree.tabSizes(library).forEach { (id, size) -> session.notifyChildrenChanged(id, size, null) }
            }
        }
    }

    override fun onGetSession(controllerInfo: MediaSession.ControllerInfo) = session

    // Follows the session's player, to save the queue and set the shuffle button.
    private inner class Follower(private val session: MediaSession, private var buttons: Boolean?) : Player.Listener {
        private var saver: Job? = null

        // What the button says: on or off, or with null, no button.
        override fun onEvents(player: Player, events: Player.Events) {
            if (events.containsAny(*QUEUE_EVENTS)) save(player)
            if (events.contains(Player.EVENT_IS_PLAYING_CHANGED)) savePlaying(player)
            val wanted: Boolean? = player.shuffleModeEnabled
            if (wanted == buttons) return
            buttons = wanted
            session.setMediaButtonPreferences(wanted?.let { shuffleButtons(it) }.orEmpty())
        }

        // Saves every so often while [player] plays, as the position moves on.
        fun savePlaying(player: Player) {
            saver?.cancel()
            saver = if (!player.isPlaying) null else scope.launch {
                while (true) {
                    delay(SAVE_MS)
                    save(player)
                }
            }
        }
    }

    override fun onDestroy() {
        // A cast ends here, leaving the core paused where it was, which is kept.
        cast?.detach()
        cast = null
        (application as KithsongApp).mediaPlayer = null
        session?.run {
            if (restored) memory.write(snapshot(player))
            player.release()
            release()
        }
        session = null
        scope.cancel()
        super.onDestroy()
    }

    private fun save(player: Player) {
        if (!restored) return
        val queue = snapshot(player)
        scope.launch(saving) { memory.write(queue) }
    }

    private fun snapshot(player: Player): SavedQueue? {
        val current = player.currentMediaItem ?: return null
        val origin = current.playOrigin
        // Up next isn't kept, so nor is how far into one of its tracks it had got.
        val uids = core.listItems.map { it.mediaId }
        if (uids.isEmpty()) return null
        val index = player.currentMediaItemIndex
        return SavedQueue(uids, core.listPlace(index), if (index < uids.size) player.currentPosition else 0, origin)
    }

    // The queue kept from last time, but for tracks it can't play any more; null for none.
    private suspend fun savedItems(): MediaItemsWithStartPosition? {
        val saved = withContext(saving) { memory.read() } ?: return null
        val tracks = (application as KithsongApp).library.tracks(saved.uids)
        val left = saved.keeping { tracks[it]?.path != null } ?: return null
        val playable = tracks.filterNotNull().filter { it.path != null }
        // Finding a cover's URI touches the disk.
        val items = withContext(Dispatchers.IO) { queueItems(this@PlaybackService, playable, left.origin).map { it.asRestored() } }
        return MediaItemsWithStartPosition(items, left.index, left.positionMs)
    }

    // The shuffle button, which shows whether it's on and turns it the other way.
    private fun shuffleButtons(on: Boolean) = listOf(
        CommandButton.Builder(if (on) CommandButton.ICON_SHUFFLE_ON else CommandButton.ICON_SHUFFLE_OFF)
            .setDisplayName(getString(if (on) R.string.shuffle_on else R.string.shuffle_off))
            .setSessionCommand(if (on) SHUFFLE_OFF else SHUFFLE_ON)
            .setSlots(CommandButton.SLOT_FORWARD_SECONDARY, CommandButton.SLOT_OVERFLOW)
            .build(),
    )

    private inner class Callback(private val tree: BrowseTree) :
        MediaLibrarySession.Callback {
        // Every controller may use the shuffle button, the notification's among them, and
        // browse the library.
        override fun onConnect(session: MediaSession, controller: MediaSession.ControllerInfo): MediaSession.ConnectionResult {
            val commands = if (controller.isTrusted) {
                MediaSession.ConnectionResult.DEFAULT_SESSION_AND_LIBRARY_COMMANDS
            } else {
                MediaSession.ConnectionResult.DEFAULT_UNTRUSTED_SESSION_AND_LIBRARY_COMMANDS
            }
            val result = MediaSession.ConnectionResult.AcceptedResultBuilder(session, controller)
                .setAvailableSessionCommands(commands.buildUpon().add(SHUFFLE_ON).add(SHUFFLE_OFF).build())
            // The framework session's queue is only published while the media notification
            // controller may read the timeline, so without it Android Auto has no queue to
            // show and its queue button goes. The app's own UI reads the player directly and
            // the notification shows the track and its buttons only, so nothing else needs it.
            if (session.isMediaNotificationController(controller)) {
                result.setAvailablePlayerCommands(
                    MediaSession.ConnectionResult.DEFAULT_PLAYER_COMMANDS.buildUpon()
                        .remove(Player.COMMAND_GET_TIMELINE)
                        .build()
                )
            }
            return result.build()
        }

        override fun onCustomCommand(
            session: MediaSession,
            controller: MediaSession.ControllerInfo,
            customCommand: SessionCommand,
            args: Bundle,
        ): ListenableFuture<SessionResult> {
            val on = when (customCommand.customAction) {
                ACTION_SHUFFLE_ON -> true
                ACTION_SHUFFLE_OFF -> false
                else -> return Futures.immediateFuture(SessionResult(SessionError.ERROR_NOT_SUPPORTED))
            }
            session.player.shuffleModeEnabled = on
            return Futures.immediateFuture(SessionResult(SessionResult.RESULT_SUCCESS))
        }

        // Items from a controller can arrive without their URI; it's also in the request
        // metadata (see toMediaItem), which CoreMediaPlayer reads, so the app's are taken as
        // they are. A browser's have only an id or a search query, and become the queue they
        // stand for.
        override fun onAddMediaItems(
            mediaSession: MediaSession,
            controller: MediaSession.ControllerInfo,
            mediaItems: List<MediaItem>,
        ): ListenableFuture<List<MediaItem>> {
            if (mediaItems.all { it.path != null }) return Futures.immediateFuture(mediaItems)
            return future {
                mediaItems.flatMap { item -> if (item.path != null) listOf(item) else tree.queue(item)?.mediaItems.orEmpty() }
            }
        }

        override fun onSetMediaItems(
            mediaSession: MediaSession,
            controller: MediaSession.ControllerInfo,
            mediaItems: List<MediaItem>,
            startIndex: Int,
            startPositionMs: Long,
        ): ListenableFuture<MediaItemsWithStartPosition> {
            if (mediaItems.all { it.path != null }) {
                return Futures.immediateFuture(MediaItemsWithStartPosition(mediaItems, startIndex, startPositionMs))
            }
            // Play and Shuffle say how to play, and a track of an album's plays the album in
            // order from it, as in the app.
            val item = mediaItems.singleOrNull()
            item?.let { tree.shuffleFor(it) }?.let { mediaSession.player.shuffleModeEnabled = it }
            return future {
                // A browser plays one item at a time, so where it starts is the item's to say.
                mediaItems.singleOrNull()?.let { tree.queue(it) }
                    ?: throw UnsupportedOperationException("Nothing to play for ${mediaItems.map { it.mediaId }}")
            }
        }

        // A play button with nothing loaded, the process having just started, say.
        override fun onPlaybackResumption(
            mediaSession: MediaSession,
            controller: MediaSession.ControllerInfo,
            isForPlayback: Boolean,
        ): ListenableFuture<MediaItemsWithStartPosition> = future {
            savedItems() ?: throw UnsupportedOperationException("Nothing to go back to")
        }

        override fun onGetLibraryRoot(
            session: MediaLibrarySession,
            browser: MediaSession.ControllerInfo,
            params: LibraryParams?,
        ): ListenableFuture<LibraryResult<MediaItem>> =
            Futures.immediateFuture(LibraryResult.ofItem(tree.root, tree.rootParams))

        override fun onGetItem(
            session: MediaLibrarySession,
            browser: MediaSession.ControllerInfo,
            mediaId: String,
        ): ListenableFuture<LibraryResult<MediaItem>> = future {
            tree.item(mediaId)?.let { LibraryResult.ofItem(it, null) } ?: LibraryResult.ofError(SessionError.ERROR_BAD_VALUE)
        }

        override fun onGetChildren(
            session: MediaLibrarySession,
            browser: MediaSession.ControllerInfo,
            parentId: String,
            page: Int,
            pageSize: Int,
            params: LibraryParams?,
        ): ListenableFuture<LibraryResult<ImmutableList<MediaItem>>> = future {
            val children = tree.children(parentId) ?: return@future LibraryResult.ofError(SessionError.ERROR_BAD_VALUE)
            LibraryResult.ofItemList(children.page(page, pageSize), params)
        }

        // Searched once to say how many it found, then again for each page, as asked; the
        // core's search is quick.
        override fun onSearch(
            session: MediaLibrarySession,
            browser: MediaSession.ControllerInfo,
            query: String,
            params: LibraryParams?,
        ): ListenableFuture<LibraryResult<Void>> = future {
            if (query.isNotBlank()) session.notifySearchResultChanged(browser, query, tree.search(query).size, params)
            LibraryResult.ofVoid()
        }

        override fun onGetSearchResult(
            session: MediaLibrarySession,
            browser: MediaSession.ControllerInfo,
            query: String,
            page: Int,
            pageSize: Int,
            params: LibraryParams?,
        ): ListenableFuture<LibraryResult<ImmutableList<MediaItem>>> = future {
            LibraryResult.ofItemList(tree.search(query).page(page, pageSize), params)
        }
    }

    // [block] in the service's scope, on the main thread, for a callback's future.
    private fun <T> future(block: suspend CoroutineScope.() -> T): ListenableFuture<T> {
        val future = SettableFuture.create<T>()
        scope.launch {
            try {
                future.set(block())
            } catch (e: CancellationException) {
                future.cancel(false)
                throw e
            } catch (e: Exception) {
                future.setException(e)
            }
        }
        return future
    }

    private companion object {
        fun <T> List<T>.page(page: Int, pageSize: Int): List<T> {
            val from = page.toLong() * pageSize
            return if (from >= size) emptyList() else subList(from.toInt(), minOf(size.toLong(), from + pageSize).toInt())
        }

        const val SAVE_MS = 15_000L
        val QUEUE_EVENTS = intArrayOf(
            Player.EVENT_TIMELINE_CHANGED,
            Player.EVENT_MEDIA_ITEM_TRANSITION,
            Player.EVENT_POSITION_DISCONTINUITY,
            Player.EVENT_IS_PLAYING_CHANGED,
        )
        const val ACTION_SHUFFLE_ON = "ng.kithso.SHUFFLE_ON"
        const val ACTION_SHUFFLE_OFF = "ng.kithso.SHUFFLE_OFF"
        val SHUFFLE_ON = SessionCommand(ACTION_SHUFFLE_ON, Bundle.EMPTY)
        val SHUFFLE_OFF = SessionCommand(ACTION_SHUFFLE_OFF, Bundle.EMPTY)
    }
}
