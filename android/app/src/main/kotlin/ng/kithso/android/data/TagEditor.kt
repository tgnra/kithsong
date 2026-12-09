package ng.kithso.android.data

import android.util.Log
import androidx.compose.runtime.Immutable
import ng.kithso.core.AlbumFlags
import ng.kithso.core.AlbumTags
import ng.kithso.core.ArtistTags
import ng.kithso.core.CoreEdit
import ng.kithso.core.CoreLibrary
import ng.kithso.core.EditChoice
import ng.kithso.core.EditWatch
import ng.kithso.core.NativeCore
import ng.kithso.core.KithCoreException
import ng.kithso.core.ReleaseInfo
import ng.kithso.core.TrackFields
import ng.kithso.core.TrackTags
import ng.kithso.core.albumArt
import ng.kithso.core.albumChoices
import ng.kithso.core.artistChoices
import ng.kithso.core.albumFlags
import ng.kithso.core.albumTags
import ng.kithso.core.artistSameName
import ng.kithso.core.artistTags
import ng.kithso.core.mergeArtists
import ng.kithso.core.releaseTags
import ng.kithso.core.resetAlbumArt
import ng.kithso.core.searchReleases
import ng.kithso.core.setAlbumArt
import ng.kithso.core.setAlbumFlags
import ng.kithso.core.setAlbumTags
import ng.kithso.core.setArtistTags
import ng.kithso.core.setTrackArt
import ng.kithso.core.setTrackMix
import ng.kithso.core.setTrackTags
import ng.kithso.core.setTracksTags
import ng.kithso.core.trackArt
import ng.kithso.core.trackMix
import ng.kithso.core.trackTags
import ng.kithso.core.tracksTags
import ng.kithso.core.watchingEdits
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.withContext
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream

/**
 * What the tag editor opens on: an album, artist or track, or several tracks ([Kind.Tracks]),
 * whose uids [uid] holds joined by commas, as [TagTarget.tracks] makes it.
 */
@Immutable
data class TagTarget(val kind: Kind, val uid: String) {
    enum class Kind { Album, Artist, Track, Tracks }

    /** The tracks of a [Kind.Tracks] target; the one uid of any other. */
    val uids: List<String> get() = if (kind == Kind.Tracks) uid.split(',') else listOf(uid)

    companion object {
        /** The editor for [uids]: one track's own, or several tracks at once. */
        fun tracks(uids: List<String>): TagTarget =
            if (uids.size == 1) TagTarget(Kind.Track, uids[0]) else TagTarget(Kind.Tracks, uids.joinToString(","))
    }
}

/** What the tag editor edits, as the core has it: an album's flags and cover go with its tags, and a single's mix with its. */
@Immutable
sealed interface TagValues {
    /**
     * [art] is the cover it has, null for none, and [canSetArt] whether it can have another: not
     * with no file here for one to go beside. [newArt] is one chosen for Save to keep, and
     * [resetArt] has Save go back to the automatic cover instead of the one chosen before.
     */
    data class Album(
        val tags: AlbumTags,
        val flags: AlbumFlags,
        val art: ArtRef? = null,
        val canSetArt: Boolean = true,
        val newArt: ArtRef? = null,
        val resetArt: Boolean = false,
    ) : TagValues

    /** [mergeWith]: save by making this artist and that one one, rather than by [tags]. */
    data class Artist(val tags: ArtistTags, val mergeWith: String? = null) : TagValues

    /**
     * [canSetMix]: it's a single, whose flag is its own. On a longer album [mix] means nothing here.
     *
     * A single ([single]: alone on its album or on none, and no mix) is edited with its release, so
     * it has a cover: [art], [canSetArt], [newArt] and [resetArt] as an album's, the cover being
     * its album's (or one for an album it's given, if it has none), and [artChosen] whether it's
     * one the user chose. A track on an album treated as singles has that album edited with it
     * instead, in [album], whose cover all its singles share: art isn't the track's own there.
     */
    data class Track(
        val tags: TrackTags,
        val canSetMix: Boolean = false,
        val mix: Boolean = false,
        val single: Boolean = false,
        val art: ArtRef? = null,
        val canSetArt: Boolean = false,
        val artChosen: Boolean = false,
        val newArt: ArtRef? = null,
        val resetArt: Boolean = false,
        val album: Album? = null,
    ) : TagValues

