package ng.kithso.android.ui

import android.app.Activity
import android.content.ActivityNotFoundException
import android.util.Log
import android.view.WindowManager
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.union
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ListItem
import androidx.compose.material3.ListItemDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.Saver
import androidx.compose.runtime.saveable.listSaver
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalResources
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.PopupProperties
import ng.kithso.android.R
import ng.kithso.android.data.ArtRef
import ng.kithso.android.data.TagChoice
import ng.kithso.android.data.TagEditor
import ng.kithso.android.data.TagResult
import ng.kithso.android.data.TagTarget
import ng.kithso.android.data.TagValues
import ng.kithso.android.playback.Playback
import ng.kithso.android.ui.art.AlbumArt
import ng.kithso.core.AlbumFlags
import ng.kithso.core.AlbumTags
import ng.kithso.core.ArtistTags
import ng.kithso.core.CoreEdit
import ng.kithso.core.EditChoice
import ng.kithso.core.EditWatch
import ng.kithso.core.ReleaseInfo
import ng.kithso.core.TrackFields as TagBits
import ng.kithso.core.TrackTags
import kotlinx.coroutines.MainScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.io.File
import kotlin.math.roundToInt

/**
 * The form's text boxes, by what they hold. A track's form has its album's too, [Album] and
 * [AlbumArtist], and the Singles ones for the album treated as singles it's on, edited with it.
 * The Uid ones aren't boxes: they're the album or artist picked from what a box offered, "" once
 * the box is typed in, kept with the text so a rotation keeps them too.
 */
internal enum class TagField {
    Title, Name, Artist, SortName, TrackNo, DiscNo, Year, OriginalYear, Genre, Release,
    Album, AlbumArtist, SinglesTitle, SinglesArtist, SinglesYear, SinglesOriginalYear,
    ArtistUid, AlbumUid, AlbumArtistUid, SinglesArtistUid,
}

/** Which of a form's fields hold an album's tags: its own, or those of a single's album treated as singles. */
internal data class AlbumKeys(
    val title: TagField,
    val artist: TagField,
    val year: TagField,
    val originalYear: TagField,
    val artistUid: TagField,
) {
    companion object {
        val Own = AlbumKeys(TagField.Title, TagField.Artist, TagField.Year, TagField.OriginalYear, TagField.ArtistUid)
        val Singles = AlbumKeys(
            TagField.SinglesTitle, TagField.SinglesArtist, TagField.SinglesYear, TagField.SinglesOriginalYear,
            TagField.SinglesArtistUid,
        )
    }
}

/** A cover the form shows and can change: [art] what's there, [canSet] whether there's somewhere for another, [chosen] the user's. */
internal data class TagCover(val art: ArtRef?, val canSet: Boolean, val chosen: Boolean)

/** The cover [this] has in the form: an album's, the shared one of a single's album treated as singles, a single's; null for none. */
internal fun TagValues?.cover(): TagCover? = when (this) {
    is TagValues.Album -> TagCover(art, canSetArt, flags.artChosen)
    is TagValues.Track -> album?.cover() ?: if (single) TagCover(art, canSetArt, artChosen && tags.albumUid.isNotEmpty()) else null
    else -> null
}

private const val TAG = "kithsong"
private const val YEAR_DIGITS = 4
private const val NUMBER_DIGITS = 3

/** What the picker offers: all the core takes for a cover. */
private val CoverTypes = arrayOf("image/jpeg", "image/png")

/**
 * The tag editor's form: its text as typed, an album's flags or a single's mix, a new cover, and
 * [saved], what the library has, null until it's been read (or if it couldn't be). What's typed
 * is kept through a rotation, so [restored] is what [kept] said, which wins over what's read in.
 */
@Stable
internal class TagForm(val target: TagTarget, private val restored: List<String>? = null) {
    private val text = mutableStateMapOf<TagField, String>()
    var noScrobble by mutableStateOf(false)
    var mix by mutableStateOf(false)
    var singles by mutableStateOf(false)
    var saved by mutableStateOf<TagValues?>(null)
    var saving by mutableStateOf(false)

    /** A cover chosen for Save to keep, shown in place of the album's own. */
    var newArt by mutableStateOf<ArtRef?>(null)

    /** Automatic cover was pressed, for Save to go back to it. */
    var resetArt by mutableStateOf(false)

    /** A cover picked is being read and checked. */
    var reading by mutableStateOf(false)

    /** What the form has to say, and if [failed], it's that something went wrong. */
    var message by mutableStateOf<String?>(null)
    var failed by mutableStateOf(false)

    /** Cancel was pressed during a save, which stops at the next file. */
    var stopping by mutableStateOf(false)

    init {
        if (restored != null) {
            TagField.entries.forEachIndexed { i, field -> text[field] = restored[i] }
            noScrobble = restored[TagField.entries.size].toBoolean()
            mix = restored[TagField.entries.size + 1].toBoolean()
            // Gone if the cache was cleared meanwhile, and then it's as if it was never chosen.
            newArt = File(restored[TagField.entries.size + 2]).takeIf(File::isFile)?.let {
                ArtRef(target.uid, "", it.path, it.lastModified())
            }
            resetArt = restored[TagField.entries.size + 3].toBoolean()
            singles = restored.getOrNull(TagField.entries.size + 4).toBoolean()
        }
    }

    operator fun get(field: TagField): String = text[field].orEmpty()

    operator fun set(field: TagField, value: String) {
        text[field] = value
    }

    /** Whether there's something to edit and it can be edited now. */
    val editable: Boolean get() = saved != null && !saving && !reading

