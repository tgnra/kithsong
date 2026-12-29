package ng.kithso.android.place

/** How a move of the library ended, kept until the app has said so. */
enum class MoveResult { Done, Cancelled, NoSpace, Failed, Interrupted }

/** What was asked of the library's place, as saved before the process that carries it out starts. */
data class SavedMove(val from: String, val to: String, val running: Boolean)

/** What starting up does about a [SavedMove] and where the library is. */
sealed interface PlaceStep {
    /** Open the library. [delete]: a folder that's no longer wanted; [result]: how the move ended. */
    data class Open(val delete: String? = null, val result: MoveResult? = null) : PlaceStep

    /** The library's card isn't here: open nothing. The folder and result are as for [Open]. */
    data class Missing(val delete: String? = null, val result: MoveResult? = null) : PlaceStep

    /** Carry the move out before opening anything. */
    data class Move(val from: String, val to: String) : PlaceStep
}

/**
 * Decides what a start does with the library's place, apart from Android so it can be tested. The
 * library folder that's saved ([decide]'s current) changes only once a move's copy is complete and
 * safely written, so whatever cut a move short, that folder has the whole library.
 */
object PlaceRules {
    fun decide(current: String, present: Boolean, move: SavedMove?): PlaceStep = when {
        // It got there. What's left of the old copy goes, but only with the new one here to see.
        move != null && move.to == current ->
            if (present) PlaceStep.Open(move.from.takeIf { it != current }, MoveResult.Done) else PlaceStep.Missing()
        // Cut short, by a crash or a card pulled out: the half copy goes, and the library stays.
        move != null && move.running ->
            if (present) PlaceStep.Open(move.to, MoveResult.Interrupted) else PlaceStep.Missing(move.to, MoveResult.Interrupted)
        !present -> PlaceStep.Missing()
        move != null -> PlaceStep.Move(current, move.to)
        else -> PlaceStep.Open()
    }

    /** Whether [path] is a folder this app keeps a library in, so may delete: [internal], or its own folder on a card. */
    fun isOurs(path: String, internal: String, packageName: String): Boolean =
        path == internal || (".." !in path.split('/') && path.endsWith("/Android/data/$packageName/files/$FOLDER"))

    const val FOLDER = "library"
}
