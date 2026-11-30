package ng.kithso.android.archive

import ng.kithso.core.ArchiveInfo

/**
 * A zip picked, shared or found in a picked folder, as far as restoring goes: found out from
 * its manifest before anything is copied, or any size or free space checked, so a library
 * export never reaches the music importer and its limits.
 */
sealed interface ExportProbe {
    /** Any other zip: for the importer. */
    data object NotExport : ExportProbe

    /** An export this build can restore, of [bytes], needing [spaceNeeded] free to restore. */
    data class Restorable(val bytes: Long, val spaceNeeded: Long) : ExportProbe

    /** An export from a newer Kithsong. */
    data object Newer : ExportProbe

    /** An export, but damaged. */
    data object Damaged : ExportProbe

    /**
     * An export (by its first entry's name) that can't be read where it is: its provider
     * hands out a stream, not a file the core can seek in.
     */
    data object Unreadable : ExportProbe
}

/** Why an export can't be restored; for [Reason.NoSpace], what it needs and what's free. */
data class RestoreRefusal(val reason: Reason, val needed: Long = 0, val free: Long = 0) {
    enum class Reason {
        /** The library has music in it already. */
        NotEmpty,

        /** This phone is in a sync group, whose shared library a restore would replace. */
        InGroup,

        /** Picked or shared with other files, found in a picked folder, or during an import. */
        NotAlone,

        /** An export or restore is running already. */
        Busy,

        /** Not enough free space on the library's volume. */
        NoSpace,

        /** It couldn't be opened, or read where it is. */
        Unreadable,

        /** From a newer Kithsong. */
        Newer,

        /** Damaged. */
        Damaged,
    }
}

/** The rules for taking a zip as a library export, apart from Android, so they can be tested. */
object ExportRules {
    /** The name of an export's first entry (MC_LIBRARY_ARCHIVE_MANIFEST). */
    const val MANIFEST = "kithsong-library.json"

    /** How many bytes from a zip's start [looksLikeExport] needs. */
    const val HEADER_BYTES = 30 + MANIFEST.length

    /**
     * What a zip is, from what the core read through its descriptor; [looksLikeExport] is
     * asked only if the core couldn't read it (a stream), to tell an export from other zips.
     */
    fun probe(info: ArchiveInfo, looksLikeExport: () -> Boolean): ExportProbe = when {
        info.ok -> ExportProbe.Restorable(info.bytes, info.spaceNeeded)
        info.isExport && info.status == ArchiveInfo.NEWER_FORMAT -> ExportProbe.Newer
        info.isExport -> ExportProbe.Damaged
        info.status == ArchiveInfo.UNREADABLE && looksLikeExport() -> ExportProbe.Unreadable
        else -> ExportProbe.NotExport
    }

    /**
     * Whether the first [length] bytes of a zip, [header], are an export's: a zip whose first
     * entry is the manifest, as an export always starts. For a zip that can only be streamed.
     */
    fun looksLikeExport(header: ByteArray, length: Int = header.size): Boolean {
        if (length < HEADER_BYTES) return false
        fun u16(at: Int) = (header[at].toInt() and 0xFF) or ((header[at + 1].toInt() and 0xFF) shl 8)
        val signature = header[0] == 'P'.code.toByte() && header[1] == 'K'.code.toByte() &&
            header[2] == 3.toByte() && header[3] == 4.toByte()
        if (!signature || u16(26) != MANIFEST.length) return false
        return String(header, 30, MANIFEST.length, Charsets.UTF_8) == MANIFEST
    }

    /**
     * Why [probe]'s export can't be restored, or null if it can. [blocker] is the library's
     * reason ([RestoreRefusal.Reason.NotEmpty] or [RestoreRefusal.Reason.InGroup]), if any;
     * [alone]: it was picked or shared on its own, as an import's only document; [busy]: an
     * export or restore is running; [free]: the free space on the library's volume. What
     * doing something else can't change comes first: a library with music in it won't take
     * it however it's picked.
     */
    fun refusal(probe: ExportProbe, blocker: RestoreRefusal.Reason?, alone: Boolean, busy: Boolean, free: Long): RestoreRefusal? {
        if (blocker != null) return RestoreRefusal(blocker)
        val restorable = when (probe) {
            ExportProbe.NotExport -> return null
            ExportProbe.Newer -> return RestoreRefusal(RestoreRefusal.Reason.Newer)
            ExportProbe.Damaged -> return RestoreRefusal(RestoreRefusal.Reason.Damaged)
            ExportProbe.Unreadable -> return RestoreRefusal(RestoreRefusal.Reason.Unreadable)
            is ExportProbe.Restorable -> probe
        }
        if (!alone) return RestoreRefusal(RestoreRefusal.Reason.NotAlone)
        if (busy) return RestoreRefusal(RestoreRefusal.Reason.Busy)
        if (free < restorable.spaceNeeded) return RestoreRefusal(RestoreRefusal.Reason.NoSpace, restorable.spaceNeeded, free)
        return null
    }
}
