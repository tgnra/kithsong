package ng.kithso.android.ui

import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.animate
import androidx.compose.animation.core.spring
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.awaitTouchSlopOrCancellation
import androidx.compose.foundation.gestures.awaitVerticalTouchSlopOrCancellation
import androidx.compose.foundation.gestures.drag
import androidx.compose.foundation.gestures.verticalDrag
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.nestedscroll.NestedScrollConnection
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChange
import androidx.compose.ui.input.pointer.positionChangeIgnoreConsumed
import androidx.compose.ui.input.pointer.util.VelocityTracker
import androidx.compose.ui.input.pointer.util.addPointerInputChange
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.CustomAccessibilityAction
import androidx.compose.ui.semantics.customActions
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.paneTitle
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Velocity
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import ng.kithso.android.R
import ng.kithso.android.data.Track
import ng.kithso.android.playback.Playback
import ng.kithso.core.UpNextEntry
import kotlin.math.abs

/**
 * Whether the queue ends up open after a drag let go [progress] of the way there (0 the player,
 * 1 the queue) with the finger moving at [velocity] (negative is up): by a fling at
 * [flingVelocity] or more, else by whether it's past halfway.
 */
internal fun queueOpensOnRelease(progress: Float, velocity: Float, flingVelocity: Float): Boolean =
    if (abs(velocity) >= flingVelocity) velocity < 0 else progress >= 0.5f

/** [this] with the item at [from] moved to [to]. */
internal fun <T> List<T>.moved(from: Int, to: Int): List<T> = toMutableList().apply { add(to, removeAt(from)) }

/**
 * Where [id], dropped in the order [dragged], goes in up next as it is [now]: right after what's
 * above it in [dragged] and still there, as an entry may have begun to play, or been queued, while
 * it was dragged. -1 if it has gone itself.
 */
internal fun dropPlace(dragged: List<Int>, now: List<Int>, id: Int): Int {
    if (id !in now) return -1
    val others = now - id
    return others.indexOf(dragged.takeWhile { it != id }.lastOrNull { it in others }) + 1
}

/** How fast a release must be moving to count as a fling, whatever the position. */
private val QueueFlingVelocity = 400.dp

/**
 * The full player's view sliding up to show the queue beneath it: by its chevrons, by a drag, and
 * back on system back. It's part of the player rather than a page of the [BackStack], as the two
 * are one view that moves.
 */
@Stable
internal class QueueSlide(private val scope: CoroutineScope, open: Boolean) {
    /** How far the view moves: the player's height. */
    var page by mutableFloatStateOf(0f)

    /** How far it has moved: 0 is the player, 1 the queue. */
    var progress by mutableFloatStateOf(if (open) 1f else 0f)
        private set

    /** Where it's going or has come to rest. */
    var open by mutableStateOf(open)
        private set

    /** Whether any of the queue is on screen, or about to be. */
    val shown by derivedStateOf { this.open || progress > 0f }

    internal var flingVelocity = 0f
    private var settling: Job? = null

    fun show() = settle(true, 0f)
    fun hide() = settle(false, 0f)

    /** A finger has taken hold: whatever was sliding stays where it is. */
    fun grab() {
        settling?.cancel()
        settling = null
    }

    /** The finger moved [dy], down being positive. */
    fun dragBy(dy: Float) {
        if (page > 0f) pull(progress - dy / page)
    }

    /** Puts it at [to], as predictive back does. */
    fun pull(to: Float) {
        progress = to.coerceIn(0f, 1f)
    }

    fun release(velocity: Float) = settle(queueOpensOnRelease(progress, velocity, flingVelocity), velocity)

    private fun settle(to: Boolean, velocity: Float) {
        open = to
        settling?.cancel()
        settling = scope.launch {
            val speed = if (page > 0f) -velocity / page else 0f
            animate(progress, if (to) 1f else 0f, speed, spring(stiffness = Spring.StiffnessMediumLow)) { value, _ -> pull(value) }
        }
    }
}

/** A [QueueSlide] that stays open through a rotation. */
@Composable
internal fun rememberQueueSlide(): QueueSlide {
    val scope = rememberCoroutineScope()
    var saved by rememberSaveable { mutableStateOf(false) }
    val slide = remember { QueueSlide(scope, saved) }
    slide.flingVelocity = with(LocalDensity.current) { QueueFlingVelocity.toPx() }
    LaunchedEffect(slide.open) { saved = slide.open }
    return slide
}

