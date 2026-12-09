package ng.kithso.core

/**
 * kithcore's artist photos (artist_photo.h): fetches, in the background, photos from Wikimedia
 * Commons of the artists [library] has something of here, keeping them in [configDir] (a
 * per-device folder; photos aren't synced). [listener] is told an artist's uid, on the
 * worker's thread, whenever their photo comes or goes. [library] must stay open while this
 * exists; it's only read. It may be used from any thread.
 */
class CoreArtistPhotos(library: CoreLibrary, configDir: String, private val listener: (String) -> Unit) : AutoCloseable {
    /** A photo as kept here, and the credit its licence asks to be shown with it. */
    data class Photo(
        val path: String,
        /** "Photo: Jane Doe, CC BY-SA 4.0", in the app's language. */
        val credit: String,
        /** The photo's page on Commons, which the credit links to. */
        val sourceUrl: String,
    )

    private var handle = nativeNew(library.handle, configDir, this)

    /** Called from native code. */
    @Suppress("unused")
    private fun onChanged(artistUid: String) = listener(artistUid)

    /** The library changed: looks for artists without a photo, after a few seconds. */
    fun kick() = nativeKick(handle)

    /** Looks [artistUid] up again now, or with null every artist found to have no photo. */
    fun retry(artistUid: String? = null) = nativeRetry(handle, artistUid)

    override fun close() {
        if (handle != 0L) nativeFree(handle)
        handle = 0
    }

    companion object {
        /** [artistUid]'s photo kept in [configDir], or null for none (yet). On [library]'s thread. */
        fun path(library: CoreLibrary, configDir: String, artistUid: String): String? =
            nativePath(library.handle, configDir, artistUid)

        /** [artistUid]'s photo with its credit, or null for none. On [library]'s thread. */
        fun photo(library: CoreLibrary, configDir: String, artistUid: String): Photo? =
            nativeInfo(library.handle, configDir, artistUid)?.let { Photo(it[0].orEmpty(), it[1].orEmpty(), it[2].orEmpty()) }

        @JvmStatic external fun nativeNew(lib: Long, configDir: String, listener: CoreArtistPhotos): Long
        @JvmStatic external fun nativeFree(handle: Long)
        @JvmStatic external fun nativeKick(handle: Long)
        @JvmStatic external fun nativeRetry(handle: Long, artistUid: String?)
        @JvmStatic external fun nativePath(lib: Long, configDir: String, artistUid: String): String?
        @JvmStatic external fun nativeInfo(lib: Long, configDir: String, artistUid: String): Array<String?>?
    }
}
