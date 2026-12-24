package ng.kithso.android.ui

import ng.kithso.playback.listPlaceOf
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class QueueTest {
    @Test
    fun `a slow release goes by whether it's past halfway`() {
        assertFalse(queueOpensOnRelease(0.4f, -100f, FLING))
        assertTrue(queueOpensOnRelease(0.6f, 100f, FLING))
    }

    @Test
    fun `a fling goes the way it's flung, wherever it is`() {
        assertTrue(queueOpensOnRelease(0.1f, -FLING, FLING))
        assertFalse(queueOpensOnRelease(0.9f, FLING, FLING))
    }

    @Test
    fun `moved puts an item at its new place`() {
        assertEquals(listOf("b", "c", "a"), listOf("a", "b", "c").moved(0, 2))
        assertEquals(listOf("c", "a", "b"), listOf("a", "b", "c").moved(2, 0))
        assertEquals(listOf("a", "b", "c"), listOf("a", "b", "c").moved(1, 1))
    }

    @Test
    fun `a row is dropped after what's above it, whatever began to play or was queued meanwhile`() {
        assertEquals(2, dropPlace(listOf(2, 3, 1, 4), listOf(1, 2, 3, 4), 1))
        assertEquals(0, dropPlace(listOf(4, 1, 2), listOf(1, 2, 4), 4))
        // 1 began to play while 2 was dragged to the end, or 3 to the middle.
        assertEquals(2, dropPlace(listOf(1, 3, 4, 2), listOf(2, 3, 4), 2))
        assertEquals(0, dropPlace(listOf(1, 3, 2), listOf(2, 3), 3))
        // 9 was queued next.
        assertEquals(2, dropPlace(listOf(1, 3, 2), listOf(9, 1, 2, 3), 3))
        // The one dragged began to play.
        assertEquals(-1, dropPlace(listOf(1, 3, 2), listOf(1, 2), 3))
    }

    @Test
    fun `a saved place is the list's, not up next's`() {
        assertEquals(2, listPlaceOf(2, 5, next = 3, before = 1))
        assertEquals(3, listPlaceOf(7, 5, next = 3, before = 2))
        assertEquals(4, listPlaceOf(7, 5, next = -1, before = 4))
    }

    private companion object {
        const val FLING = 1000f
    }
}