    /**
     * Several tracks in one form: [tags] what they all have, with the fields in [mixed]
     * ([TrackFields] bits), where they differ, left empty ("keep each track's"). Title and track
     * number aren't edited so. [count] is how many there are.
     */
    data class Tracks(val tags: TrackTags, val mixed: Int, val count: Int) : TagValues
}

/**
 * The [TrackFields] a save of several tracks sets, from [was] to [now]: those changed, an empty
 * one where they differ meaning keep each track's (so it isn't one, unless something was typed).
 * Album and Album artist go together as the album, and only for an album named or picked: an
 * album artist typed alone, with no album where they differ, leaves each on its own.
 */
internal fun tracksFields(was: TagValues.Tracks, now: TagValues.Tracks): Int {
    val a = was.tags
    val b = now.tags
    var fields = 0
    if (b.artist != a.artist || b.artistUid != a.artistUid) fields = fields or TrackFields.ARTIST
    if (b.discNo != a.discNo) fields = fields or TrackFields.DISC
    if (b.year != a.year) fields = fields or TrackFields.YEAR
    if (b.genre != a.genre) fields = fields or TrackFields.GENRE
    val albumNamed = b.album.isNotEmpty() || b.albumUid.isNotEmpty() || was.mixed and TrackFields.ALBUM == 0
    if (albumNamed && (b.album != a.album || b.albumArtist != a.albumArtist || b.albumUid != a.albumUid ||
            b.albumArtistUid != a.albumArtistUid)) {
        fields = fields or TrackFields.ALBUM
    }
    return fields
}

/** [tags] with the fields of [mixed] emptied, as a form of several tracks starts them. */
internal fun blankMixed(tags: TrackTags, mixed: Int): TrackTags {
    fun has(bit: Int) = mixed and bit != 0
    return tags.copy(
        title = "",
        trackNo = 0,
        artist = if (has(TrackFields.ARTIST)) "" else tags.artist,
        artistUid = if (has(TrackFields.ARTIST)) "" else tags.artistUid,
        discNo = if (has(TrackFields.DISC)) 0 else tags.discNo,
        year = if (has(TrackFields.YEAR)) 0 else tags.year,
        genre = if (has(TrackFields.GENRE)) "" else tags.genre,
        album = if (has(TrackFields.ALBUM)) "" else tags.album,
        albumArtist = if (has(TrackFields.ALBUM)) "" else tags.albumArtist,
        albumUid = if (has(TrackFields.ALBUM)) "" else tags.albumUid,
        albumArtistUid = if (has(TrackFields.ALBUM)) "" else tags.albumArtistUid,
        albumTracks = 0,
    )
}

/** An album or artist for a box that picks one as the user types, with an album's [art], if it has a cover here. */
@Immutable
data class TagChoice(val choice: EditChoice, val art: ArtRef? = null)

/** A [value], or the core's [Failed.status], for [ng.kithso.core.CoreEdit] to tell apart and put in words. */
sealed interface TagResult<out T> {
    data class Ok<T>(val value: T) : TagResult<T>
    data class Failed(val status: Int) : TagResult<Nothing>
}

/**
 * How a save went: [saved] is what the library has now, and [status] the failure, 0 if there was
 * none.
 */
@Immutable
data class TagSave(val saved: TagValues, val status: Int)

/** All of [stream], or null if that's more than [limit] bytes. */
internal fun readAtMost(stream: InputStream, limit: Int): ByteArray? {
    val out = ByteArrayOutputStream()
    val buffer = ByteArray(64 * 1024)
    while (true) {
        val n = stream.read(buffer)
        if (n < 0) return out.toByteArray()
        if (out.size() + n > limit) return null
        out.write(buffer, 0, n)
    }
}

/**
 * Editing tags, an album's flags and cover and a single's mix, and matching an album to another
 * MusicBrainz release, for a [LibrarySource] that can ([CoreTagEditor]; the made-up library
 * can't, and the UI then offers no Edit). What an edit does to rows and files is all the
 * core's (kithcore/edit.h).
 */
