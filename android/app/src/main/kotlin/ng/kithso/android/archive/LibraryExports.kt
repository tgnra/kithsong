package ng.kithso.android.archive

import android.content.Context
import android.net.Uri
import android.text.format.Formatter
import ng.kithso.android.R

/** What the importer asks about the zips it's given ([LibraryArchiver]). */
interface LibraryExports {
    /**
     * What the zip document at [uri] is, from its directory and manifest alone, however big it
     * is: before it's copied, or its size or the free space checked. Blocking.
     */
    fun probe(uri: Uri): ExportProbe

    /**
     * Restores [probe]'s export at [uri] as the whole library if it can, returning null once
     * the restore has started, else why it can't. [alone]: it was picked or shared on its own,
     * as an import's only document.
     */
    suspend fun restore(uri: Uri, probe: ExportProbe, alone: Boolean): RestoreRefusal?
}

/** Why the export can't be restored, as the import's problems say it, after its name. */
fun RestoreRefusal.text(context: Context): String = when (reason) {
    RestoreRefusal.Reason.NotEmpty -> context.getString(R.string.library_restore_not_empty)
    RestoreRefusal.Reason.InGroup -> context.getString(R.string.library_restore_in_group)
    RestoreRefusal.Reason.NotAlone -> context.getString(R.string.library_restore_not_alone)
    RestoreRefusal.Reason.Busy -> context.getString(R.string.library_restore_busy)
    RestoreRefusal.Reason.NoSpace -> context.getString(
        R.string.library_restore_no_room,
        Formatter.formatShortFileSize(context, needed),
        Formatter.formatShortFileSize(context, free),
    )
    RestoreRefusal.Reason.Unreadable -> context.getString(R.string.library_restore_unreadable)
    RestoreRefusal.Reason.Newer -> context.getString(R.string.library_restore_newer)
    RestoreRefusal.Reason.Damaged -> context.getString(R.string.library_restore_bad)
}
