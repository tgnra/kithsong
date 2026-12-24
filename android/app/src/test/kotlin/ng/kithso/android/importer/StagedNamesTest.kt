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