interface TagEditor {
    suspend fun read(target: TagTarget): TagResult<TagValues>

    /**
     * Saves what changed from [was] to [now]: the tags, then an album's flags or a single's mix,
     * then an album's new cover, last as the tags can move its folder. A failure can leave some
     * saved and not the rest, which [TagSave.saved] says, for a second try to leave them out.
     * It's seen through, and the library read again, even if the caller goes; [watch] follows
     * it, and can stop it while it copies files.
     */
    suspend fun save(target: TagTarget, was: TagValues, now: TagValues, watch: EditWatch): TagSave

    /**
     * What [open] gives, if it makes a cover, set aside for album [albumUid] to keep on Save and
     * to show as [TagValues.Album.newArt] until then; null if it doesn't, or can't be read. It
     * replaces any set aside before. [open] may throw as a content resolver does.
     */
    suspend fun takeCover(albumUid: String, open: () -> InputStream?): ArtRef?

    /** Forgets a cover [takeCover] set aside, the form having finished with it. */
    fun dropCover(art: ArtRef)

    /** Another artist called [name], for the form to offer to merge artist [uid] with; null for none. */
    suspend fun artistSameName(uid: String, name: String): String?

    /** The releases for [artist] and [title], best fit for album [albumUid]'s tracks first. */
    suspend fun searchReleases(albumUid: String, artist: String, title: String): TagResult<List<ReleaseInfo>>

    /** What album [albumUid]'s tags would be on release [mbAlbumId]; nothing changes until a save. */
    suspend fun releaseTags(albumUid: String, mbAlbumId: String): TagResult<AlbumTags>

    /** The library's albums ([albums]) or artists whose names hold [query], best first; empty if it can't say. */
    suspend fun choices(albums: Boolean, query: String): List<TagChoice>

    /** [queue] as the library has its tracks now: an edit can move their files and retitle them. */
    suspend fun freshTracks(queue: List<Track>): List<Track>
}

/**
 * [TagEditor] on the core. A save can take as long as copying the files it touches, and a search
 * about 6 s, so each has a thread and library connection of its own, and the library's own
 * thread stays free for the app; a search left running when its page closes (there's no
 * stopping a network call) holds up nothing but the next search. [changed] reads the library
 * again and passes the change on to sync; [fresh] is [freshTracks].
 *
 * A cover chosen and not saved yet is a file in [coverDir], not bytes in the form: it can be 16 MB,
 * which a rotation couldn't keep, and a picked URI's permission needn't outlast the activity. In
 * the cache, so one left behind by a process that died can do no harm; the next replaces it.
 */