/** System back from the queue: back to the player, part of the way with the gesture. */
@Composable
internal fun QueueBackHandler(slide: QueueSlide, enabled: Boolean) {
    PredictiveBackHandler(enabled = enabled && slide.open) { progress ->
        try {
            slide.grab()
            val from = slide.progress
            progress.collect { slide.pull(from - 0.2f * it.progress) }
            slide.hide()
        } catch (e: CancellationException) {
            slide.show()
            throw e
        }
    }
}

/**
 * Drags on this element slide the view towards what isn't showing: up from the player, down from
 * the queue. It leaves other gestures theirs, as [trackSwipe] does: a drag the other way is for
 * whatever's after one, such as the full player's swipe down, and one that's more across than up
 * and down, or that a child takes, isn't this. With [swipe], a press in a system gesture area
 * is the system's.
 */
internal fun Modifier.queueDrag(slide: QueueSlide, swipe: TrackSwipeState? = null): Modifier = pointerInput(slide) {
    awaitEachGesture {
        val down = awaitFirstDown(requireUnconsumed = false)
        if (swipe?.startsInSystemEdge(down.position) == true) return@awaitEachGesture
        val velocity = VelocityTracker()
        velocity.addPointerInputChange(down)
        val start = awaitVerticalTouchSlopOrCancellation(down.id) { change, overSlop ->
            val moved = change.position - down.position
            if ((if (slide.open) overSlop > 0 else overSlop < 0) && abs(moved.y) > abs(moved.x)) {
                change.consume()
                velocity.addPointerInputChange(change)
                slide.grab()
                slide.dragBy(overSlop)
            }
        } ?: return@awaitEachGesture
        val lifted = verticalDrag(start.id) { change ->
            velocity.addPointerInputChange(change)
            slide.dragBy(change.positionChange().y)
            change.consume()
        }
        // The last step comes with the lift, as in [trackSwipe].
        if (lifted) currentEvent.changes.firstOrNull { it.id == start.id }?.let { up ->
            slide.dragBy(up.positionChangeIgnoreConsumed().y)
        }
        slide.release(velocity.calculateVelocity().y)
    }
}

/**
 * Drags on this element, once its children have had what they want of them, go no further: not
 * to skip a track nor to dismiss the player. For the queue where it shares the player's view, as
 * in tabletop, so that a drag on the list that the list can't use, or on the empty queue, doesn't
 * take the player away.
 */
internal fun Modifier.keepsDrags(): Modifier = pointerInput(Unit) {
    awaitEachGesture {
        val down = awaitFirstDown(requireUnconsumed = false)
        val start = awaitTouchSlopOrCancellation(down.id) { change, _ -> change.consume() } ?: return@awaitEachGesture
        drag(start.id) { it.consume() }
    }
}

/**
 * A drag down the list past its top moves the view back towards the player, and on the way back
 * up moves the view before the list scrolls.
 */
private class QueueListScroll(private val slide: QueueSlide) : NestedScrollConnection {
    override fun onPreScroll(available: Offset, source: NestedScrollSource): Offset {
        if (source != NestedScrollSource.UserInput || available.y >= 0f || slide.progress >= 1f) return Offset.Zero
        slide.grab()
        slide.dragBy(available.y)
        return available
    }

    override fun onPostScroll(consumed: Offset, available: Offset, source: NestedScrollSource): Offset {
        if (source != NestedScrollSource.UserInput || available.y <= 0f) return Offset.Zero
        slide.grab()
        slide.dragBy(available.y)
        return available
    }

    override suspend fun onPreFling(available: Velocity): Velocity {
        if (slide.progress >= 1f) return Velocity.Zero
        slide.release(available.y)
        return available
    }
}

/**
 * The queue, under the full player: as Windows' popup has it, the heading and Clear, what's
 * playing, set apart, then a row for each entry of up next, in the order it plays, with its title,
 * its artist or how many tracks are left of it, how long it is, a handle to drag it by and an x to
 * take it out. Among them, while something's queued around it, is the rest of the album that's
 * playing, which drags like the others but has no x. Accessibility
 * services get moving and removing as actions on the row, which is what Windows' keys are there.
 *
 * With no [slide] it's beside the player rather than under it, as in tabletop: there's nothing to
 * close, and the list scrolls only itself.
 */