    /** The library's [values], read in: what the form starts from, unless it was [restored]. */
    fun start(values: TagValues) {
        saved = values
        if (restored != null) return
        when (values) {
            is TagValues.Album -> {
                fill(values.tags)
                noScrobble = values.flags.noScrobble
                mix = values.flags.mix
                singles = values.flags.singles
            }
            is TagValues.Artist -> {
                this[TagField.Name] = values.tags.name
                this[TagField.SortName] = values.tags.sortName
            }
            is TagValues.Track -> {
                this[TagField.Title] = values.tags.title
                this[TagField.Artist] = values.tags.artist
                this[TagField.TrackNo] = numberText(values.tags.trackNo)
                this[TagField.DiscNo] = numberText(values.tags.discNo)
                this[TagField.Year] = numberText(values.tags.year)
                this[TagField.Genre] = values.tags.genre
                this[TagField.ArtistUid] = values.tags.artistUid
                this[TagField.Album] = values.tags.album
                this[TagField.AlbumArtist] = values.tags.albumArtist
                this[TagField.AlbumUid] = values.tags.albumUid
                this[TagField.AlbumArtistUid] = values.tags.albumArtistUid
                mix = values.mix
                // Its album treated as singles, edited with it: a single's own mix isn't, then.
                values.album?.let { album ->
                    fill(album.tags, AlbumKeys.Singles)
                    noScrobble = album.flags.noScrobble
                    mix = album.flags.mix
                    singles = album.flags.singles
                }
            }
            is TagValues.Tracks -> {
                this[TagField.Artist] = values.tags.artist
                this[TagField.DiscNo] = numberText(values.tags.discNo)
                this[TagField.Year] = numberText(values.tags.year)
                this[TagField.Genre] = values.tags.genre
                this[TagField.ArtistUid] = values.tags.artistUid
                this[TagField.Album] = values.tags.album
                this[TagField.AlbumArtist] = values.tags.albumArtist
                this[TagField.AlbumUid] = values.tags.albumUid
                this[TagField.AlbumArtistUid] = values.tags.albumArtistUid
            }
        }
    }

    /** Which fields hold the album's tags that a release fills in: the album's, or a single's album's. */
    val albumKeys: AlbumKeys get() = if ((saved as? TagValues.Track)?.album != null) AlbumKeys.Singles else AlbumKeys.Own

    /** Fills in an album's tags: as read in, or a release's, for Save to keep. */
    fun fill(tags: AlbumTags, keys: AlbumKeys = albumKeys) {
        this[keys.title] = tags.title
        this[keys.artist] = tags.artist
        this[keys.year] = numberText(tags.year)
        this[keys.originalYear] = numberText(tags.originalYear)
        this[TagField.Release] = tags.mbAlbumId
        this[keys.artistUid] = tags.artistUid
    }

    /** The album's tags as the form has them, in [keys]. */
    private fun albumTags(keys: AlbumKeys) = AlbumTags(
        this[keys.title], this[keys.artist], number(keys.year), number(keys.originalYear), this[TagField.Release],
        this[keys.artistUid],
    )

    /** What the form says, as the library would have it: 007 is 7, and nothing is 0, unknown. */
    fun values(): TagValues? = when (val was = saved) {
        null -> null
        is TagValues.Album -> was.copy(
            tags = albumTags(AlbumKeys.Own),
            flags = was.flags.copy(noScrobble = noScrobble, mix = mix, singles = singles),
            newArt = newArt,
            resetArt = resetArt,
        )
        is TagValues.Artist -> TagValues.Artist(ArtistTags(this[TagField.Name], this[TagField.SortName]))
        is TagValues.Track -> {
            val album = was.album
            was.copy(
                tags = TrackTags(
                    this[TagField.Title], this[TagField.Artist], number(TagField.TrackNo), number(TagField.DiscNo),
                    number(TagField.Year), this[TagField.Genre], this[TagField.ArtistUid], this[TagField.Album],
                    this[TagField.AlbumArtist], this[TagField.AlbumUid], this[TagField.AlbumArtistUid], was.tags.albumTracks,
                ),
                // On an album treated as singles the flags and the cover are the album's.
                mix = if (album != null) was.mix else mix,
                newArt = if (was.single) newArt else null,
                resetArt = was.single && resetArt,
                album = album?.copy(
                    tags = albumTags(AlbumKeys.Singles),
                    flags = album.flags.copy(noScrobble = noScrobble, mix = mix, singles = singles),
                    newArt = newArt,
                    resetArt = resetArt,
                ),
            )
        }
        is TagValues.Tracks -> was.copy(
            tags = was.tags.copy(
                artist = this[TagField.Artist], artistUid = this[TagField.ArtistUid], discNo = number(TagField.DiscNo),
                year = number(TagField.Year), genre = this[TagField.Genre], album = this[TagField.Album],
                albumArtist = this[TagField.AlbumArtist], albumUid = this[TagField.AlbumUid],
                albumArtistUid = this[TagField.AlbumArtistUid],
            ),
        )
    }

    /** Whether field [bit] ([TrackFields]) is one several tracks differ in, so empty keeps each one's. */
    fun mixed(bit: Int): Boolean = ((saved as? TagValues.Tracks)?.mixed ?: 0) and bit != 0

    /** Whether leaving now would lose something. */
    val changed: Boolean get() = saved != null && values() != saved

    private fun number(field: TagField) = this[field].toIntOrNull() ?: 0

    private fun numberText(n: Int) = if (n != 0) n.toString() else ""

    /** What a rotation keeps, for [restored]: a new cover by its file, which is what lasts. */
    fun kept(): List<String> =
        TagField.entries.map { this[it] } + noScrobble.toString() + mix.toString() + newArt?.file.orEmpty() + resetArt.toString() +
            singles.toString()

    companion object {
        /** Keeps what's in the form once it's been read in; what the library has is read again. */
        fun saver(target: TagTarget): Saver<TagForm, Any> = listSaver(
            save = { form -> if (form.saved == null) emptyList() else form.kept() },
            restore = { TagForm(target, it.takeIf(List<String>::isNotEmpty)) },
        )
    }
}

