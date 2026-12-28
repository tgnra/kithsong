package ng.kithso.android.importer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class StagedNamesTest {
    @Test
    fun namesStayAsTheyAre() {
        assertEquals("01 - Opening.flac", StagedFiles.safeName("01 - Opening.flac"))
        assertEquals("a_b.mp3", StagedFiles.safeName("a/b.mp3"))
        assertEquals("_", StagedFiles.safeName(".."))
    }

    @Test
    fun discFoldersSideBySideGoTogether() {
        assertEquals(
            mapOf("Music/Title CD1" to "Music/Title", "Music/Title cd 2" to "Music/Title"),
            StagedFiles.joinedFolders(setOf("Music/Title CD1", "Music/Title cd 2", "Music/Other CD1", "Else/Title CD3", "Music/Title")),
        )
        assertEquals(
            setOf("Title (Disc 1 of 2)", "Title (Disc 2 of 2)"),
            StagedFiles.joinedFolders(setOf("Title (Disc 1 of 2)", "Title (Disc 2 of 2)")).keys,
        )
        // Not two copies of one disc, nor a title that only ends in a number.
        assertTrue(StagedFiles.joinedFolders(setOf("Title CD1", "Title Disc 1", "Vol. 1", "Vol. 2")).isEmpty())
    }

    @Test
    fun aLongNameKeepsItsExtension() {
        val name = StagedFiles.safeName("01 - " + "a".repeat(240) + ".flac")
        assertEquals(240, name.length)
        assertTrue(name, StagedFiles.isAudio(name))
    }

    @Test
    fun aLongNameFitsTheFileSystemInBytes() {
        // Three bytes to a character, and then four to one of two chars, which isn't split.
        for (text in listOf("\u97f3", "\ud83c\udfb5")) {
            val name = StagedFiles.safeName("x" + text.repeat(150) + ".mp3")
            assertTrue(name.toByteArray().size in 230..240)
            assertTrue(name, name.endsWith("$text.mp3"))
        }
    }
}