@Composable
internal fun QueuePage(playback: Playback, slide: QueueSlide?, modifier: Modifier = Modifier) {
    val entries = playback.upNext
    val listState = rememberLazyListState()
    val reorder = remember(listState) { ReorderState(listState) }
    // The order while a row is dragged, which only goes to the player when it's dropped.
    var dragging by remember { mutableStateOf<List<UpNextEntry>?>(null) }
    val rows = dragging ?: entries
    val more = playback.continueShuffling
    reorder.isMovable = { it != ContinueKey }
    reorder.onMove = { from, to ->
        // Read here, not as last composed: moves and the drop can come together.
        val now = dragging ?: playback.upNext
        val i = now.indexOfFirst { it.id == from }
        val j = now.indexOfFirst { it.id == to }
        if (i >= 0 && j >= 0) dragging = now.moved(i, j)
    }
    reorder.onDrop = { key ->
        val now = playback.upNext.map { it.id }
        val to = dropPlace(dragging?.map { it.id } ?: now, now, key as Int)
        if (to >= 0 && to != now.indexOf(key)) playback.moveUpNext(key, to)
        dragging = null
    }
    val title = stringResource(R.string.queue)
    val scroll = remember(slide) { slide?.let(::QueueListScroll) }
    Column(
        modifier.semantics { paneTitle = title },
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        Row(
            // Without the chevron, the heading lines up with the rows' handles.
            Modifier
                .widthIn(max = MaxQueueWidth)
                .fillMaxWidth()
                .padding(top = 4.dp, start = if (slide != null) 12.dp else 16.dp, end = 24.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            if (slide != null) IconButton(onClick = slide::hide) {
                Icon(Icons.ExpandMore, contentDescription = stringResource(R.string.close_queue))
            }
            Text(
                title,
                style = MaterialTheme.typography.titleLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f).padding(start = 4.dp).semantics { heading() },
            )
            OutlinedButton(onClick = playback::clearUpNext, enabled = rows.isNotEmpty()) {
                Text(stringResource(R.string.queue_clear))
            }
        }
        playback.track?.let { NowPlayingRow(it, Modifier.widthIn(max = MaxQueueWidth).fillMaxWidth()) }
        if (rows.isEmpty()) {
            Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                Text(
                    stringResource(R.string.queue_empty),
                    style = MaterialTheme.typography.bodyLarge,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            if (more != null) ContinueShufflingRow(more, Modifier.widthIn(max = MaxQueueWidth).fillMaxWidth())
        } else {
            LazyColumn(
                Modifier.weight(1f).widthIn(max = MaxQueueWidth).fillMaxWidth().then(if (scroll != null) Modifier.nestedScroll(scroll) else Modifier),
                state = listState,
            ) {
                itemsIndexed(rows, key = { _, entry -> entry.id }) { i, entry ->
                    val moveTo = { to: Int -> playback.moveUpNext(entry.id, to) }
                    QueueRow(
                        entry,
                        onMoveUp = if (i > 0) ({ moveTo(i - 1) }) else null,
                        onMoveDown = if (i < rows.lastIndex) ({ moveTo(i + 1) }) else null,
                        onRemove = { playback.removeUpNext(entry.id) },
                        handle = with(reorder) { Modifier.dragHandle(entry.id) },
                        lifted = entry.id == reorder.dragged,
                        modifier = if (entry.id == reorder.dragged) with(reorder) { Modifier.dragged(entry.id) } else Modifier.animateItem(),
                    )
                }
                if (more != null) item(key = ContinueKey) { ContinueShufflingRow(more, Modifier.animateItem()) }
            }
        }
    }
}

/**
 * What's playing, at the top of the queue: not a row of it, as it can't be moved or removed, so
 * it's set apart on a tinted card, headed Now playing, with a play mark where a row has its handle.
 */
@Composable
private fun NowPlayingRow(track: Track, modifier: Modifier) {
    val heading = stringResource(R.string.queue_now_playing)
    val onCard = MaterialTheme.colorScheme.onSecondaryContainer
    Column(
        modifier
            .padding(horizontal = 8.dp, vertical = 4.dp)
            .clip(RoundedCornerShape(12.dp))
            .background(MaterialTheme.colorScheme.secondaryContainer)
            .padding(vertical = 8.dp)
            .semantics(mergeDescendants = true) {},
    ) {
        Text(
            heading,
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.primary,
            modifier = Modifier.padding(start = 48.dp, end = 16.dp),
        )
        Row(verticalAlignment = Alignment.CenterVertically) {
            Box(Modifier.size(48.dp), contentAlignment = Alignment.Center) {
                Icon(Icons.Play, contentDescription = null, tint = MaterialTheme.colorScheme.primary)
            }
            Column(Modifier.weight(1f)) {
                Text(
                    track.title,
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = onCard,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                if (track.artist.isNotEmpty()) {
                    Text(track.artist, style = MaterialTheme.typography.bodyMedium, color = onCard, maxLines = 1, overflow = TextOverflow.Ellipsis)
                }
            }
            if (track.durationMs > 0) {
                Text(
                    formatTime(track.durationMs),
                    style = MaterialTheme.typography.bodyMedium,
                    color = onCard,
                    modifier = Modifier.padding(start = 8.dp, end = 16.dp),
                )
            }
        }
    }
}

/** The key of [ContinueShufflingRow] among the rows, whose keys are entry ids. */
private const val ContinueKey = "continue"

/**
 * What comes once the queue is done, under its rows: shuffled, the list that was playing goes on,
 * so it says Continue shuffling and its name, with a shuffle mark where a row has its handle.
 * Not a row of the queue: it can't be moved or removed, so it's quieter than one.
 */
@Composable
private fun ContinueShufflingRow(name: String, modifier: Modifier) {
    val secondary = MaterialTheme.colorScheme.onSurfaceVariant
    Row(
        modifier
            .fillMaxWidth()
            .heightIn(min = 56.dp)
            .padding(horizontal = 8.dp)
            .semantics(mergeDescendants = true) {},
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Box(Modifier.size(48.dp), contentAlignment = Alignment.Center) {
            Icon(Icons.Shuffle, contentDescription = null, tint = secondary)
        }
        Text(
            stringResource(R.string.queue_continue_shuffling, name),
            style = MaterialTheme.typography.bodyMedium,
            color = secondary,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.weight(1f).padding(end = 16.dp),
        )
    }
}

@Composable
private fun QueueRow(
    entry: UpNextEntry,
    onMoveUp: (() -> Unit)?,
    onMoveDown: (() -> Unit)?,
    onRemove: () -> Unit,
    handle: Modifier,
    lifted: Boolean,
    modifier: Modifier,
) {
    val moveUp = stringResource(R.string.move_up)
    val moveDown = stringResource(R.string.move_down)
    val remove = stringResource(R.string.queue_remove)
    val byline = entry.artist ?: if (entry.block) pluralStringResource(R.plurals.tracks, entry.tracks, entry.tracks) else null
    val secondary = MaterialTheme.colorScheme.onSurfaceVariant
    // The rest of the album that's playing: it says so in the accent colour, and moves like the
    // other rows but can't be removed.
    val title = when {
        !entry.rest -> entry.title
        entry.title.isEmpty() -> stringResource(R.string.queue_rest_untitled)
        else -> stringResource(R.string.queue_rest, entry.title)
    }
    Row(
        modifier
            .fillMaxWidth()
            .heightIn(min = 64.dp)
            .padding(horizontal = 8.dp)
            .clip(RoundedCornerShape(12.dp))
            .background(if (lifted) MaterialTheme.colorScheme.surfaceContainerHigh else Color.Transparent)
            .semantics(mergeDescendants = true) {
                customActions = listOfNotNull(
                    onMoveUp?.let { move -> CustomAccessibilityAction(moveUp) { move(); true } },
                    onMoveDown?.let { move -> CustomAccessibilityAction(moveDown) { move(); true } },
                    CustomAccessibilityAction(remove) { onRemove(); true }.takeUnless { entry.rest },
                )
            },
        verticalAlignment = Alignment.CenterVertically,
    ) {
        // The row says what can be done with it, so the handle needn't be a stop of its own.
        Box(handle.size(48.dp), contentAlignment = Alignment.Center) {
            Icon(Icons.DragHandle, contentDescription = null, tint = secondary)
        }
        Column(Modifier.weight(1f).padding(vertical = 8.dp), verticalArrangement = Arrangement.Center) {
            Text(
                title,
                style = MaterialTheme.typography.bodyLarge,
                fontWeight = if (entry.rest) FontWeight.SemiBold else null,
                color = if (entry.rest) MaterialTheme.colorScheme.primary else Color.Unspecified,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            if (byline != null) {
                Text(byline, style = MaterialTheme.typography.bodyMedium, color = secondary, maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
        }
        if (entry.durationMs > 0) {
            Text(
                formatTime(entry.durationMs),
                style = MaterialTheme.typography.bodyMedium,
                color = secondary,
                modifier = Modifier.padding(start = 8.dp),
            )
        }
        if (entry.rest) {
            Box(Modifier.size(48.dp)) // where the x would be, so the times line up
        } else {
            IconButton(onClick = onRemove) {
                Icon(Icons.Clear, contentDescription = remove, tint = secondary)
            }
        }
    }
}

/** So that on a tablet or in landscape a row's title stays near its time. */
private val MaxQueueWidth = 640.dp