/**
 * The tag editor, ported from Windows' (edit_dialog.c), as a page over everything. Nothing
 * changes until Save.
 *
 * A picked cover is read and checked off the main thread ([TagEditor.takeCover]); Save keeps
 * it after the tags, and leaving drops it. It lasts through a rotation as a file. Save calls
 * only what changed, off the main thread ([TagEditor.save]); Cancel during a save stops once
 * the file being copied is done, with nothing changed.
 *
 * Android lets a file be replaced while it's open, so the track playing plays on from its old
 * file. But a queue knows its tracks by path, and an edit can move them, so once saved
 * [playback]'s queue is given their new paths and titles ([Playback.updateQueue]).
 */
@Composable
internal fun TagEditorScreen(editor: TagEditor, playback: Playback, target: TagTarget, onClose: () -> Unit) {
    val form = rememberSaveable(target, saver = TagForm.saver(target)) { TagForm(target) }
    var searching by rememberSaveable(target) { mutableStateOf(false) }
    var asking by rememberSaveable(target) { mutableStateOf(false) }
    val context = LocalContext.current
    val resources = LocalResources.current
    // The form makes room for the keyboard itself. Left to pan as well, the window slides the
    // whole page out of sight in landscape, where the box is lower than the keyboard's top.
    val window = (context as? Activity)?.window
    DisposableEffect(window) {
        val mode = window?.attributes?.softInputMode
        window?.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE)
        onDispose { if (mode != null) window.setSoftInputMode(mode) }
    }
    LaunchedEffect(form) {
        when (val read = editor.read(target)) {
            is TagResult.Ok -> form.start(read.value)
            // An empty form with only Cancel to press, saying why.
            is TagResult.Failed -> {
                form.failed = true
                form.message = if (read.status == CoreEdit.ERR_NOT_FOUND) resources.getString(R.string.edit_gone)
                else resources.getString(R.string.edit_load_failed, CoreEdit.statusText(read.status))
            }
        }
    }
    Box(Modifier.fillMaxSize()) {
        DismissibleScreen(
            DismissDirection.Right,
            onDismissed = {
                form.newArt?.let(editor::dropCover) // kept by now, if it was saved
                onClose()
            },
            modifier = if (searching) Modifier.clearAndSetSemantics {} else Modifier,
            backEnabled = !searching && !form.saving && !form.changed,
            // A stray swipe would lose the edit: only back or Cancel close it.
            draggable = false,
        ) { dismiss ->
            val leave = { if (form.changed) asking = true else dismiss() }
            val stop = {
                form.stopping = true
                form.message = resources.getString(R.string.edit_stopping)
            }
            BackHandler(enabled = !searching && (form.saving || form.changed)) { if (form.saving) stop() else leave() }
            TagPage(editor, playback, form, onLeave = { if (form.saving) stop() else leave() }, onSaved = { dismiss() }, onSearch = { searching = true })
            if (asking) {
                AlertDialog(
                    onDismissRequest = { asking = false },
                    title = { Text(stringResource(R.string.edit_discard_title)) },
                    confirmButton = {
                        TextButton(onClick = {
                            asking = false
                            dismiss()
                        }) {
                            Text(stringResource(R.string.edit_discard), color = MaterialTheme.colorScheme.error)
                        }
                    },
                    dismissButton = {
                        TextButton(onClick = { asking = false }) { Text(stringResource(R.string.edit_keep_editing)) }
                    },
                )
            }
        }
        if (searching) {
            DismissibleScreen(DismissDirection.Right, onDismissed = { searching = false }) { dismiss ->
                ReleaseSearchPage(
                    editor,
                    (form.saved as? TagValues.Track)?.tags?.albumUid ?: target.uid,
                    form[form.albumKeys.artist],
                    form[form.albumKeys.title],
                    onBack = { dismiss() },
                    onUse = { tags ->
                        form.fill(tags)
                        form.message = null
                        dismiss()
                    },
                )
            }
        }
    }
}

/** A page of the editor: [start] (Cancel or back), [title] and [end] along the top, over [content]. */
@Composable
private fun TagFrame(
    title: String,
    start: @Composable () -> Unit,
    end: @Composable () -> Unit,
    content: @Composable ColumnScope.() -> Unit,
) {
    Surface(color = MaterialTheme.colorScheme.surface, modifier = Modifier.fillMaxSize()) {
        Column(
            Modifier
                .fillMaxSize()
                .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Horizontal))
                // Whichever is taller: the keyboard stands on the navigation bar's space.
                .windowInsetsPadding(WindowInsets.ime.union(WindowInsets.navigationBars).only(WindowInsetsSides.Bottom)),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Row(Modifier.fillMaxWidth().statusBarsPadding().padding(4.dp), verticalAlignment = Alignment.CenterVertically) {
                start()
                Text(
                    title,
                    style = MaterialTheme.typography.titleLarge,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f).padding(horizontal = 8.dp).semantics { heading() },
                )
                end()
            }
            content()
        }
    }
}

