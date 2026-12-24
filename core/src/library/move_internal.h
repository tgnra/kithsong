/* Test hooks for library_move.c. Tests set them before calling in. In debug builds (no
 * NDEBUG) the environment can set two of them too, for trying the frontends' Move Library
 * on one disk: KITHSONG_TEST_MOVE_COPY=1 sets mc_move_test_no_rename, and
 * KITHSONG_TEST_MOVE_FREE_SPACE=<bytes> sets mc_move_test_free_space. */
#ifndef MC_LIBRARY_MOVE_INTERNAL_H
#define MC_LIBRARY_MOVE_INTERNAL_H

#include <stdint.h>

/* >= 0: the destination's free space, in place of the volume's. */
extern int64_t mc_move_test_free_space;
/* > 0: copying the nth file (from 1) fails, as a full disk or a vanished file would. */
extern int mc_move_test_fail_at;
/* > 0: the nth rename between the folders (from 1) and every one after it fails, as when
 * something opens the library's files as they move. */
extern int mc_move_test_fail_rename;
/* Copy even on the same volume. */
extern int mc_move_test_no_rename;

#endif