class CoreTagEditor(
    private val dir: File,
    private val coverDir: File,
    private val scope: CoroutineScope,
    private val changed: suspend () -> Unit,
    private val fresh: suspend (List<Track>) -> List<Track>,
) : TagEditor {
    private val saving = Dispatchers.IO.limitedParallelism(1)
    private var saveLib: CoreLibrary? = null // only touched on [saving]
    private val searching = Dispatchers.IO.limitedParallelism(1)
    private var searchLib: CoreLibrary? = null // only touched on [searching]
    private val choosing = Dispatchers.IO.limitedParallelism(1)
    private var chooseLib: CoreLibrary? = null // only touched on [choosing]

    override suspend fun read(target: TagTarget): TagResult<TagValues> = withContext(saving) {
        attempt("read $target") {
            val lib = saveLib ?: CoreLibrary(dir.path).also { saveLib = it }
            when (target.kind) {
                TagTarget.Kind.Album -> readAlbum(lib, target.uid)
                TagTarget.Kind.Artist -> TagValues.Artist(lib.artistTags(target.uid))
                TagTarget.Kind.Track -> readTrack(lib, target.uid)
                TagTarget.Kind.Tracks -> {
                    val (tags, mixed) = lib.tracksTags(target.uids)
                    TagValues.Tracks(blankMixed(tags, mixed), mixed, target.uids.size)
                }
            }
        }
    }

    /** A track, with its release if it's a single, or its album if that's treated as singles. */
    private fun readTrack(lib: CoreLibrary, uid: String): TagValues.Track {
        val tags = lib.trackTags(uid)
        val mix = lib.trackMix(uid)
        val flags = tags.albumUid.takeIf(String::isNotEmpty)?.let(lib::albumFlags)
        val track = TagValues.Track(tags, mix.canSet, mix.mix)
        if (flags?.singles == true && tags.albumTracks > 1) return track.copy(album = readAlbum(lib, tags.albumUid))
        if (tags.albumTracks > 1 || mix.mix) return track
        return try {
            val art = lib.trackArt(uid)?.let { ArtRef(tags.albumUid.ifEmpty { uid }, tags.album, it, File(it).lastModified()) }
            track.copy(single = true, art = art, canSetArt = true, artChosen = flags?.artChosen == true)
        } catch (e: KithCoreException) {
            // No file here: no folder for a cover.
            if (e.status != CoreEdit.ERR_NOT_FOUND) throw e
            track.copy(single = true)
        }
    }

    private fun readAlbum(lib: CoreLibrary, uid: String): TagValues.Album {
        val tags = lib.albumTags(uid)
        val flags = lib.albumFlags(uid)
        return try {
            val art = lib.albumArt(uid)?.let { ArtRef(uid, tags.title, it, File(it).lastModified()) }
            TagValues.Album(tags, flags, art)
        } catch (e: KithCoreException) {
            // The album's there, so it's that it has no file here: no folder for a cover.
            if (e.status != CoreEdit.ERR_NOT_FOUND) throw e
            TagValues.Album(tags, flags, canSetArt = false)
        }
    }

    // In [scope], so it's seen through and the library read again even if the screen goes away.
    override suspend fun save(target: TagTarget, was: TagValues, now: TagValues, watch: EditWatch): TagSave = scope.async(saving) {
        var saved = was
        var status = 0
        try {
            val lib = saveLib ?: CoreLibrary(dir.path).also { saveLib = it }
            lib.watchingEdits(watch) {
                when {
                    was is TagValues.Album && now is TagValues.Album -> saveAlbum(lib, target.uid, was, now) { saved = it }
                    was is TagValues.Artist && now is TagValues.Artist -> {
                        if (now.mergeWith != null) lib.mergeArtists(target.uid, now.mergeWith)
                        else lib.setArtistTags(target.uid, now.tags)
                        saved = now
                    }
                    was is TagValues.Tracks && now is TagValues.Tracks -> {
                        val fields = tracksFields(was, now)
                        if (fields != 0) lib.setTracksTags(target.uids, now.tags, fields)
                        saved = now
                    }
                    was is TagValues.Track && now is TagValues.Track -> {
                        // An album treated as singles first, as the album editor saves it: its tags,
                        // flags and cover, then the single's own tags.
                        val album = now.album
                        if (album != null && was.album != null) {
                            saveAlbum(lib, was.tags.albumUid, was.album, album) { saved = (saved as TagValues.Track).copy(album = it) }
                        }
                        if (now.tags != was.tags) {
                            lib.setTrackTags(target.uid, now.tags)
                            saved = (saved as TagValues.Track).copy(tags = now.tags)
                        }
                        if (now.mix != was.mix) {
                            lib.setTrackMix(target.uid, now.mix)
                            saved = (saved as TagValues.Track).copy(mix = now.mix)
                        }
                        // A single's cover last, on the album the tags left it on.
                        val art = now.newArt?.file
                        if (art != null && now.newArt != was.newArt) {
                            lib.setTrackArt(target.uid, File(art).readBytes())
                            saved = now
                        } else if (now.resetArt && !was.resetArt) {
                            val onAlbum = lib.trackTags(target.uid).albumUid
                            if (onAlbum.isNotEmpty()) lib.resetAlbumArt(onAlbum)
                            saved = now
                        }
                    }
                }
            }
        } catch (e: KithCoreException) {
            Log.e(TAG, "Couldn't save $target", e)
            status = e.status
        } catch (e: IOException) {
            // The cover set aside has gone from the cache.
            Log.e(TAG, "Couldn't read the cover for $target", e)
            status = CoreEdit.ERR_IO
        }
        if (saved != was) changed()
        TagSave(saved, status)
    }.await()

    /**
     * Album [uid]'s tags, flags and cover, each if it changed from [was] to [now], last as the tags
     * can move its folder; [progress] is told what's saved after each, as a failure can come next.
     */
    private fun saveAlbum(
        lib: CoreLibrary,
        uid: String,
        was: TagValues.Album,
        now: TagValues.Album,
        progress: (TagValues.Album) -> Unit,
    ): TagValues.Album {
        var saved = was
        if (now.tags != was.tags) {
            lib.setAlbumTags(uid, now.tags)
            saved = saved.copy(tags = now.tags)
            progress(saved)
        }
        if (now.flags != was.flags) {
            lib.setAlbumFlags(uid, now.flags)
            saved = saved.copy(flags = now.flags)
            progress(saved)
        }
        val art = now.newArt?.file
        if (art != null && now.newArt != was.newArt) {
            lib.setAlbumArt(uid, File(art).readBytes())
            saved = now
            progress(saved)
        } else if (now.resetArt && !was.resetArt) {
            lib.resetAlbumArt(uid)
            saved = now
            progress(saved)
        }
        return saved
    }

    override suspend fun choices(albums: Boolean, query: String): List<TagChoice> = withContext(choosing) {
        try {
            val lib = chooseLib ?: CoreLibrary(dir.path).also { chooseLib = it }
            val found = if (albums) lib.albumChoices(query, CHOICES) else lib.artistChoices(query, CHOICES)
            found.map { c ->
                val art = c.coverDir?.let(NativeCore::coverFile)?.let(::File)?.let { ArtRef(c.uid, c.name, it.path, it.lastModified()) }
                TagChoice(c, art)
            }
        } catch (e: KithCoreException) {
            Log.e(TAG, "Couldn't look for what's called $query", e)
            emptyList()
        }
    }

    override suspend fun takeCover(albumUid: String, open: () -> InputStream?): ArtRef? = withContext(Dispatchers.IO) {
        try {
            val image = open()?.use { readAtMost(it, CoreEdit.ALBUM_ART_MAX_BYTES) } ?: return@withContext null
            CoreEdit.checkAlbumArt(image)
            coverDir.mkdirs()
            val file = File.createTempFile("cover", null, coverDir)
            file.writeBytes(image)
            coverDir.listFiles()?.filter { it != file }?.forEach(File::delete)
            ArtRef(albumUid, "", file.path, file.lastModified())
        } catch (e: KithCoreException) {
            Log.i(TAG, "That can't be a cover: ${e.status}")
            null
        } catch (e: IOException) {
            Log.e(TAG, "Couldn't read a cover", e)
            null
        } catch (e: SecurityException) {
            Log.e(TAG, "Couldn't read a cover", e)
            null
        }
    }

    override fun dropCover(art: ArtRef) {
        art.file?.let { File(it).delete() }
    }

    override suspend fun artistSameName(uid: String, name: String): String? = withContext(saving) {
        val lib = saveLib ?: CoreLibrary(dir.path).also { saveLib = it }
        try {
            lib.artistSameName(uid, name)
        } catch (e: KithCoreException) {
            Log.e(TAG, "Couldn't look for another artist called that", e)
            null
        }
    }

    override suspend fun searchReleases(albumUid: String, artist: String, title: String): TagResult<List<ReleaseInfo>> =
        withContext(searching) {
            attempt("search for $artist, $title") { searchConnection().searchReleases(albumUid, artist, title) }
        }

    override suspend fun releaseTags(albumUid: String, mbAlbumId: String): TagResult<AlbumTags> = withContext(searching) {
        attempt("get release $mbAlbumId") { searchConnection().releaseTags(albumUid, mbAlbumId) }
    }

    override suspend fun freshTracks(queue: List<Track>): List<Track> = fresh(queue)

    private fun searchConnection() = searchLib ?: CoreLibrary(dir.path).also { searchLib = it }

    private inline fun <T> attempt(what: String, action: () -> T): TagResult<T> = try {
        TagResult.Ok(action())
    } catch (e: KithCoreException) {
        Log.e(TAG, "Couldn't $what", e)
        TagResult.Failed(e.status)
    }

    private companion object {
        const val TAG = "kithsong"
        const val CHOICES = 8 // offered under a box at once
    }
}