@Composable
private fun TagPage(
    editor: TagEditor,
    playback: Playback,
    form: TagForm,
    onLeave: () -> Unit,
    onSaved: () -> Unit,
    onSearch: () -> Unit,
) {
    val scope = rememberCoroutineScope()
    val resources = LocalResources.current
    val focus = LocalFocusManager.current
    var askMerge by remember { mutableStateOf<String?>(null) } // the other artist, while the question's up
    val saveAs: (TagValues) -> Unit = saveAs@{ now ->
        val was = form.saved ?: return@saveAs
        if (form.saving) return@saveAs // a second Save while the name was looked up
        form.saving = true
        form.failed = false
        form.message = resources.getString(R.string.edit_saving)
        val watch = object : EditWatch {
            override fun progress(done: Int, total: Int) {
                if (!form.stopping) form.message = resources.getString(R.string.edit_saving_files, done, total)
            }

            override fun cancelled() = form.stopping
        }
        // Not the page's scope: the save goes on when the phone's turned, and the queue has to hear of it.
        MainScope().launch {
            val result = editor.save(form.target, was, now, watch)
            form.saved = result.saved // what did get saved is saved: a second try leaves it out
            if (result.saved != was) {
                val queue = playback.queueTracks
                val fresh = if (queue.isEmpty()) queue else editor.freshTracks(queue)
                if (fresh != queue) {
                    Log.i(TAG, "The edit changed the queue's tracks: giving the player the new ones")
                    playback.updateQueue(fresh)
                }
            }
            form.saving = false
            form.stopping = false
            if (result.status == 0) {
                form.message = null
                onSaved()
            } else {
                form.failed = result.status != CoreEdit.ERR_CANCELLED
                form.message = when (result.status) {
                    CoreEdit.ERR_NOT_FOUND -> resources.getString(R.string.edit_gone)
                    CoreEdit.ERR_IN_USE -> resources.getString(R.string.edit_in_use)
                    CoreEdit.ERR_CANCELLED -> resources.getString(R.string.edit_save_stopped)
                    else -> resources.getString(R.string.edit_save_failed, CoreEdit.statusText(result.status))
                }
            }
        }
    }
    val save: () -> Unit = save@{
        val was = form.saved ?: return@save
        val now = form.values() ?: return@save
        if (form.saving) return@save
        focus.clearFocus()
        if (now == was) {
            onSaved() // there's nothing to lose
            return@save
        }
        if (was is TagValues.Artist && now is TagValues.Artist && now.tags.name != was.tags.name) {
            scope.launch {
                val other = editor.artistSameName(form.target.uid, now.tags.name)
                if (other != null) askMerge = other else saveAs(now)
            }
            return@save
        }
        saveAs(now)
    }
    askMerge?.let { other ->
        val now = form.values() as? TagValues.Artist
        AlertDialog(
            onDismissRequest = { askMerge = null },
            title = { Text(stringResource(R.string.edit_merge_title)) },
            text = { Text(stringResource(R.string.edit_merge_text, now?.tags?.name.orEmpty())) },
            confirmButton = {
                TextButton(onClick = {
                    askMerge = null
                    now?.let { saveAs(it.copy(mergeWith = other)) }
                }) { Text(stringResource(R.string.edit_merge)) }
            },
            dismissButton = {
                TextButton(onClick = {
                    askMerge = null
                    now?.let(saveAs)
                }) { Text(stringResource(R.string.edit_merge_keep)) }
            },
        )
    }
    val track = form.saved as? TagValues.Track
    val title = when {
        form.target.kind == TagTarget.Kind.Tracks -> {
            val n = form.target.uids.size
            pluralStringResource(R.plurals.edit_tracks_title, n, n)
        }
        form.target.kind == TagTarget.Kind.Album -> stringResource(R.string.edit_album_title)
        form.target.kind == TagTarget.Kind.Artist -> stringResource(R.string.edit_artist_title)
        track != null && (track.single || track.album != null) -> stringResource(R.string.edit_single_title)
        else -> stringResource(R.string.edit_track_title)
    }
    TagFrame(
        title,
        start = {
            TextButton(onClick = onLeave, enabled = !form.stopping) { Text(stringResource(R.string.cancel)) }
        },
        end = {
            TextButton(onClick = save, enabled = form.editable) { Text(stringResource(R.string.save)) }
        },
    ) {
        if (form.saving) LinearProgressIndicator(Modifier.fillMaxWidth())
        form.message?.let { message ->
            Text(
                message,
                color = if (form.failed) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier
                    .fillMaxWidth()
                    .widthIn(max = MaxFormWidth)
                    .padding(horizontal = 16.dp, vertical = 8.dp)
                    .semantics { liveRegion = LiveRegionMode.Assertive },
            )
        }
        Column(
            Modifier
                .weight(1f)
                .fillMaxWidth()
                .verticalScroll(rememberScrollState()),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Column(
                Modifier.widthIn(max = MaxFormWidth).fillMaxWidth().padding(16.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                when (form.target.kind) {
                    TagTarget.Kind.Album -> AlbumFields(editor, form, AlbumKeys.Own, save, onSearch)
                    TagTarget.Kind.Artist -> ArtistFields(form, save)
                    TagTarget.Kind.Track -> if (track?.album != null) {
                        // An album treated as singles and the single on it, together.
                        SectionHeading(stringResource(R.string.edit_section_singles_album))
                        AlbumFields(editor, form, AlbumKeys.Singles, save, onSearch)
                        SectionHeading(stringResource(R.string.edit_section_single))
                        TrackFields(editor, form, save)
                    } else {
                        TrackFields(editor, form, save)
                    }
                    TagTarget.Kind.Tracks -> TracksFields(editor, form, save)
                }
            }
        }
    }
}

/** A heading over a part of the form, where a single and its album are edited together. */
@Composable
private fun SectionHeading(text: String) {
    Text(
        text,
        style = MaterialTheme.typography.titleMedium,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.padding(top = 8.dp).semantics { heading() },
    )
}

/** What's said under a cover: why it can't change, or what Save will do with it. */
@Composable
private fun CoverNote(form: TagForm, shared: Boolean) {
    val note = when {
        form.saved.cover()?.canSet == false -> R.string.edit_art_no_files
        form.newArt != null -> R.string.edit_art_new
        form.resetArt -> R.string.edit_art_automatic_note
        shared -> R.string.edit_art_shared
        else -> null
    }
    note?.let {
        Text(
            stringResource(it),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.semantics { liveRegion = LiveRegionMode.Polite },
        )
    }
}

/** An album's fields, in [keys]: its own, or those of the album treated as singles that a single is on. */
@Composable
private fun AlbumFields(editor: TagEditor, form: TagForm, keys: AlbumKeys, onDone: () -> Unit, onSearch: () -> Unit) {
    // The cover and its button, and beside them the boxes they're as tall as, as on Windows.
    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        AlbumCover(editor, form)
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(12.dp)) {
            TagTextField(form, keys.title, stringResource(R.string.title))
            ChoiceField(
                editor, form, keys.artist, stringResource(R.string.edit_album_artist), albums = false,
                clears = listOf(keys.artistUid),
            ) { form[keys.artistUid] = it.uid }
        }
    }
    CoverNote(form, shared = keys == AlbumKeys.Singles)
    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        TagTextField(form, keys.year, stringResource(R.string.col_year), Modifier.weight(1f), digits = YEAR_DIGITS)
        TagTextField(
            form, keys.originalYear, stringResource(R.string.edit_original_year), Modifier.weight(1f),
            digits = YEAR_DIGITS, onDone = if (keys == AlbumKeys.Own) onDone else null,
        )
    }
    // Never typed in, only searched for.
    OutlinedTextField(
        value = form[TagField.Release].ifEmpty { stringResource(R.string.edit_mb_none) },
        onValueChange = {},
        readOnly = true,
        enabled = form.editable,
        singleLine = true,
        label = { Text(stringResource(R.string.edit_mb_release)) },
        modifier = Modifier.fillMaxWidth(),
    )
    OutlinedButton(onClick = onSearch, enabled = form.editable, modifier = Modifier.fillMaxWidth()) {
        Text(stringResource(R.string.edit_mb_search))
    }
    Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer)) {
        TagOption(
            stringResource(R.string.edit_no_scrobble), stringResource(R.string.edit_no_scrobble_text),
            form.noScrobble, form.editable,
        ) { form.noScrobble = it }
        // Never a mix while it's singles: the core keeps the mix choice for when it isn't.
        TagOption(
            stringResource(R.string.edit_mix), stringResource(R.string.edit_mix_text), form.mix,
            form.editable && !form.singles,
        ) { form.mix = it }
        TagOption(
            stringResource(R.string.edit_singles), stringResource(R.string.edit_singles_text), form.singles,
            form.editable,
        ) { form.singles = it }
    }
}

