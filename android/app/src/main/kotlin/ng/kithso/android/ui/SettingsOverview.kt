package ng.kithso.android.ui

import android.content.Context
import android.os.Environment
import android.os.StatFs
import android.text.format.Formatter
import androidx.compose.animation.animateContentSize
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import java.io.File
import java.text.NumberFormat
import ng.kithso.android.R
import ng.kithso.core.LibraryStats
import ng.kithso.core.LibraryTally

/** A card of Settings' overview: rounded, a step up from the page, as the sync pill is. */
@Composable
internal fun OverviewCard(modifier: Modifier = Modifier, content: @Composable () -> Unit) {
    Surface(
        shape = RoundedCornerShape(20.dp),
        color = MaterialTheme.colorScheme.surfaceContainerHigh,
        modifier = modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp),
    ) {
        Box(Modifier.padding(16.dp)) { content() }
    }
}

/**
 * A grey bar standing in for text not read yet, softly pulsing. Says nothing to accessibility
 * services; what it's in says what's awaited.
 */
@Composable
internal fun Skeleton(width: Dp, height: Dp = 14.dp, modifier: Modifier = Modifier) {
    val pulse = rememberInfiniteTransition(label = "skeleton")
    val alpha by pulse.animateFloat(
        initialValue = 0.06f,
        targetValue = 0.14f,
        animationSpec = infiniteRepeatable(tween(800), RepeatMode.Reverse),
        label = "skeleton alpha",
    )
    val colour = MaterialTheme.colorScheme.onSurface
    Box(
        modifier
            .size(width, height)
            .clip(RoundedCornerShape(4.dp))
            .drawBehind { drawRect(colour.copy(alpha = alpha)) },
    )
}

/**
 * The library's numbers at a glance: what's on this phone as tiles, and the rest of them under
 * More stats. [stats] is null until read, which shows placeholders the tiles' size, so nothing
 * jumps once they're in.
 */
@Composable
internal fun LibraryStatsCard(stats: LibraryStats?) {
    OverviewCard {
        if (stats != null && stats.all.tracks == 0L) {
            EmptyStats()
            return@OverviewCard
        }
        var more by rememberSaveable { mutableStateOf(false) }
        Column(Modifier.animateContentSize()) {
            Text(
                stringResource(R.string.stats_here),
                style = MaterialTheme.typography.labelLarge,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(bottom = 12.dp),
            )
            val here = stats?.here
            StatTiles(
                listOf(
                    stringResource(R.string.tracks_title) to here?.let { count(it.tracks) },
                    stringResource(R.string.section_albums) to here?.let { count(it.albums) },
                    stringResource(R.string.section_artists) to here?.let { count(it.artists) },
                    stringResource(R.string.stats_playing_time) to here?.let { playingTime(it.durationMs) },
                    stringResource(R.string.stats_plays) to stats?.let { count(it.plays) },
                    stringResource(R.string.stats_time_listened) to stats?.let { playingTime(it.listenedMs) },
                ),
            )
            if (stats != null && more) MoreStats(stats)
            if (stats != null) {
                TextButton(
                    onClick = { more = !more },
                    modifier = Modifier.align(Alignment.End).padding(top = 4.dp),
                ) {
                    Text(stringResource(if (more) R.string.stats_fewer else R.string.stats_more))
                    Icon(
                        if (more) Icons.ExpandLess else Icons.ExpandMore,
                        contentDescription = null,
                        modifier = Modifier.padding(start = 4.dp).size(18.dp),
                    )
                }
            }
        }
    }
}

/**
 * Numbers and what they count, in a grid: two across in a phone's card, three in a wider one,
 * where a playing time ("12 hr 34 min", which doesn't wrap) still fits. Null is one not read yet.
 */
@Composable
private fun StatTiles(tiles: List<Pair<String, String?>>) {
    BoxWithConstraints(Modifier.fillMaxWidth()) {
        val columns = if (maxWidth < 400.dp) 2 else 3
        Column(verticalArrangement = Arrangement.spacedBy(16.dp)) {
            tiles.chunked(columns).forEach { row ->
                Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                    row.forEach { (label, value) -> StatTile(label, value, Modifier.weight(1f)) }
                    repeat(columns - row.size) { Spacer(Modifier.weight(1f)) }
                }
            }
        }
    }
}

