package ng.kithso.android.place

import android.app.ActivityManager
import android.text.format.Formatter
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import ng.kithso.android.KithsongApp
import ng.kithso.android.R
import ng.kithso.android.ui.Icons
import ng.kithso.core.KithCoreException
import ng.kithso.core.LibraryMove
import ng.kithso.core.MoveCheck

/** What the app shows instead of the library while it can't be opened: the move, or the card it's waiting for. */
@Composable
fun ClosedScreen(app: KithsongApp) {
    val mover = app.mover
    if (mover != null) MoveScreen(mover) else CardMissingScreen(app)
}

@Composable
private fun FullScreen(icon: ImageVector, title: String, content: @Composable ColumnScope.() -> Unit) {
    Surface(color = MaterialTheme.colorScheme.surface, modifier = Modifier.fillMaxSize()) {
        Column(
            Modifier.fillMaxSize().safeDrawingPadding().verticalScroll(rememberScrollState()).padding(32.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(16.dp, Alignment.CenterVertically),
        ) {
            Icon(icon, contentDescription = null, tint = MaterialTheme.colorScheme.primary, modifier = Modifier.size(64.dp))
            Text(
                title,
                style = MaterialTheme.typography.headlineMedium,
                textAlign = TextAlign.Center,
                modifier = Modifier.semantics { heading() },
            )
            content()
        }
    }
}

@Composable
private fun Paragraph(text: String) {
    Text(
        text,
        style = MaterialTheme.typography.bodyLarge,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        textAlign = TextAlign.Center,
        modifier = Modifier.widthIn(max = 480.dp),
    )
}

/** The library is on a card that isn't in: opens it once it is, or resets the app. */
@Composable
private fun CardMissingScreen(app: KithsongApp) {
    var resetting by rememberSaveable { mutableStateOf(false) }
    LaunchedEffect(Unit) {
        while (!withContext(Dispatchers.IO) { app.places.present }) delay(1_000)
        app.restart()
    }
    FullScreen(Icons.SdCard, stringResource(R.string.card_missing_title)) {
        Paragraph(stringResource(R.string.card_missing_text))
        TextButton(onClick = { resetting = true }) { Text(stringResource(R.string.card_missing_reset)) }
    }
    if (resetting) {
        AlertDialog(
            onDismissRequest = { resetting = false },
            title = { Text(stringResource(R.string.reset_app_title)) },
            text = { Text(stringResource(R.string.card_missing_reset_text)) },
            confirmButton = {
                // Clears everything the app has on this device and ends it.
                TextButton(onClick = { app.getSystemService(ActivityManager::class.java).clearApplicationUserData() }) {
                    Text(stringResource(R.string.card_missing_reset_confirm), color = MaterialTheme.colorScheme.error)
                }
            },
            dismissButton = { TextButton(onClick = { resetting = false }) { Text(stringResource(R.string.cancel)) } },
        )
    }
}

@Composable
private fun MoveScreen(mover: LibraryMover) {
    val context = LocalContext.current
    val state by mover.state.collectAsState()
    val size = { bytes: Long -> Formatter.formatShortFileSize(context, bytes) }
    FullScreen(if (state.toCard) Icons.SdCard else Icons.Smartphone, stringResource(R.string.library_move_title)) {
        LinearProgressIndicator(progress = { state.fraction }, modifier = Modifier.widthIn(max = 480.dp).fillMaxWidth())
        Paragraph(
            when {
                state.cancelling -> stringResource(R.string.library_move_cancelling)
                state.phase == LibraryMove.PHASE_CHECKING -> stringResource(R.string.library_move_checking)
                state.phase == LibraryMove.PHASE_REMOVING -> stringResource(R.string.library_move_removing)
                state.phase == LibraryMove.PHASE_UNDOING -> stringResource(R.string.library_move_undoing)
                else -> pluralStringResource(
                    R.plurals.library_move_progress,
                    state.filesTotal,
                    state.filesDone,
                    state.filesTotal,
                    size(state.bytesDone),
                    size(state.bytesTotal),
                )
            },
        )
        Paragraph(stringResource(R.string.place_moving_text))
        TextButton(onClick = mover::cancel, enabled = state.canCancel && !state.cancelling) { Text(stringResource(R.string.cancel)) }
    }
}

/** Says how the last move ended, once, over the app it opened. */
@Composable
fun MoveResultDialog(places: LibraryPlaces) {
    var result by rememberSaveable { mutableStateOf(places.takeResult()) }
    val said = result ?: return
    AlertDialog(
        onDismissRequest = { result = null },
        text = { Text(stringResource(said.text)) },
        confirmButton = { TextButton(onClick = { result = null }) { Text(stringResource(R.string.ok)) } },
    )
}

@Composable
private fun name(place: Place): String = place.card ?: stringResource(R.string.place_device)

/**
 * Settings' Library location: this device or an SD card, which moves the library there. Only with
 * a card in, or the library on one. [busy]: an import or export is running, which moving would end.
 */
@Composable
fun LibraryPlaceRow(app: KithsongApp, busy: Boolean) {
    val places = app.places
    val all by produceState<List<Place>?>(null) {
        while (true) {
            value = withContext(Dispatchers.IO) { places.places() }
            delay(3_000) // a card put in while the page is open
        }
    }
    val found = all?.takeIf { it.size > 1 } ?: return
    val current = found.firstOrNull { it.dir == places.current } ?: return
    var choosing by rememberSaveable { mutableStateOf(false) }
    ListItem(
        leadingContent = { Icon(if (current.card != null) Icons.SdCard else Icons.Smartphone, contentDescription = null) },
        headlineContent = { Text(stringResource(R.string.library_location)) },
        supportingContent = { Text(if (busy) stringResource(R.string.place_busy) else name(current)) },
        modifier = Modifier.clickable(enabled = !busy) { choosing = true },
    )
    if (choosing && !busy) PlaceDialog(app, found, current) { choosing = false }
}

@Composable
private fun PlaceDialog(app: KithsongApp, all: List<Place>, current: Place, onDismiss: () -> Unit) {
    val context = LocalContext.current
    val size = { bytes: Long -> Formatter.formatShortFileSize(context, bytes) }
    // By folder, as a card taken out meanwhile leaves the list.
    var path by rememberSaveable { mutableStateOf(all.first { it != current }.dir.path) }
    val chosen = all.firstOrNull { it.dir.path == path } ?: current
    // What the move there takes, and what's in its way; null until known.
    val check by produceState<Pair<MoveCheck, Long>?>(null, chosen) {
        value = null
        if (chosen != current) value = withContext(Dispatchers.IO) { app.places.check(chosen) }
    }
    var failed by remember { mutableStateOf(false) }
    val (info, left) = check ?: (null to 0L)
    // A library left there goes first, which makes room.
    val fits = info != null && (info.ok || info.problem == LibraryMove.NO_SPACE && info.freeBytes + left >= info.neededBytes)
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.library_location)) },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.spacedBy(12.dp)) {
                Column(Modifier.selectableGroup()) {
                    all.forEach { place ->
                        Row(
                            Modifier.fillMaxWidth()
                                .selectable(place == chosen, role = Role.RadioButton) { path = place.dir.path }
                                .padding(vertical = 12.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            RadioButton(selected = place == chosen, onClick = null)
                            Text(name(place), style = MaterialTheme.typography.bodyLarge, modifier = Modifier.padding(start = 16.dp))
                        }
                    }
                }
                when {
                    failed -> Text(stringResource(R.string.place_move_failed), color = MaterialTheme.colorScheme.error)
                    chosen == current -> Text(stringResource(R.string.place_is_here))
                    info == null -> Text(stringResource(R.string.measuring))
                    fits -> {
                        Text(stringResource(R.string.place_move_text, size(info.libraryBytes)))
                        if (chosen.card != null) Text(stringResource(R.string.place_move_card_text))
                        if (left > 0) {
                            Text(stringResource(R.string.place_move_replace, size(left)), color = MaterialTheme.colorScheme.error)
                        }
                    }
                    info.problem == LibraryMove.NO_SPACE ->
                        Text(stringResource(R.string.place_needs, size(info.neededBytes), size(info.freeBytes)))
                    else -> Text(stringResource(R.string.place_cant_write))
                }
            }
        },
        confirmButton = {
            TextButton(
                enabled = fits && chosen != current && !failed,
                onClick = {
                    try {
                        app.places.ask(chosen, replace = left > 0)
                        app.restart()
                    } catch (e: KithCoreException) {
                        failed = true
                    }
                },
            ) { Text(stringResource(if (left > 0) R.string.place_move_replace_button else R.string.place_move_button)) }
        },
        dismissButton = { TextButton(onClick = onDismiss) { Text(stringResource(R.string.cancel)) } },
    )
}
