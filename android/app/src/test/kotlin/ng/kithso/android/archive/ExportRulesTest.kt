package ng.kithso.android.archive

import ng.kithso.android.archive.RestoreRefusal.Reason
import ng.kithso.core.ArchiveInfo
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ExportRulesTest {
    // The first 51 bytes of a real export: its manifest's local header and name.
    private val exportStart = byteArrayOf(
        0x50, 0x4b, 0x03, 0x04, 0x14, 0x00, 0x00, 0x08, 0x00, 0x00, 0x91.toByte(), 0xbd.toByte(), 0x78, 0x5d, 0x47, 0x56,
        0x79, 0x75, 0x6f, 0x00, 0x00, 0x00, 0x6f, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x00,
    ) + "kithsong-library.json".toByteArray()

    private val gb = 1L shl 30
    private val big = ExportProbe.Restorable(bytes = 35 * gb, spaceNeeded = 35 * gb + 100)

    private fun info(status: Int, isExport: Boolean) = ArchiveInfo(status, isExport, 1137, 35 * gb, 35 * gb + 100)

    @Test
    fun headerOfAnExport() {
        assertEquals(ExportRules.HEADER_BYTES, exportStart.size)
        assertTrue(ExportRules.looksLikeExport(exportStart))
        // A longer read is fine; a shorter one can't tell.
        assertTrue(ExportRules.looksLikeExport(exportStart + ByteArray(100)))
        assertFalse(ExportRules.looksLikeExport(exportStart, exportStart.size - 1))
    }

    @Test
    fun headerOfAnotherZip() {
        val album = exportStart.copyOf(30) + "01 Track.flac........".toByteArray()
        album[26] = 13
        assertFalse(ExportRules.looksLikeExport(album))
        // Same length of name, not the manifest.
        assertFalse(ExportRules.looksLikeExport(exportStart.copyOf(30) + "kithsong-library.jsox".toByteArray()))
        // Not a zip at all.
        assertFalse(ExportRules.looksLikeExport(ByteArray(ExportRules.HEADER_BYTES)))
    }

    @Test
    fun probeFromTheCore() {
        assertEquals(big, ExportRules.probe(info(0, true)) { error("not asked") })
        assertEquals(ExportProbe.Newer, ExportRules.probe(info(ArchiveInfo.NEWER_FORMAT, true)) { error("not asked") })
        assertEquals(ExportProbe.Damaged, ExportRules.probe(info(-7, true)) { error("not asked") })
        assertEquals(ExportProbe.NotExport, ExportRules.probe(info(-7, false)) { error("not asked") })
        // Couldn't be read where it is (a stream): its first bytes tell.
        assertEquals(ExportProbe.Unreadable, ExportRules.probe(info(ArchiveInfo.UNREADABLE, false)) { true })
        assertEquals(ExportProbe.NotExport, ExportRules.probe(info(ArchiveInfo.UNREADABLE, false)) { false })
    }

    @Test
    fun restoresOnlyAloneIntoAnEmptyLibraryWithRoom() {
        // No limit but the free space: 35 GB is fine with room for it.
        assertNull(ExportRules.refusal(big, blocker = null, alone = true, busy = false, free = 40 * gb))
        assertEquals(
            RestoreRefusal(Reason.NoSpace, big.spaceNeeded, 20 * gb),
            ExportRules.refusal(big, blocker = null, alone = true, busy = false, free = 20 * gb),
        )
        // About once its size, not twice, as an import would want.
        assertNull(ExportRules.refusal(big, blocker = null, alone = true, busy = false, free = big.spaceNeeded))
        assertEquals(Reason.NotAlone, ExportRules.refusal(big, null, alone = false, busy = false, free = 40 * gb)?.reason)
        assertEquals(Reason.Busy, ExportRules.refusal(big, null, alone = true, busy = true, free = 40 * gb)?.reason)
    }

    @Test
    fun whatCantChangeComesFirst() {
        // A library with music won't take it, however it's picked.
        assertEquals(Reason.NotEmpty, ExportRules.refusal(big, Reason.NotEmpty, alone = false, busy = true, free = 0)?.reason)
        assertEquals(Reason.InGroup, ExportRules.refusal(big, Reason.InGroup, alone = true, busy = false, free = 40 * gb)?.reason)
        assertEquals(Reason.Unreadable, ExportRules.refusal(ExportProbe.Unreadable, null, alone = false, busy = false, free = 0)?.reason)
        assertEquals(Reason.Newer, ExportRules.refusal(ExportProbe.Newer, null, alone = true, busy = false, free = 0)?.reason)
        assertEquals(Reason.Damaged, ExportRules.refusal(ExportProbe.Damaged, null, alone = true, busy = false, free = 0)?.reason)
    }
}
