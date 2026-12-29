package ng.kithso.android.importer

import android.content.ContentResolver
import android.content.Context
import android.database.Cursor
import android.net.Uri
import android.os.StatFs
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import android.provider.OpenableColumns
import android.text.format.Formatter
import android.util.Log
import android.webkit.MimeTypeMap
import ng.kithso.android.R
import ng.kithso.android.archive.ExportProbe
import ng.kithso.core.NativeCore
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import java.io.File
import java.io.FileOutputStream
import java.io.IOException

/**
 * What [Importer] copies out of the Storage Access Framework into the app's cache: plans the
 * batches of a picked folder or of picked documents, then copies a batch's files under a
 * folder of its own. Blocking; run it on Dispatchers.IO. What goes wrong is collected for
 * [takeProblems], in the user's language.
 *
 * Each zip is first [probe]d, where it is: a library export goes to [takeExports] instead of a
 * batch, so it's never copied, held to the import's free space rule or given to the importer.
 */
internal class StagedFiles(
    private val context: Context,
    private val root: File,
    /** The library folder if it's on an SD card, not in the app's own storage as [root] is. */
    private val cardLibrary: () -> File? = { null },
    private val probe: (Uri) -> ExportProbe = { ExportProbe.NotExport },
) {
    /** A library export found while planning: [name] as the user knows it. */
    class FoundExport(val uri: Uri, val name: String, val probe: ExportProbe)
    /** One file to copy: [path] is where it goes, relative to the batch's folder, '/' between parts. */
    class Item(val uri: Uri, val path: String, val size: Long)

    /** The files of one session: an album folder with its disc folders, the documents' audio, or one zip. */
    class Batch(val name: String, val files: List<Item>, val isZip: Boolean) {
        val size: Long get() = files.sumOf { it.size.coerceAtLeast(0) }
    }

    private val resolver: ContentResolver = context.contentResolver
    private val problems = mutableListOf<String>()
    private val exports = mutableListOf<FoundExport>()

    // The core's limit on a track file (2 GiB on 32-bit phones, else 0 for none): such files
    // aren't copied in only for the core to refuse them.
    private val sizeLimit = NativeCore.fileSizeLimit()

    private fun tooBig(size: Long) = sizeLimit > 0 && size >= sizeLimit

    // Whether an audio file is too big to import, noting it if so.
    private fun leftOutAsTooBig(name: String, size: Long): Boolean {
        if (!isAudio(name) || !tooBig(size)) return false
        problem(context.getString(R.string.import_too_big, name.substringAfterLast('/')))
        return true
    }

    @Synchronized
    fun takeProblems(): List<String> = problems.toList().also { problems.clear() }

    @Synchronized
    fun takeExports(): List<FoundExport> = exports.toList().also { exports.clear() }

    // Whether the zip at [uri] is a library export, keeping it if so.
    private fun leftOutAsExport(uri: Uri, name: String): Boolean {
        val found = probe(uri)
        if (found == ExportProbe.NotExport) return false
        synchronized(this) { exports += FoundExport(uri, name, found) }
        return true
    }

    @Synchronized
    private fun problem(text: String) {
        problems += text
    }

    // --- Planning ---

    private class Entry(val uri: Uri, val rel: String, val size: Long)

    /**
     * The batches of the tree [tree]: its audio files grouped by album folder (a disc folder
     * such as "CD1" goes with its parent, and "Title CD1" with "Title CD2" beside it), with the covers and other pictures in those folders,
     * and each zip on its own. Paths keep the picked folder's name and everything under it.
     *
     * The core would extract a zip that came in its folder's batch too, but a batch is copied
     * into the cache whole: a folder of downloads would be copied all at once, then extracted
     * beside its copies. On its own, a zip is copied, extracted and imported before the next,
     * and the core extracts it as on the desktops, one level deep.
     * So the core's limit on what a session unzips (32 GB) is per zip here, where each is a session:
     * its copies go once it's settled, so what's unzipped at once is held down by the free space
     * the core checks for each zip, not by adding them up across the import.
     */
    fun planFolder(tree: Uri): List<Batch> {
        val rootId = DocumentsContract.getTreeDocumentId(tree)
        val rootName = query(DocumentsContract.buildDocumentUriUsingTree(tree, rootId), arrayOf(Document.COLUMN_DISPLAY_NAME)) {
            if (it.moveToFirst()) it.getString(0) else null
        }?.let(::safeName) ?: "Import"

        val found = mutableListOf<Entry>()
        val unplayable = sortedMapOf<String, String>() // a folder with music that can't be played: its format
        // Breadth first, without recursion: a deep tree can't overflow the stack.
        val pending = ArrayDeque(listOf(rootId to rootName))
        while (pending.isNotEmpty()) {
            val (id, rel) = pending.removeFirst()
            val children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id)
            query(children, CHILD_COLUMNS) { c ->
                while (c.moveToNext()) {
                    val childId = c.getString(0) ?: continue
                    val name = c.getString(1) ?: continue
                    if (name.startsWith(".")) continue // hidden, as the core skips them
                    val mime = c.getString(2)
                    val path = "$rel/${safeName(name)}"
                    if (mime == Document.MIME_TYPE_DIR) {
                        pending += childId to path
                    } else if (isAudio(name) || isPicture(name) || isZip(name, mime)) {
                        val size = if (c.isNull(3)) -1L else c.getLong(3)
                        if (leftOutAsTooBig(name, size)) continue
                        val uri = DocumentsContract.buildDocumentUriUsingTree(tree, childId)
                        if (isZip(name, mime) && leftOutAsExport(uri, name)) continue
                        found += Entry(uri, path, size)
                    } else if (extension(name) in UNPLAYABLE) {
                        unplayable.putIfAbsent(rel, extension(name).uppercase())
                    }
                }
            }
        }

        for ((folder, format) in unplayable) {
            val why = context.getString(R.string.import_error_format, format)
            problem(context.getString(R.string.import_problem, folder.substringAfterLast('/'), why))
        }

        val zips = found.filter { isZip(it.rel, null) }
        val music = found.filterNot { isZip(it.rel, null) }
        val together = joinedFolders(music.filter { isAudio(it.rel) }.mapTo(mutableSetOf()) { albumFolder(it.rel) })
        val byFolder = music.groupBy { e -> albumFolder(e.rel).let { together[it] ?: it } }
        val batches = byFolder.entries
            .filter { (_, files) -> files.any { isAudio(it.rel) } }
            .sortedBy { it.key }
            .map { (folder, files) ->
                Batch(folder.substringAfterLast('/'), files.map { Item(it.uri, it.rel, it.size) }, isZip = false)
            }
        return batches + zips.sortedBy { it.rel }.map { zip ->
            Batch(zip.rel.substringAfterLast('/'), listOf(Item(zip.uri, zip.rel.substringAfterLast('/'), zip.size)), isZip = true)
        }
    }

    /**
     * The batches of documents picked or shared: their audio files together, flat, so files
     * of one album group together, and each zip on its own. Anything else is left out.
     */
    fun planDocuments(uris: List<Uri>): List<Batch> {
        val audio = mutableListOf<Item>()
        val zips = mutableListOf<Batch>()
        val used = mutableSetOf<String>()
        for (uri in uris.distinct()) {
            val (shown, size) = query(uri, arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE)) {
                if (it.moveToFirst()) {
                    val n = it.getColumnIndex(OpenableColumns.DISPLAY_NAME).takeIf { i -> i >= 0 }?.let(it::getString)
                    val s = it.getColumnIndex(OpenableColumns.SIZE).takeIf { i -> i >= 0 && !it.isNull(i) }?.let(it::getLong)
                    n to (s ?: -1L)
                } else {
                    null to -1L
                }
            } ?: (null to -1L)
            val mime = try {
                resolver.getType(uri)
            } catch (e: Exception) {
                null
            }
            var name = safeName(shown ?: uri.lastPathSegment?.substringAfterLast('/') ?: "file")
            // The core goes by the extension; a provider may leave it off the name.
            val ext = MimeTypeMap.getSingleton().getExtensionFromMimeType(mime)
            if (isZip(name, mime) && !name.endsWith(".zip", ignoreCase = true)) name += ".zip"
            else if (!isAudio(name) && mime?.startsWith("audio/") == true && ext != null) name += ".$ext"
            name = unique(name, used)
            when {
                isZip(name, mime) && leftOutAsExport(uri, shown ?: name) -> {}
                isZip(name, mime) -> zips += Batch(name, listOf(Item(uri, name, size)), isZip = true)
                leftOutAsTooBig(name, size) -> {}
                isAudio(name) -> audio += Item(uri, name, size)
                else -> problem(context.getString(R.string.import_not_music, name))
            }
        }
        val name = context.getString(R.string.import_files_folder)
        return listOfNotNull(audio.takeIf { it.isNotEmpty() }?.let { files ->
            // In a folder of their own inside the batch, as a folder import has.
            Batch(name, files.map { Item(it.uri, "$name/${it.path}", it.size) }, isZip = false)
        }) + zips
    }

    // --- Copying ---

    /**
     * Copies [batch] into [dir], calling [onFile] after each file. Returns what to give the
     * core: [dir], or the zip's copy. Null if nothing could be copied (a problem is noted).
     */
    suspend fun copy(batch: Batch, dir: File, onFile: suspend () -> Unit): File? {
        // The copy, and then the library's copy of it, both in the app's storage.
        // With the library on a card, each has room for one.
        val free = StatFs(root.apply { mkdirs() }.path).availableBytes
        val onCard = cardLibrary()?.let { StatFs(it.path).availableBytes }
        val fits = if (onCard == null) batch.size * 2 + SPACE_MARGIN <= free else batch.size + SPACE_MARGIN <= minOf(free, onCard)
        if (!fits) {
            val why = if (onCard == null) R.string.import_no_space else R.string.import_no_space_once
            problem(context.getString(why, batch.name, Formatter.formatShortFileSize(context, batch.size)))
            return null
        }
        var copied = 0
        var first: File? = null
        for (file in batch.files) {
            currentCoroutineContext().ensureActive()
            val dest = File(dir, file.path)
            // Audio of unknown size that turns out too big stops there.
            val limit = if (sizeLimit > 0 && isAudio(file.path)) sizeLimit else Long.MAX_VALUE
            try {
                dest.parentFile?.mkdirs()
                val input = resolver.openInputStream(file.uri) ?: throw IOException("no stream")
                input.use { from ->
                    FileOutputStream(dest).use { to ->
                        val buffer = ByteArray(BUFFER_SIZE)
                        var written = 0L
                        while (true) {
                            val n = from.read(buffer)
                            if (n < 0) break
                            to.write(buffer, 0, n)
                            written += n
                            if (written >= limit) throw TooBig()
                            currentCoroutineContext().ensureActive()
                        }
                    }
                }
                copied++
                if (first == null) first = dest
            } catch (e: TooBig) {
                dest.delete()
                problem(context.getString(R.string.import_too_big, file.path.substringAfterLast('/')))
            } catch (e: IOException) {
                Log.w(TAG, "Couldn't copy ${file.uri}", e)
                dest.delete()
                problem(context.getString(R.string.import_copy_failed, file.path.substringAfterLast('/')))
            } catch (e: SecurityException) {
                Log.w(TAG, "No access to ${file.uri}", e)
                dest.delete()
                problem(context.getString(R.string.import_copy_failed, file.path.substringAfterLast('/')))
            } catch (e: IllegalArgumentException) {
                Log.w(TAG, "Gone: ${file.uri}", e)
                problem(context.getString(R.string.import_copy_failed, file.path.substringAfterLast('/')))
            }
            onFile()
        }
        if (copied == 0) {
            dir.deleteRecursively()
            return null
        }
        return if (batch.isZip) first else dir
    }

    // --- Helpers ---

    private fun <T> query(uri: Uri, columns: Array<String>, read: (Cursor) -> T): T? = try {
        resolver.query(uri, columns, null, null, null)?.use(read)
    } catch (e: Exception) {
        // SecurityException, or a provider that's gone: what was found stays.
        Log.w(TAG, "Couldn't list $uri", e)
        problem(context.getString(R.string.import_read_failed))
        null
    }

    private class TooBig : IOException()

    internal companion object {
        const val TAG = "kithsong"
        const val BUFFER_SIZE = 256 * 1024
        const val SPACE_MARGIN = 64L * 1024 * 1024
        // Under the file system's 255, with room for unique()'s number.
        const val MAX_NAME_BYTES = 240
        val CHILD_COLUMNS = arrayOf(
            Document.COLUMN_DOCUMENT_ID,
            Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE,
            Document.COLUMN_SIZE,
        )

        // The core's audio extensions (util/audio_format.c).
        val AUDIO = setOf(
            "flac", "mp3", "opus", "wav", "aif", "aiff", "m4a", "m4b", "aac", "ogg", "oga", "wma", "ape", "wv", "mpc", "tta", "dsf", "dff",
        )
        // Covers the core picks up (coverart.c), and other pictures of the album.
        val PICTURES = setOf("jpg", "jpeg", "png")
        val ZIP_TYPES = setOf("application/zip", "application/x-zip-compressed", "application/x-zip")
        // Music the core can't play (mc_audio_format_unplayable()).
        val UNPLAYABLE = setOf("alac", "tak", "mka")
        // "Title CD1", "Title (Disc 1 of 2)": the title, and the disc.
        val TITLE_DISC = Regex("(?i)(.*[^ _.(\\[-])[ _.(\\[-]+(?:cd|disc|disk)[ _.-]*(\\d+)(?: *(?:of|/) *\\d+)?[)\\]]?")
        val DISC = Regex("(?i)(cd|disc|disk)[ _.-]*\\d+")

        fun extension(name: String) = name.substringAfterLast('.', "").lowercase()
        fun isAudio(name: String) = extension(name) in AUDIO
        fun isPicture(name: String) = extension(name) in PICTURES
        fun isZip(name: String, mime: String?) = extension(name) == "zip" || mime in ZIP_TYPES

        // The album folder of a file: its folder, or the one above for a disc folder.
        fun albumFolder(rel: String): String {
            val folder = rel.substringBeforeLast('/', "")
            val name = folder.substringAfterLast('/')
            return if (DISC.matches(name) && '/' in folder) folder.substringBeforeLast('/') else folder
        }

        /**
         * Folders side by side that are named as one album's discs ("Title CD1", "Title CD2"), each
         * with the folder name they're to be one batch under. A batch is a session of its own, and
         * only within one can the core join the discs, which it does if MusicBrainz agrees.
         */
        fun joinedFolders(folders: Set<String>): Map<String, String> = folders.mapNotNull { folder ->
            val m = TITLE_DISC.matchEntire(folder.substringAfterLast('/')) ?: return@mapNotNull null
            Triple(folder, folder.substringBeforeLast('/', "") + "/" + m.groupValues[1], m.groupValues[2].trimStart('0'))
        }.groupBy { it.second.lowercase() }.values
            .filter { discs -> discs.map { it.third }.distinct().size > 1 }
            .flatMap { discs -> discs.map { it.first to discs.first().second } }
            .toMap()

        // A name the file system takes: no separators or NULs, not "." or "..".
        fun safeName(name: String): String {
            val clean = name.replace('/', '_').replace('\u0000', '_').trim()
            return if (clean.isEmpty() || clean == "." || clean == "..") "_" else shortened(clean)
        }

        // [name] in at most MAX_NAME_BYTES, keeping its extension, which says what the file is.
        private fun shortened(name: String): String {
            if (name.toByteArray().size <= MAX_NAME_BYTES) return name
            val dot = name.lastIndexOf('.')
            val ext = if (dot > 0 && name.length - dot <= 8) name.substring(dot) else ""
            val room = MAX_NAME_BYTES - ext.toByteArray().size
            var bytes = 0
            var end = 0
            while (end < name.length) {
                val c = name.codePointAt(end)
                bytes += if (c < 0x80) 1 else if (c < 0x800) 2 else if (c < 0x10000) 3 else 4
                if (bytes > room) break
                end += Character.charCount(c)
            }
            return name.substring(0, end) + ext
        }

        fun unique(name: String, used: MutableSet<String>): String {
            var candidate = name
            var n = 2
            while (!used.add(candidate.lowercase())) {
                val dot = name.lastIndexOf('.')
                candidate = if (dot > 0) "${name.substring(0, dot)} ($n)${name.substring(dot)}" else "$name ($n)"
                n++
            }
            return candidate
        }
    }
}