/** A number over what it counts, read out as one: the label first. */
@Composable
private fun StatTile(label: String, value: String?, modifier: Modifier) {
    val reading = stringResource(R.string.measuring)
    Column(modifier.clearAndSetSemantics { contentDescription = "$label: ${value ?: reading}" }) {
        if (value != null) {
            Text(value, style = MaterialTheme.typography.titleLarge, maxLines = 2)
        } else {
            Skeleton(width = 56.dp, height = 22.dp, modifier = Modifier.padding(vertical = 3.dp))
        }
        Text(label, style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
    }
}

/** The rest of the numbers, as label and value rows under small headings. */
@Composable
private fun MoreStats(s: LibraryStats) {
    Column(Modifier.padding(top = 16.dp)) {
        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant, modifier = Modifier.padding(bottom = 10.dp))
        // More of what's on this phone, under the tiles' own heading.
        MoreRow(stringResource(R.string.section_singles), count(s.here.singles))
        MoreRow(stringResource(R.string.stats_genres), count(s.here.genres))
        MoreRow(stringResource(R.string.stats_size), Formatter.formatShortFileSize(LocalContext.current, s.sizeBytes))
        // The same numbers twice say nothing when all of it is here.
        if (s.all != s.here) {
            MoreHeading(stringResource(R.string.stats_all))
            TallyRows(s.all)
        }
        MoreHeading(stringResource(R.string.stats_lists))
        MoreRow(stringResource(R.string.section_playlists), count(s.playlists + s.smartPlaylists))
        MoreRow(stringResource(R.string.section_album_groups), count(s.albumGroups + s.smartAlbumGroups))
        MoreHeading(stringResource(R.string.stats_listening))
        MoreRow(stringResource(R.string.stats_tracks_played), count(s.tracksPlayed))
    }
}

@Composable
private fun TallyRows(tally: LibraryTally) {
    MoreRow(stringResource(R.string.tracks_title), count(tally.tracks))
    MoreRow(stringResource(R.string.section_albums), count(tally.albums))
    MoreRow(stringResource(R.string.section_singles), count(tally.singles))
    MoreRow(stringResource(R.string.section_artists), count(tally.artists))
    MoreRow(stringResource(R.string.stats_genres), count(tally.genres))
    MoreRow(stringResource(R.string.stats_playing_time), playingTime(tally.durationMs))
}

@Composable
private fun MoreHeading(title: String) {
    Text(
        title,
        style = MaterialTheme.typography.labelLarge,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.padding(top = 16.dp, bottom = 4.dp).semantics { heading() },
    )
}

/** A number and what it counts, read out as one. */
@Composable
private fun MoreRow(label: String, value: String) {
    Row(
        Modifier.fillMaxWidth().padding(vertical = 6.dp).semantics(mergeDescendants = true) {},
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(label, style = MaterialTheme.typography.bodyMedium, modifier = Modifier.weight(1f))
        Text(value, style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
    }
}

@Composable
private fun EmptyStats() {
    Column(Modifier.fillMaxWidth().padding(vertical = 8.dp), horizontalAlignment = Alignment.CenterHorizontally) {
        Icon(
            Icons.LibraryMusic,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(40.dp),
        )
        Text(
            stringResource(R.string.empty_title),
            style = MaterialTheme.typography.titleMedium,
            modifier = Modifier.padding(top = 8.dp),
        )
        Text(
            stringResource(R.string.stats_empty_text),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.Center,
            modifier = Modifier.padding(top = 4.dp),
        )
    }
}

/** The device's storage: its size, what's free, and how much of the rest is Kithsong's own. */
internal data class DeviceStorage(val total: Long, val free: Long, val app: Long) {
    val other: Long get() = (total - free - app).coerceAtLeast(0)
}

/**
 * Measures [DeviceStorage]: the internal storage, which holds the library, from StatFs, and
 * Kithsong's share of it from what's in its own folders: the library (in the no-backup files),
 * the art caches, its databases and settings, and its folder on the shared storage, which on a
 * phone is the same disk. Not the app itself. Slow for a big library: call off the main thread.
 */
internal fun Context.measureStorage(): DeviceStorage {
    val stat = StatFs(Environment.getDataDirectory().path)
    val total = stat.totalBytes
    val free = stat.availableBytes
    val roots = listOfNotNull(dataDir, externalCacheDir?.parentFile)
        .mapNotNull { runCatching { it.canonicalFile }.getOrNull() }
        .distinct()
    // A folder inside another is counted with it.
    val outer = roots.filter { r -> roots.none { o -> o != r && r.path.startsWith(o.path + File.separator) } }
    val app = outer.sumOf(::folderSize).coerceAtMost((total - free).coerceAtLeast(0))
    return DeviceStorage(total, free, app)
}

/**
 * The size of the files under [dir], not following links out of it (the app's lib link, say,
 * which is the installed app's). [dir] itself is resolved first, as the app's folders come
 * through links (/data/user/0 to /data/data), and otherwise every folder under it would look
 * like a link and be skipped.
 */
internal fun folderSize(dir: File): Long {
    var size = 0L
    val stack = ArrayDeque(listOf(runCatching { dir.canonicalFile }.getOrDefault(dir)))
    while (stack.isNotEmpty()) {
        val d = stack.removeLast()
        for (f in d.listFiles() ?: continue) {
            if (f.isDirectory) {
                val link = runCatching { f.canonicalPath != f.absolutePath }.getOrDefault(true)
                if (!link) stack.addLast(f)
            } else {
                size += f.length()
            }
        }
    }
    return size
}

/**
 * The device's storage as a ring, Kithsong's share first from the top, then the rest used, then
 * what's free, with a key that says each in words; [storage] is null until measured.
 */
@Composable
internal fun StorageCard(storage: DeviceStorage?) {
    val context = LocalContext.current
    val size = { bytes: Long -> Formatter.formatShortFileSize(context, bytes) }
    val colours = MaterialTheme.colorScheme
    val appColour = colours.primary
    val otherColour = colours.tertiary
    val freeColour = colours.outlineVariant
    OverviewCard {
        Row(verticalAlignment = Alignment.CenterVertically) {
            val description = storage?.let {
                stringResource(R.string.storage_chart_description, size(it.total), size(it.app), size(it.other), size(it.free))
            } ?: stringResource(R.string.measuring)
            Box(
                Modifier.size(ChartSize).clearAndSetSemantics { contentDescription = description },
                contentAlignment = Alignment.Center,
            ) {
                StorageRing(
                    storage?.let { listOf(it.app to appColour, it.other to otherColour, it.free to freeColour) },
                    track = freeColour,
                    modifier = Modifier.fillMaxSize(),
                )
                Column(horizontalAlignment = Alignment.CenterHorizontally) {
                    if (storage != null) {
                        Text(size(storage.total), style = MaterialTheme.typography.titleMedium)
                    } else {
                        Skeleton(width = 48.dp, height = 18.dp)
                    }
                    Text(
                        stringResource(R.string.storage_total),
                        style = MaterialTheme.typography.labelSmall,
                        color = colours.onSurfaceVariant,
                    )
                }
            }
            Spacer(Modifier.width(20.dp))
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(12.dp)) {
                val share = { bytes: Long ->
                    storage?.let {
                        val fraction = if (it.total > 0) bytes.toDouble() / it.total else 0.0
                        // A small share, as Kithsong's often is, to two places rather than 0%.
                        val format = NumberFormat.getPercentInstance().apply {
                            maximumFractionDigits = if (fraction > 0 && fraction < 0.01) 2 else 0
                        }
                        val percent = format.format(fraction)
                        context.getString(R.string.storage_share, size(bytes), percent)
                    }
                }
                LegendRow(appColour, stringResource(R.string.app_name), share(storage?.app ?: 0))
                LegendRow(otherColour, stringResource(R.string.storage_other), share(storage?.other ?: 0))
                LegendRow(freeColour, stringResource(R.string.storage_free), share(storage?.free ?: 0))
            }
        }
    }
}