/**
 * The album's cover, or the new one, or a place for one, with Change… under it. Tapping the cover
 * does what Change… does. What's picked is a content URI, so it's read as bytes, not a path.
 */
@Composable
private fun AlbumCover(editor: TagEditor, form: TagForm) {
    val scope = rememberCoroutineScope()
    val context = LocalContext.current
    val reading = stringResource(R.string.edit_art_reading)
    val bad = stringResource(R.string.edit_art_bad)
    val picker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri == null) return@rememberLauncherForActivityResult
        form.reading = true
        form.failed = false
        form.message = reading
        scope.launch {
            val art = editor.takeCover(form.target.uid) { context.contentResolver.openInputStream(uri) }
            form.reading = false
            if (art != null) {
                form.newArt = art
                form.resetArt = false
                form.message = null
            } else {
                form.failed = true
                form.message = bad
            }
        }
    }
    val pick: () -> Unit = {
        try {
            picker.launch(CoverTypes)
        } catch (e: ActivityNotFoundException) {
            Log.e(TAG, "No picker for a cover", e)
        }
    }
    val cover = form.saved.cover()
    val enabled = form.editable && cover?.canSet == true
    val art = form.newArt ?: cover?.art
    val name = stringResource(
        when {
            form.newArt != null -> R.string.edit_art_new_name
            art != null -> R.string.edit_art_cover
            else -> R.string.edit_art_none_name
        },
    )
    val shape = RoundedCornerShape(12.dp)
    val tap = Modifier.clickable(enabled = enabled, onClickLabel = stringResource(R.string.edit_art_change), onClick = pick)
    Column(Modifier.width(CoverSize), verticalArrangement = Arrangement.spacedBy(8.dp)) {
        if (art != null) {
            AlbumArt(art, contentDescription = name, shape = shape, modifier = Modifier.size(CoverSize).clip(shape).then(tap))
        } else {
            Box(
                Modifier
                    .size(CoverSize)
                    .clip(shape)
                    .background(MaterialTheme.colorScheme.surfaceVariant)
                    .then(tap)
                    .semantics { contentDescription = name },
                contentAlignment = Alignment.Center,
            ) {
                Text(
                    stringResource(R.string.edit_art_none),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.clearAndSetSemantics {},
                )
            }
        }
        OutlinedButton(onClick = pick, enabled = enabled, modifier = Modifier.fillMaxWidth()) {
            Text(stringResource(R.string.edit_art_change), maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
        if (cover?.chosen == true) {
            OutlinedButton(
                onClick = {
                    form.newArt?.let(editor::dropCover)
                    form.newArt = null
                    form.resetArt = true
                },
                enabled = enabled && !form.resetArt,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(stringResource(R.string.edit_art_automatic), maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
        }
    }
}

@Composable
private fun ArtistFields(form: TagForm, onDone: () -> Unit) {
    TagTextField(form, TagField.Name, stringResource(R.string.name))
    TagTextField(form, TagField.SortName, stringResource(R.string.edit_sort_name), onDone = onDone)
}

/**
 * A track's fields. A single's cover goes beside its title and artist, as an album's does; on an
 * album treated as singles the cover is the album's, above. Artist, Album and Album artist offer
 * what the library has as they're typed in, and picking one binds the track to it.
 */
@Composable
private fun TrackFields(editor: TagEditor, form: TagForm, onDone: () -> Unit) {
    val track = form.saved as? TagValues.Track
    val artist: @Composable () -> Unit = {
        ChoiceField(
            editor, form, TagField.Artist, stringResource(R.string.artist), albums = false,
            cue = stringResource(R.string.edit_track_artist_cue), clears = listOf(TagField.ArtistUid),
        ) { form[TagField.ArtistUid] = it.uid }
    }
    if (track?.single == true) {
        Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
            AlbumCover(editor, form)
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(12.dp)) {
                TagTextField(form, TagField.Title, stringResource(R.string.title))
                artist()
            }
        }
        CoverNote(form, shared = false)
    } else {
        TagTextField(form, TagField.Title, stringResource(R.string.title))
        artist()
    }
    ChoiceField(
        editor, form, TagField.Album, stringResource(R.string.edit_album), albums = true,
        clears = listOf(TagField.AlbumUid),
    ) { choice ->
        form[TagField.Album] = choice.name
        form[TagField.AlbumArtist] = choice.artist.orEmpty()
        form[TagField.AlbumUid] = choice.uid
        form[TagField.AlbumArtistUid] = ""
    }
    ChoiceField(
        editor, form, TagField.AlbumArtist, stringResource(R.string.edit_album_artist), albums = false,
        clears = listOf(TagField.AlbumUid, TagField.AlbumArtistUid),
    ) { form[TagField.AlbumArtistUid] = it.uid }
    // Two to a row: three leave a phone no room for the labels.
    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        TagTextField(form, TagField.TrackNo, stringResource(R.string.edit_track_number), Modifier.weight(1f), digits = NUMBER_DIGITS)
        TagTextField(form, TagField.DiscNo, stringResource(R.string.edit_disc_number), Modifier.weight(1f), digits = NUMBER_DIGITS)
    }
    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        TagTextField(form, TagField.Year, stringResource(R.string.col_year), Modifier.weight(1f), digits = YEAR_DIGITS)
        TagTextField(form, TagField.Genre, stringResource(R.string.edit_genre), Modifier.weight(1f), onDone = onDone)
    }
    if ((form.saved as? TagValues.Track)?.canSetMix == true) {
        Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer)) {
            TagOption(stringResource(R.string.edit_mix), stringResource(R.string.edit_mix_track_text), form.mix, form.editable) {
                form.mix = it
            }
        }
    }
}

