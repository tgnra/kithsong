package ng.kithso.android.place

import android.content.Context
import android.util.Log
import java.io.File
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import ng.kithso.core.LibraryMove

/** How far the move has got. [phase] is a LibraryMove.PHASE_*; [result] is set once it's over. */
data class MoveState(
    val toCard: Boolean,
    val phase: Int = LibraryMove.PHASE_COPYING,
    val filesDone: Int = 0,
    val filesTotal: Int = 0,
    val bytesDone: Long = 0,
    val bytesTotal: Long = 0,
    val canCancel: Boolean = false,
    val cancelling: Boolean = false,
    val result: MoveResult? = null,
) {
    val fraction: Float get() = if (bytesTotal > 0) (bytesDone.toFloat() / bytesTotal).coerceIn(0f, 1f) else 0f
    val percent: Int get() = (fraction * 100).toInt()
}

/**
 * Moves the library in a process that has opened nothing ([ng.kithso.android.KithsongApp.closed]),
 * with [MoveService] keeping it running. [onOver] then starts the app again, on the library
 * wherever it now is.
 */
class LibraryMover(
    private val context: Context,
    private val places: LibraryPlaces,
    private val step: PlaceStep.Move,
    private val scope: CoroutineScope,
    private val onOver: (MoveState) -> Unit,
) {
    private val _state = MutableStateFlow(MoveState(toCard = step.to != places.internal.path))
    val state: StateFlow<MoveState> = _state

    private var started = false

    @Volatile private var stop = false

    /** Starts the move, the first time it's called. */
    fun start() {
        if (started) return
        started = true
        MoveService.start(context)
        scope.launch(Dispatchers.IO) {
            val result = try {
                move()
            } catch (e: Exception) {
                Log.e(TAG, "Couldn't move the library", e)
                MoveResult.Failed
            }
            places.finished(result)
            _state.value = _state.value.copy(result = result, canCancel = false)
            withContext(Dispatchers.Main) { onOver(_state.value) }
        }
    }

    fun cancel() {
        stop = true
        if (_state.value.canCancel) _state.value = _state.value.copy(cancelling = true)
    }

    private fun move(): MoveResult {
        places.running()
        val to = File(step.to)
        if (places.replaces) places.delete(to)
        val outcome = LibraryMove.move(step.from, step.to, places.saved) { phase, filesDone, filesTotal, bytesDone, bytesTotal, canCancel ->
            val old = _state.value
            _state.value = old.copy(
                phase = phase,
                filesDone = filesDone,
                filesTotal = filesTotal,
                bytesDone = bytesDone,
                bytesTotal = bytesTotal,
                canCancel = canCancel,
                cancelling = stop && canCancel || old.cancelling,
            )
            stop
        }
        Log.i(TAG, "Library move from ${step.from} to ${step.to}: ${outcome.status}, ${outcome.problem}")
        return when {
            outcome.ok -> {
                places.delete(File(step.from)) // whatever wouldn't go
                MoveResult.Done
            }
            outcome.cancelled -> MoveResult.Cancelled
            outcome.noSpace -> MoveResult.NoSpace
            else -> MoveResult.Failed
        }
    }

    private companion object {
        const val TAG = "kithsong"
    }
}
