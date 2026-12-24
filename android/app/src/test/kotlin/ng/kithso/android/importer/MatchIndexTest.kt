package ng.kithso.android.importer

import ng.kithso.core.CoreImport
import org.junit.Assert.assertEquals
import org.junit.Test

class MatchIndexTest {
    private fun match(album: String, existing: Boolean = false) = CoreImport.Match(
        album, "", "", 0, 0.5, 0, "", "", "", isSingle = false, track = "", existingTags = existing,
    )

    private val a = match("a")
    private val b = match("b")
    private val own = match("own", existing = true)

    @Test
    fun aReleaseIsFoundAgainWhereverTheExistingTagsGo() {
        val candidate = candidateOf(listOf(a, own, b), 2)
        for (now in listOf(listOf(a, own, b), listOf(a, b), listOf(own, a, b), listOf(a, b, own))) {
            assertEquals(b, now[matchOf(now, candidate)])
        }
        assertEquals(0, matchOf(listOf(a, own, b), candidateOf(listOf(a, own, b), 0)))
    }

    @Test
    fun theExistingTagsAreFoundAgain() {
        val candidate = candidateOf(listOf(a, own, b), 1)
        assertEquals(EXISTING_TAGS, candidate)
        assertEquals(2, matchOf(listOf(a, b, own), candidate))
        assertEquals(-1, matchOf(listOf(a, b), candidate))
    }
}