/**
 * Several tracks' fields: those they share, the others empty, saying each keeps its own unless
 * something is typed. Title and track number are each track's alone, so not here. Picking or
 * naming an album puts them all on it.
 */
@Composable
private fun TracksFields(editor: TagEditor, form: TagForm, onDone: () -> Unit) {
    val keep = stringResource(R.string.edit_mixed)
    fun cue(bit: Int, otherwise: String? = null) = if (form.mixed(bit)) keep else otherwise
    ChoiceField(
        editor, form, TagField.Artist, stringResource(R.string.artist), albums = false,
        cue = cue(TagBits.ARTIST, stringResource(R.string.edit_track_artist_cue)), clears = listOf(TagField.ArtistUid),
    ) { form[TagField.ArtistUid] = it.uid }
    ChoiceField(
        editor, form, TagField.Album, stringResource(R.string.edit_album), albums = true,
        cue = cue(TagBits.ALBUM), clears = listOf(TagField.AlbumUid),
    ) { choice ->
        form[TagField.Album] = choice.name
        form[TagField.AlbumArtist] = choice.artist.orEmpty()
        form[TagField.AlbumUid] = choice.uid
        form[TagField.AlbumArtistUid] = ""
    }
    ChoiceField(
        editor, form, TagField.AlbumArtist, stringResource(R.string.edit_album_artist), albums = false,
        cue = cue(TagBits.ALBUM), clears = listOf(TagField.AlbumUid, TagField.AlbumArtistUid),
    ) { form[TagField.AlbumArtistUid] = it.uid }
    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        TagTextField(
            form, TagField.DiscNo, stringResource(R.string.edit_disc_number), Modifier.weight(1f), digits = NUMBER_DIGITS,
            cue = cue(TagBits.DISC),
        )
        TagTextField(
            form, TagField.Year, stringResource(R.string.col_year), Modifier.weight(1f), digits = YEAR_DIGITS,
            cue = cue(TagBits.YEAR),
        )
    }
    TagTextField(form, TagField.Genre, stringResource(R.string.edit_genre), cue = cue(TagBits.GENRE), onDone = onDone)
}

/**
 * A text box of [form]'s that offers, as it's typed in, the library's albums ([albums]) or artists
 * whose names hold what's typed, in a list under it that leaves the keyboard where it is. Typing
 * empties the [clears] fields, the uids of what was picked before; picking one fills the box with
 * its name and calls [onPick]. A name the library doesn't have is said to be new: Save makes it.
 */
