package ng.kithso.android.place

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Environment
import android.os.storage.StorageManager
import android.util.Log
import androidx.core.content.ContextCompat
import java.io.File
import kotlin.concurrent.thread
import ng.kithso.core.CoreSettings
import ng.kithso.core.KithCoreException
import ng.kithso.core.LibraryMove
import ng.kithso.core.MoveCheck

/** Somewhere the library can be: a folder of the app's own. [card] is an SD card's name, or null for the device itself. */
data class Place(val dir: File, val card: String?)

/**
 * Where the library folder is: the app's internal no-backup storage, or the app's folder on an SD
 * card, whole, with library.db. It's kept in a settings.json of its own in no-backup storage: the
 * app's settings are backed up, and restored onto a new phone would have it ask for a card it
 * never had.
 *
 * A library is only moved or found missing before anything has it open, so both are settled as the
 * process starts ([start]): asking for a move saves it, and the app starts again to do it.
 */
class LibraryPlaces(private val context: Context) {
    internal val saved = CoreSettings(File(context.noBackupFilesDir, "place").path)

    /** The device's own storage, where a new library goes. */
    val internal = File(context.noBackupFilesDir, PlaceRules.FOLDER)

    val current: File get() = saved.libraryDir?.let(::File) ?: internal

    val onCard: Boolean get() = current != internal

    /**
     * Whether the library can be opened. On the device it always can, which makes a new one; on a
     * card it has to be there, or an empty one would be made in its place.
     */
    val present: Boolean
        get() {
            val dir = current
            return dir == internal || (stateOf(dir) == Environment.MEDIA_MOUNTED && File(dir, LIBRARY_DB).isFile)
        }

    /** What this start is to do, clearing up after a move that ended or was cut short. */
    fun start(): PlaceStep {
        val to = saved.string(KEY_TO)
        val move = to?.let { SavedMove(saved.string(KEY_FROM) ?: current.path, it, saved.bool(KEY_RUNNING, false)) }
        val step = PlaceRules.decide(current.path, present, move)
        val (delete, result) = when (step) {
            is PlaceStep.Open -> step.delete to step.result
            is PlaceStep.Missing -> step.delete to step.result
            is PlaceStep.Move -> null to null
        }
        if (result != null) finished(result)
        if (delete != null) thread(name = "old library") { delete(File(delete)) }
        return step
    }

    /** Has the next start move the library to [place], replacing a library of ours left there if [replace]. */
    fun ask(place: Place, replace: Boolean) {
        saved.setString(KEY_FROM, current.path)
        saved.setString(KEY_TO, place.dir.path)
        saved.setBool(KEY_REPLACE, replace)
        saved.setBool(KEY_RUNNING, false)
        saved.save()
    }

    /** Whether the move asked for may delete what's in the way. */
    val replaces: Boolean get() = saved.bool(KEY_REPLACE, false)

    /** Marks the move under way, so a start that finds it so knows it was cut short. */
    fun running() {
        saved.setBool(KEY_RUNNING, true)
        saved.save()
    }

    /** The move is over: [result] is said by the next start ([takeResult]). */
    fun finished(result: MoveResult) {
        Log.i(TAG, "Library move: $result; it's in $current")
        saved.setString(KEY_FROM, null)
        saved.setString(KEY_TO, null)
        saved.setBool(KEY_RUNNING, false)
        saved.setBool(KEY_REPLACE, false)
        saved.setString(KEY_RESULT, result.name)
        save()
    }

    /** How the last move ended, once. */
    fun takeResult(): MoveResult? {
        val name = saved.string(KEY_RESULT) ?: return null
        saved.setString(KEY_RESULT, null)
        save()
        return MoveResult.entries.firstOrNull { it.name == name }
    }

    /** The device, then each SD card that's in. Touches the disk. */
    fun places(): List<Place> = listOf(Place(internal, null)) + context.getExternalFilesDirs(null).filterNotNull().mapNotNull { dir ->
        val removable = try {
            Environment.isExternalStorageRemovable(dir)
        } catch (e: IllegalArgumentException) {
            false // gone meanwhile
        }
        if (!removable || stateOf(dir) != Environment.MEDIA_MOUNTED) return@mapNotNull null
        val volume = context.getSystemService(StorageManager::class.java).getStorageVolume(dir)
        Place(File(dir, PlaceRules.FOLDER), volume?.getDescription(context) ?: dir.path)
    }

    /**
     * Whether the library can move to [place], and what it takes. [left] is what a library of ours
     * already there holds (from before a reset, say), which the move would have to delete.
     */
    fun check(place: Place): Pair<MoveCheck, Long> {
        val left = if (place.dir.list().isNullOrEmpty()) 0L else sizeOf(place.dir)
        // Beside it, as the folder itself won't do while there's something in it.
        val target = if (place.dir.list().isNullOrEmpty()) place.dir else File(place.dir.parentFile, "${PlaceRules.FOLDER}-new")
        return LibraryMove.check(current.path, target.path) to left
    }

    /** Deletes a library folder of ours that isn't the library. */
    fun delete(dir: File) {
        if (dir == current || !PlaceRules.isOurs(dir.path, internal.path, context.packageName)) {
            Log.e(TAG, "Not deleting $dir")
        } else if (dir.exists() && !dir.deleteRecursively()) {
            Log.w(TAG, "Couldn't delete all of $dir")
        }
    }

    /** Calls [onGone] as the library's card is taken out or unmounted. The system soon kills whoever has files open on it. */
    fun watch(onGone: () -> Unit) {
        val volume = current.path.substringBefore("/Android/data/")
        val filter = IntentFilter().apply {
            addAction(Intent.ACTION_MEDIA_EJECT)
            addAction(Intent.ACTION_MEDIA_BAD_REMOVAL)
            addAction(Intent.ACTION_MEDIA_REMOVED)
            addAction(Intent.ACTION_MEDIA_UNMOUNTED)
            addDataScheme("file")
        }
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                if (intent.data?.path == volume || !present) onGone()
            }
        }
        ContextCompat.registerReceiver(context, receiver, filter, ContextCompat.RECEIVER_EXPORTED)
    }

    private fun stateOf(dir: File): String = Environment.getExternalStorageState(dir)

    private fun sizeOf(dir: File): Long = dir.walkTopDown().filter { it.isFile }.sumOf { it.length() }

    private fun save() {
        try {
            saved.save()
        } catch (e: KithCoreException) {
            Log.e(TAG, "Couldn't save where the library is", e)
        }
    }

    private companion object {
        const val TAG = "kithsong"
        const val LIBRARY_DB = "library.db"
        const val KEY_FROM = "move_from"
        const val KEY_TO = "move_to"
        const val KEY_RUNNING = "move_running"
        const val KEY_REPLACE = "move_replace"
        const val KEY_RESULT = "move_result"
    }
}
