package ng.kithso.core

/**
 * An import session (mc_import): scans [paths] on a core-owned thread, matches what it finds
 * against MusicBrainz and copies it into [library], which must stay open until this is
 * closed. A path that is a .zip file is extracted first, into a folder of its own under
 * [Options.stagingDir] that the session deletes when it's closed. [listener] is called on the
 * import thread with an [Event] and its argument (see mc_import_event), possibly before the
 * constructor has returned, so it should hand events to another thread rather than call back
 * into this. Everything else may be called from any thread.
 */
class CoreImport(
    library: CoreLibrary,
    paths: List<String>,
    options: Options,
    private val listener: (Event, Int) -> Unit,
) : AutoCloseable {
    /** mc_import_options. */
    data class Options(
        /** Download front covers for albums that have none. */
        val fetchArt: Boolean = true,
        /** No MusicBrainz lookups: every item is imported with the tags it has. */
        val skipTagging: Boolean = false,
        /** Where zips are extracted; null for the system's temporary folder. */
        val stagingDir: String? = null,
    )

    /**
     * In mc_import_event's order. [Offline]'s argument is 1 while MusicBrainz can't be reached;
     * [Slow]'s is a [Slow] ordinal, why matching is taking longer than usual; [ItemAdded]'s the index
     * of the new item, always the last, that [split] made.
     */
    enum class Event { Scanning, Scanned, ItemChanged, Idle, Offline, Slow, ItemAdded }

    /** Why matching is taking longer than usual, in mc_import_slow's order. */
    enum class Slow { None, Responses, Busy, Failing }

    enum class State {
        Pending, Matching, Review, Writing, Done, Skipped, Failed;

        val isFinished: Boolean get() = this == Done || this == Skipped || this == Failed
        val isBusy: Boolean get() = this == Pending || this == Matching || this == Writing
    }

    enum class Kind { Album, Single }

    /** mc_import_outcome: what writing an item did, beyond its state. */
    enum class Outcome { None, Replaced, Added, Duplicate, Moved, Removed }

    /** A snapshot of an item (mc_import_item, without its files). */
    data class ItemInfo(
        val kind: Kind,
        val state: State,
        val fileCount: Int,
        val artist: String,
        val album: String,
        val folder: String,
        /** Why it failed or needs review, in the core's language, or null. */
        val error: String?,
        /** Its candidates include an extended search's. */
        val searchedWider: Boolean,
        val outcome: Outcome,
        /** The match it was written with; -1 for its existing tags, or not yet decided. */
        val chosen: Int,
        val matchCount: Int,
        /** Files removed from the import ([removedFiles]); not counted in [fileCount]. */
        val removedCount: Int = 0,
    )

    /** One of an item's candidates on MusicBrainz (mc_import_match). Empty strings when unknown. */
    data class Match(
        val album: String,
        val albumArtist: String,
        /** The MusicBrainz release's title, e.g. a single's own. */
        val release: String,
        val year: Int,
        /** 0 to 1. */
        val confidence: Double,
        val trackCount: Int,
        val format: String,
        val country: String,
        val label: String,
        /** A recording found on its own, filed as its track on [album]; [track] is its title. */
        val isSingle: Boolean,
        /** A single's track title; empty for a release. */
        val track: String,
        /** "Album", "Single", "EP", ...; empty when unknown. */
        val releaseType: String = "",
        /** The label's catalogue number; empty when unknown. */
        val catalog: String = "",
        /** In release order; for a single, just it. */
        val tracks: List<MatchTrack> = emptyList(),
        /** The album's own tags rather than a release: [assign] numbers a file on it, and [accept] then imports it. */
        val existingTags: Boolean = false,
    )

    /** One track of a [Match] (mc_import_match_track). [file] indexes the item's [files], or is -1 for none. */
    data class MatchTrack(
        val title: String,
        val artist: String,
        val disc: Int,
        val number: Int,
        val lengthMs: Int,
        val file: Int,
        /** Only its track number put the file here: nothing else about it fits. */
        val byNumber: Boolean = false,
    )

    /** One of an item's files (mc_import_file), with its existing tags. */
    data class ItemFile(
        val path: String,
        val title: String,
        val artist: String,
        val track: Int,
        val disc: Int,
        val durationMs: Int,
    )

    private var handle = nativeStart(
        library.handle,
        paths.toTypedArray(),
        options.fetchArt,
        options.skipTagging,
        options.stagingDir,
        this,
    )

    /** How many items the scan found; 0 until [Event.Scanned]. */
    val itemCount: Int get() = nativeItemCount(handle)

    fun itemState(item: Int): State = State.entries[nativeItemState(handle, item)]

    /** "Artist – Album" from the item's tags, else its folder, in the core's language. */
    fun itemName(item: Int): String = nativeItemName(handle, item)

    /**
     * Why the item failed or needs review, e.g. "Couldn't reach MusicBrainz", or null: in the
     * language given to [NativeCore.setLocale] when it happened.
     */
    fun itemError(item: Int): String? = nativeItemError(handle, item)

    /** Whether the item is in review because MusicBrainz couldn't be reached; [itemError] says why. */
    fun itemUnreachable(item: Int): Boolean = nativeItemUnreachable(handle, item)

    fun itemInfo(item: Int): ItemInfo {
        val f = nativeItemInfo(handle, item)
        return ItemInfo(
            kind = Kind.entries[f[0].toInt()],
            state = State.entries[f[1].toInt()],
            fileCount = f[2].toInt(),
            artist = f[3],
            album = f[4],
            folder = f[5],
            error = f[6].ifEmpty { null },
            searchedWider = f[7] != "0",
            outcome = Outcome.entries.getOrElse(f[8].toInt()) { Outcome.None },
            chosen = f[9].toInt(),
            matchCount = f[10].toInt(),
            removedCount = f[11].toInt(),
        )
    }

    /** The item's candidates, best first. */
    fun matches(item: Int): List<Match> {
        val f = nativeItemMatches(handle, item)
        val tracks = matchTracks(item)
        return (0 until f.size / MATCH_FIELDS).map { i ->
            val at = i * MATCH_FIELDS
            Match(
                album = f[at],
                albumArtist = f[at + 1],
                release = f[at + 2],
                year = f[at + 3].toInt(),
                confidence = f[at + 4].toInt() / 1000.0,
                trackCount = f[at + 5].toInt(),
                format = f[at + 6],
                country = f[at + 7],
                label = f[at + 8],
                isSingle = f[at + 9] != "0",
                track = f[at + 10],
                releaseType = f[at + 11],
                catalog = f[at + 12],
                existingTags = f[at + 13] != "0",
                tracks = tracks[i].orEmpty(),
            )
        }
    }

    // Each candidate's tracks, by its index.
    private fun matchTracks(item: Int): Map<Int, List<MatchTrack>> {
        val f = nativeItemTracks(handle, item)
        return (0 until f.size / TRACK_FIELDS).groupBy({ f[it * TRACK_FIELDS].toInt() }) { i ->
            val at = i * TRACK_FIELDS
            MatchTrack(
                title = f[at + 1],
                artist = f[at + 2],
                disc = f[at + 3].toInt(),
                number = f[at + 4].toInt(),
                lengthMs = f[at + 5].toInt(),
                file = f[at + 6].toInt(),
                byNumber = f[at + 7] != "0",
            )
        }
    }

    /** The item's files. Their indices change as [assign] moves files, so read them again after one. */
    fun files(item: Int): List<ItemFile> = fileList(nativeItemFiles(handle, item, false))

    /** The item's files removed from the import with [remove], in the order they were removed. */
    fun removedFiles(item: Int): List<ItemFile> = fileList(nativeItemFiles(handle, item, true))

    private fun fileList(f: Array<String>): List<ItemFile> {
        return (0 until f.size / FILE_FIELDS).map { i ->
            val at = i * FILE_FIELDS
            ItemFile(f[at], f[at + 1], f[at + 2], f[at + 3].toInt(), f[at + 4].toInt(), f[at + 5].toInt())
        }
    }

    /** Other items from this item's folder, whose files [assign] can make tracks of it (mc_import_related). */
    fun related(item: Int): List<Int> = nativeRelated(handle, item).asList()

    /**
     * Makes [file] of [fromItem] (which may be [item]) track [track] of [match], then writes
     * [item] with that match (mc_import_assign), unless it's [Match.existingTags], which waits for
     * [accept]. Neither may be busy. A file of another item's can change where the existing tags
     * are among the [matches], and so the indices of those after them.
     */
    fun assign(item: Int, match: Int, track: Int, fromItem: Int, file: Int) = nativeAssign(handle, item, match, track, fromItem, file)

    /**
     * Removes [file] of an item in review from the import (mc_import_remove): it's neither
     * tagged nor imported, and stays where it is; a track it was on goes missing. File indices
     * change, so read [files] again on [Event.ItemChanged].
     */
    fun remove(item: Int, file: Int) = nativeRemove(handle, item, file)

    /** Puts [removed] (an index into [removedFiles]) back among the item's files (mc_import_put_back). */
    fun putBack(item: Int, removed: Int) = nativePutBack(handle, item, removed)

    /**
     * Takes [file] off the track it's on in [match] of an item in review, for [assign] to put it on
     * another (mc_import_unmatch). Not for a recording's match ([Match.isSingle]).
     */
    fun unmatch(item: Int, match: Int, file: Int) = nativeUnmatch(handle, item, match, file)

    /** Makes [file] of an item in review a single of its own, searched for as one (mc_import_split). */
    fun split(item: Int, file: Int) = nativeSplit(handle, item, file)

    /** Sends [file] of [fromItem] to album [toItem], both in review (mc_import_move). */
    fun move(fromItem: Int, file: Int, toItem: Int) = nativeMove(handle, fromItem, file, toItem)

    /** Imports an item that needs review with candidate [match]. */
    fun accept(item: Int, match: Int) = nativeAccept(handle, item, match)

    /** Imports an item that needs review with the tags it already has. */
    fun acceptAsIs(item: Int) = nativeResolve(handle, item, 0)
    fun skip(item: Int) = nativeResolve(handle, item, 1)

    /** Searches MusicBrainz more widely for an album; the item stays in review. */
    fun searchWider(item: Int) = nativeResolve(handle, item, 2)

    /** Searches again with the user's own terms; [title] is the album, or the track for a single. */
    fun search(item: Int, artist: String?, title: String?) = nativeSearch(handle, item, artist, title)

    /** Imports everything not matched yet with its existing tags, for an offline import. */
    fun skipTagging() = nativeSkipTagging(handle)

    /**
     * Looks up again every item in review because MusicBrainz couldn't be reached, checking
     * first whether it's back if the session found it offline.
     */
    fun retryUnreachable() = nativeRetryUnreachable(handle)

    /** Whether MusicBrainz was unreachable at the last check (see [Event.Offline]). */
    val offline: Boolean get() = nativeOffline(handle)

    /** Why matching is taking longer than usual right now (see [Event.Slow]). */
    val slow: Slow get() = Slow.entries.getOrElse(nativeSlowReason(handle)) { Slow.None }

    /** Stops the session and waits for the import thread. What's already written stays. */
    override fun close() {
        if (handle != 0L) nativeFree(handle)
        handle = 0
    }

    // Called from jni_bridge.c.
    @Suppress("unused")
    private fun onEvent(event: Int, arg: Int) {
        Event.entries.getOrNull(event)?.let { listener(it, arg) }
    }

    private companion object {
        // jni_bridge.c
        const val MATCH_FIELDS = 14
        const val TRACK_FIELDS = 8
        const val FILE_FIELDS = 6

        init {
            System.loadLibrary("kithsong_jni")
        }

        @JvmStatic external fun nativeStart(
            library: Long,
            paths: Array<String>,
            fetchArt: Boolean,
            skipTagging: Boolean,
            stagingDir: String?,
            listener: CoreImport,
        ): Long
        @JvmStatic external fun nativeFree(handle: Long)
        @JvmStatic external fun nativeItemCount(handle: Long): Int
        @JvmStatic external fun nativeItemState(handle: Long, item: Int): Int
        @JvmStatic external fun nativeItemName(handle: Long, item: Int): String
        @JvmStatic external fun nativeItemError(handle: Long, item: Int): String?
        @JvmStatic external fun nativeItemUnreachable(handle: Long, item: Int): Boolean
        @JvmStatic external fun nativeItemInfo(handle: Long, item: Int): Array<String>
        @JvmStatic external fun nativeItemMatches(handle: Long, item: Int): Array<String>
        @JvmStatic external fun nativeItemTracks(handle: Long, item: Int): Array<String>
        @JvmStatic external fun nativeItemFiles(handle: Long, item: Int, removed: Boolean): Array<String>
        @JvmStatic external fun nativeRelated(handle: Long, item: Int): IntArray
        @JvmStatic external fun nativeAssign(handle: Long, item: Int, match: Int, track: Int, fromItem: Int, file: Int)
        @JvmStatic external fun nativeRemove(handle: Long, item: Int, file: Int)
        @JvmStatic external fun nativePutBack(handle: Long, item: Int, removed: Int)
        @JvmStatic external fun nativeUnmatch(handle: Long, item: Int, match: Int, file: Int)
        @JvmStatic external fun nativeSplit(handle: Long, item: Int, file: Int)
        @JvmStatic external fun nativeMove(handle: Long, fromItem: Int, file: Int, toItem: Int)
        @JvmStatic external fun nativeResolve(handle: Long, item: Int, how: Int)
        @JvmStatic external fun nativeAccept(handle: Long, item: Int, match: Int)
        @JvmStatic external fun nativeSearch(handle: Long, item: Int, artist: String?, title: String?)
        @JvmStatic external fun nativeSkipTagging(handle: Long)
        @JvmStatic external fun nativeRetryUnreachable(handle: Long)
        @JvmStatic external fun nativeOffline(handle: Long): Boolean
        @JvmStatic external fun nativeSlowReason(handle: Long): Int
    }
}
