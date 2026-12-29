package ng.kithso.android.place

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class PlaceRulesTest {
    private val phone = "/data/user/0/ng.kithso.android/no_backup/library"
    private val card = "/storage/1234-ABCD/Android/data/ng.kithso.android/files/library"

    private fun decide(current: String, present: Boolean, move: SavedMove? = null) = PlaceRules.decide(current, present, move)

    @Test
    fun opensWhatIsThere() {
        assertEquals(PlaceStep.Open(), decide(phone, true))
        assertEquals(PlaceStep.Open(), decide(card, true))
    }

    @Test
    fun neverOpensWithoutTheCard() {
        assertEquals(PlaceStep.Missing(), decide(card, false))
        assertEquals(PlaceStep.Missing(), decide(card, false, SavedMove(card, phone, running = false)))
    }

    @Test
    fun movesWhenAsked() {
        assertEquals(PlaceStep.Move(phone, card), decide(phone, true, SavedMove(phone, card, running = false)))
        assertEquals(PlaceStep.Move(card, phone), decide(card, true, SavedMove(card, phone, running = false)))
    }

    @Test
    fun cutShortKeepsTheOriginal() {
        assertEquals(PlaceStep.Open(card, MoveResult.Interrupted), decide(phone, true, SavedMove(phone, card, running = true)))
        // Off the card, with the card pulled out: the half copy on the phone goes, the card is asked for.
        assertEquals(PlaceStep.Missing(phone, MoveResult.Interrupted), decide(card, false, SavedMove(card, phone, running = true)))
    }

    @Test
    fun oldCopyGoesOnlyWithTheNewOneHere() {
        assertEquals(PlaceStep.Open(phone, MoveResult.Done), decide(card, true, SavedMove(phone, card, running = true)))
        assertEquals(PlaceStep.Missing(), decide(card, false, SavedMove(phone, card, running = true)))
    }

    @Test
    fun neverDeletesWhereTheLibraryIs() {
        for (current in listOf(phone, card)) for (present in listOf(true, false)) for (running in listOf(true, false)) {
            for (from in listOf(phone, card)) for (to in listOf(phone, card)) {
                val step = decide(current, present, SavedMove(from, to, running))
                val deleted = (step as? PlaceStep.Open)?.delete ?: (step as? PlaceStep.Missing)?.delete
                assertTrue("$current $from $to", deleted != current)
            }
        }
    }

    @Test
    fun deletesOnlyItsOwnFolders() {
        fun ours(path: String) = PlaceRules.isOurs(path, phone, "ng.kithso.android")
        assertTrue(ours(phone))
        assertTrue(ours(card))
        assertFalse(ours("/storage/1234-ABCD/Music"))
        assertFalse(ours("/storage/1234-ABCD/library"))
        assertFalse(ours("/storage/1234-ABCD/Android/data/other.app/files/library"))
        assertFalse(ours("/storage/1234-ABCD/x/../Android/data/ng.kithso.android/files/library"))
    }
}