/** A key's colour, name and size; the chart has said it all already, so it's quiet to accessibility. */
@Composable
private fun LegendRow(colour: Color, label: String, value: String?) {
    Row(Modifier.clearAndSetSemantics {}, verticalAlignment = Alignment.Top) {
        Box(Modifier.padding(top = 4.dp).size(12.dp).clip(CircleShape).background(colour))
        Column(Modifier.padding(start = 10.dp)) {
            Text(label, style = MaterialTheme.typography.bodyMedium)
            if (value != null) {
                Text(value, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
            } else {
                Skeleton(width = 72.dp, height = 12.dp, modifier = Modifier.padding(top = 4.dp))
            }
        }
    }
}

/**
 * A ring of [segments], sizes and colours, clockwise from the top with a small gap between
 * each; a share too small to see is drawn just big enough to. Null draws the empty [track].
 */
@Composable
private fun StorageRing(segments: List<Pair<Long, Color>>?, track: Color, modifier: Modifier) {
    Canvas(modifier) {
        val stroke = RingWidth.toPx()
        val inset = stroke / 2
        val arcSize = androidx.compose.ui.geometry.Size(size.width - stroke, size.height - stroke)
        val topLeft = androidx.compose.ui.geometry.Offset(inset, inset)
        val radius = arcSize.width / 2
        val shown = segments?.filter { it.first > 0 }.orEmpty()
        val total = shown.sumOf { it.first }.toFloat()
        if (shown.isEmpty() || total <= 0f) {
            drawArc(track.copy(alpha = 0.5f), 0f, 360f, false, topLeft, arcSize, style = Stroke(stroke))
            return@Canvas
        }
        val gap = if (shown.size > 1) Math.toDegrees((RingGap.toPx() / radius).toDouble()).toFloat() else 0f
        val minimum = gap + 3f
        // Each share's sweep, the small ones raised to the minimum at the biggest one's cost.
        val sweeps = shown.map { maxOf(it.first / total * 360f, minimum) }.toMutableList()
        val over = sweeps.sum() - 360f
        if (over > 0f) {
            val biggest = sweeps.indices.maxBy { sweeps[it] }
            sweeps[biggest] -= over
        }
        var start = -90f
        shown.forEachIndexed { i, (_, colour) ->
            drawArc(colour, start + gap / 2, (sweeps[i] - gap).coerceAtLeast(0.5f), false, topLeft, arcSize, style = Stroke(stroke))
            start += sweeps[i]
        }
    }
}

private val ChartSize = 120.dp
private val RingWidth = 14.dp
private val RingGap = 2.dp

/** [n] in the language's digits and grouping. */
private fun count(n: Long): String = NumberFormat.getIntegerInstance().format(n)