@Composable
private fun ChoiceField(
    editor: TagEditor,
    form: TagForm,
    field: TagField,
    label: String,
    albums: Boolean,
    cue: String? = null,
    clears: List<TagField> = emptyList(),
    onPick: (EditChoice) -> Unit,
) {
    var focused by remember { mutableStateOf(false) }
    var typed by remember { mutableStateOf(false) } // since it was last picked from or focused
    var open by remember { mutableStateOf(false) }
    var found by remember { mutableStateOf<List<TagChoice>>(emptyList()) }
    var width by remember { mutableIntStateOf(0) }
    val text = form[field]
    LaunchedEffect(text, typed) {
        if (!typed || text.isBlank()) {
            found = emptyList()
            open = false
            return@LaunchedEffect
        }
        delay(CHOICE_DELAY_MS) // what's typed fast is looked up once
        found = editor.choices(albums, text)
        open = focused
    }
    Box {
        OutlinedTextField(
            value = text,
            onValueChange = { value ->
                form[field] = value
                clears.forEach { form[it] = "" }
                typed = true
            },
            enabled = form.editable,
            singleLine = true,
            label = { Text(label, maxLines = 1, overflow = TextOverflow.Ellipsis) },
            supportingText = if (cue != null && text.isEmpty()) ({ Text(cue) }) else null,
            keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.Words, imeAction = ImeAction.Next),
            modifier = Modifier
                .fillMaxWidth()
                .onGloballyPositioned { width = it.size.width }
                .onFocusChanged {
                    focused = it.isFocused
                    if (!it.isFocused) {
                        open = false
                        typed = false
                    }
                },
        )
        val listName = stringResource(R.string.edit_choices)
        val isNew = text.isNotBlank() && found.none { it.choice.name.equals(text.trim(), ignoreCase = true) }
        DropdownMenu(
            expanded = open && focused && (found.isNotEmpty() || isNew),
            onDismissRequest = { open = false },
            // Not focusable, so the keyboard stays up and typing goes on in the box.
            properties = PopupProperties(focusable = false),
            modifier = Modifier
                .width(with(LocalDensity.current) { width.toDp() })
                .semantics { contentDescription = listName },
        ) {
            val separator = stringResource(R.string.separator_dot)
            found.forEach { item ->
                val c = item.choice
                val details = if (albums) {
                    listOfNotNull(
                        c.artist?.takeIf(String::isNotEmpty),
                        c.year.takeIf { it != 0 }?.toString(),
                        if (c.isSingle) stringResource(R.string.edit_choice_single)
                        else pluralStringResource(R.plurals.tracks, c.trackCount, c.trackCount),
                    )
                } else {
                    listOf(pluralStringResource(R.plurals.tracks, c.trackCount, c.trackCount))
                }.joinToString(separator)
                DropdownMenuItem(
                    text = {
                        Column {
                            Text(c.name, maxLines = 1, overflow = TextOverflow.Ellipsis)
                            Text(
                                details,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    },
                    leadingIcon = if (albums) ({ ChoiceArt(item) }) else null,
                    onClick = {
                        form[field] = c.name
                        onPick(c)
                        typed = false
                        open = false
                    },
                )
            }
            if (isNew) {
                DropdownMenuItem(
                    text = {
                        Text(
                            stringResource(if (albums) R.string.edit_choice_new_album else R.string.edit_choice_new_artist, text.trim()),
                            fontStyle = FontStyle.Italic,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    },
                    onClick = { open = false },
                )
            }
        }
    }
}

/** An album's cover in the list of choices, so albums of one name are told apart; a blank square for one with none. */
@Composable
private fun ChoiceArt(item: TagChoice) {
    val shape = RoundedCornerShape(4.dp)
    val art = item.art
    if (art != null) {
        AlbumArt(art, contentDescription = null, shape = shape, modifier = Modifier.size(ChoiceArtSize).clip(shape))
    } else {
        Box(Modifier.size(ChoiceArtSize).clip(shape).background(MaterialTheme.colorScheme.surfaceVariant))
    }
}

/**
 * A text box of [form]'s. [digits]: a number of at most that many digits. [cue] says under an
 * empty box what that means. With [onDone], it's the form's last: the keyboard's action saves,
 * as Enter does on Windows; the others go on to the next box.
 */
@Composable
private fun TagTextField(
    form: TagForm,
    field: TagField,
    label: String,
    modifier: Modifier = Modifier.fillMaxWidth(),
    digits: Int = 0,
    cue: String? = null,
    onDone: (() -> Unit)? = null,
) {
    OutlinedTextField(
        value = form[field],
        onValueChange = { value -> form[field] = if (digits > 0) value.filter { it in '0'..'9' }.take(digits) else value },
        enabled = form.editable,
        singleLine = true,
        label = { Text(label, maxLines = 1, overflow = TextOverflow.Ellipsis) },
        supportingText = if (cue != null && form[field].isEmpty()) ({ Text(cue) }) else null,
        keyboardOptions = KeyboardOptions(
            capitalization = if (digits > 0) KeyboardCapitalization.None else KeyboardCapitalization.Sentences,
            keyboardType = if (digits > 0) KeyboardType.Number else KeyboardType.Text,
            imeAction = if (onDone != null) ImeAction.Done else ImeAction.Next,
        ),
        keyboardActions = KeyboardActions(onDone = { onDone?.invoke() }),
        modifier = modifier,
    )
}

/** A check with its name and what it does: the whole row toggles it. */
@Composable
private fun TagOption(name: String, note: String, checked: Boolean, enabled: Boolean, onChange: (Boolean) -> Unit) {
    Row(
        Modifier
            .fillMaxWidth()
            .toggleable(checked, enabled = enabled, role = Role.Checkbox, onValueChange = onChange)
            .padding(12.dp),
    ) {
        Checkbox(checked, onCheckedChange = null, enabled = enabled)
        Spacer(Modifier.width(12.dp))
        Column {
            Text(name, style = MaterialTheme.typography.bodyLarge)
            Text(note, style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
}

/**
 * Search MusicBrainz…: artist and title boxes, filled in from the form, and the releases found,
 * best fit first and the first picked. It searches as it opens, as that's what was asked for, if
 * there's a title to search for. [onUse] gets what the album's tags would be on the release picked.
 * Closing it leaves a search running by itself; there's no stopping a network call.
 */
@Composable
private fun ReleaseSearchPage(
    editor: TagEditor,
    albumUid: String,
    formArtist: String,
    formTitle: String,
    onBack: () -> Unit,
    onUse: (AlbumTags) -> Unit,
) {
    var artist by rememberSaveable { mutableStateOf(formArtist) }
    var title by rememberSaveable { mutableStateOf(formTitle) }
    var releases by remember { mutableStateOf<List<ReleaseInfo>>(emptyList()) }
    var picked by remember { mutableIntStateOf(-1) }
    var busy by remember { mutableStateOf(false) }
    var message by remember { mutableStateOf<String?>(null) }
    var failed by remember { mutableStateOf(false) }
    val scope = rememberCoroutineScope()
    val resources = LocalResources.current
    val focus = LocalFocusManager.current
    val unreachable = stringResource(R.string.import_error_unreachable)
    val search: () -> Unit = search@{
        if (busy || title.isEmpty()) return@search
        focus.clearFocus()
        busy = true
        failed = false
        releases = emptyList()
        picked = -1
        message = resources.getString(R.string.import_searching)
        scope.launch {
            when (val found = editor.searchReleases(albumUid, artist, title)) {
                is TagResult.Ok -> {
                    releases = found.value
                    picked = if (found.value.isEmpty()) -1 else 0
                    message = if (found.value.isEmpty()) resources.getString(R.string.edit_search_nothing) else null
                }
                is TagResult.Failed -> {
                    failed = true
                    message = if (found.status == CoreEdit.ERR_NET) unreachable
                    else resources.getString(R.string.edit_search_failed, CoreEdit.statusText(found.status))
                }
            }
            busy = false
        }
    }
    val use: () -> Unit = use@{
        val release = releases.getOrNull(picked) ?: return@use
        if (busy) return@use
        busy = true
        failed = false
        message = resources.getString(R.string.edit_search_loading)
        scope.launch {
            when (val tags = editor.releaseTags(albumUid, release.mbAlbumId)) {
                is TagResult.Ok -> onUse(tags.value)
                is TagResult.Failed -> {
                    failed = true
                    message = if (tags.status == CoreEdit.ERR_NET) unreachable
                    else resources.getString(R.string.edit_search_load_failed, CoreEdit.statusText(tags.status))
                }
            }
            busy = false
        }
    }
    LaunchedEffect(Unit) { search() }
    TagFrame(
        stringResource(R.string.edit_search_title),
        start = {
            IconButton(onClick = onBack) { Icon(Icons.ArrowBack, contentDescription = stringResource(R.string.back)) }
        },
        end = {
            TextButton(onClick = search, enabled = !busy && title.isNotEmpty()) { Text(stringResource(R.string.search)) }
        },
    ) {
        Column(
            Modifier.widthIn(max = MaxFormWidth).fillMaxWidth().padding(horizontal = 16.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            OutlinedTextField(
                value = artist,
                onValueChange = { artist = it },
                enabled = !busy,
                singleLine = true,
                label = { Text(stringResource(R.string.artist)) },
                keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.Sentences, imeAction = ImeAction.Next),
                modifier = Modifier.fillMaxWidth(),
            )
            OutlinedTextField(
                value = title,
                onValueChange = { title = it },
                enabled = !busy,
                singleLine = true,
                label = { Text(stringResource(R.string.title)) },
                keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.Sentences, imeAction = ImeAction.Search),
                keyboardActions = KeyboardActions(onSearch = { search() }),
                modifier = Modifier.fillMaxWidth(),
            )
        }
        message?.let {
            Row(
                Modifier.widthIn(max = MaxFormWidth).fillMaxWidth().padding(horizontal = 16.dp, vertical = 12.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (busy) {
                    CircularProgressIndicator(Modifier.size(16.dp), strokeWidth = 2.dp)
                    Spacer(Modifier.width(8.dp))
                }
                Text(
                    it,
                    color = if (failed) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.semantics { liveRegion = LiveRegionMode.Assertive },
                )
            }
        }
        LazyColumn(Modifier.weight(1f).widthIn(max = MaxFormWidth).fillMaxWidth().padding(top = 8.dp)) {
            itemsIndexed(releases, key = { i, release -> "$i:${release.mbAlbumId}" }) { i, release ->
                ReleaseRow(release, selected = i == picked, enabled = !busy) { picked = i }
            }
        }
        Button(
            onClick = use,
            enabled = !busy && picked >= 0,
            modifier = Modifier.widthIn(max = MaxFormWidth).fillMaxWidth().padding(16.dp),
        ) {
            Text(stringResource(R.string.edit_search_use))
        }
    }
}

/** A release found: its title, artist, what else is known of it, and how well it fits. */
@Composable
private fun ReleaseRow(release: ReleaseInfo, selected: Boolean, enabled: Boolean, onSelect: () -> Unit) {
    val tracks = if (release.trackCount > 0) pluralStringResource(R.plurals.tracks, release.trackCount, release.trackCount) else null
    val details = listOfNotNull(
        release.year.takeIf { it != 0 }?.toString(),
        release.country,
        release.label,
        release.format,
        tracks,
    ).joinToString(stringResource(R.string.separator_dot))
    ListItem(
        headlineContent = { Text(release.title, maxLines = 2, overflow = TextOverflow.Ellipsis) },
        supportingContent = {
            Column {
                Text(release.artist, maxLines = 1, overflow = TextOverflow.Ellipsis)
                if (details.isNotEmpty()) Text(details, maxLines = 2, overflow = TextOverflow.Ellipsis)
            }
        },
        leadingContent = { RadioButton(selected, onClick = null, enabled = enabled) },
        trailingContent = { Text(stringResource(R.string.edit_fit_percent, (release.score * 100).roundToInt())) },
        colors = ListItemDefaults.colors(containerColor = MaterialTheme.colorScheme.surface),
        modifier = Modifier.selectable(selected, enabled = enabled, role = Role.RadioButton, onClick = onSelect),
    )
}

/** The form's width at most, on a tablet or in landscape. */
private val MaxFormWidth = 640.dp

/** An album's cover in the form: two boxes high, less the button under it. */
private val CoverSize = 112.dp

/** An album's cover beside its name in the list under the Album box. */
private val ChoiceArtSize = 40.dp

/** How long typing pauses before what's typed is looked up. */
private const val CHOICE_DELAY_MS = 150L
