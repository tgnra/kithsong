package ng.kithso.core

/** How far a move has got; [phase] is a LibraryMove.PHASE_*. Returns true to stop it, while [onProgress]'s canCancel. */
fun interface MoveListener {
    fun onProgress(phase: Int, filesDone: Int, filesTotal: Int, bytesDone: Long, bytesTotal: Long, canCancel: Boolean): Boolean
}

/** Whether a library can move somewhere (mc_library_move_info): [problem] is 0 if it can. [freeBytes] is -1 if unknown. */
data class MoveCheck(val status: Int, val problem: Int, val libraryBytes: Long, val neededBytes: Long, val freeBytes: Long) {
    val ok: Boolean get() = status == 0 && problem == 0
}

/** How a move ended: [status] is an mc_status, 0 for done; otherwise the library is where it was. */
data class MoveOutcome(val status: Int, val problem: Int) {
    val ok: Boolean get() = status == 0
    val cancelled: Boolean get() = status == ArchiveOutcome.CANCELLED
    val noSpace: Boolean get() = problem == LibraryMove.NO_SPACE
}

/**
 * Moving the library to another folder (kithcore/library_move.h): copied, checked, and only then
 * removed from the old one. The library must be closed everywhere in the process.
 */
object LibraryMove {
    init {
        System.loadLibrary("kithsong_jni")
    }

    /** mc_move_problem's MC_MOVE_NO_SPACE. */
    const val NO_SPACE = 6

    // mc_move_phase
    const val PHASE_COPYING = 0
    const val PHASE_CHECKING = 1
    const val PHASE_REMOVING = 2
    const val PHASE_UNDOING = 3

    /** Whether the library in [from] can move to [to], an empty folder or one that isn't there yet. */
    fun check(from: String, to: String): MoveCheck {
        val v = nativeCheck(from, to) ?: throw OutOfMemoryError()
        return MoveCheck(v[0].toInt(), v[1].toInt(), v[2], v[3], v[4])
    }

    /** Moves it, on the caller's thread, and saves [to] as [settings]'s library folder once it's safely there. */
    fun move(from: String, to: String, settings: CoreSettings, listener: MoveListener): MoveOutcome {
        val v = nativeMove(from, to, settings.handle, listener) ?: throw OutOfMemoryError()
        return MoveOutcome(v[0], v[1])
    }

    private external fun nativeCheck(from: String, to: String): LongArray?
    private external fun nativeMove(from: String, to: String, settings: Long, listener: MoveListener): IntArray?
}
