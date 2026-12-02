package ng.kithso.core

import android.content.res.Configuration

/** Bindings to kithcore (android/native/src/main/cpp/jni_bridge.c). */
object NativeCore {
    init {
        System.loadLibrary("kithsong_jni")
    }

    @JvmStatic external fun version(): String

    /** The sync protocol's version (MC_DISCOVERY_VERSION): devices sync when theirs agree. */
    @JvmStatic external fun syncProtocolVersion(): Int

    /** mc_init(): process-wide setup for the network stack. Call once, before anything else. */
    @JvmStatic external fun init(): Int

    /**
     * mc_file_size_limit(): the size in bytes from which this build won't hold a track file,
     * 0 for none. 2 GiB on 32-bit phones, whose TagLib and decoder can't seek past it.
     */
    @JvmStatic external fun fileSizeLimit(): Long

    /**
     * mc_strings_set_locale(): the language of the text the core writes itself, such as
     * import errors and status reasons, from a BCP 47 tag. English until called.
     */
    @JvmStatic external fun setLocale(tag: String)

    @Volatile private var locale: String? = null

    /**
     * Gives the core [configuration]'s language, the one the app's resources are in: call it
     * at startup and on every configuration change. Returns whether the language changed
     * from an earlier call, so text the app built from the core's can be built again.
     */
    @JvmStatic fun followLocale(configuration: Configuration): Boolean {
        val tag = configuration.locales.get(0)?.toLanguageTag().orEmpty()
        val old = locale
        if (tag == old) return false
        locale = tag
        setLocale(tag)
        return old != null
    }

    /** Album count of the library in folder [libraryDir], or a negative mc_status code. */
    @JvmStatic external fun albumCount(libraryDir: String): Long

    /**
     * The cover file in album folder [dir] (mc_coverart_find): the one the core writes on
     * import and sync sends, whatever its name. Null if there's none. Lists the folder, so
     * call it off the main thread.
     */
    @JvmStatic external fun coverFile(dir: String): String?
}
