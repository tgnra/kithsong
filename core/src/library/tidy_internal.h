/* The parts of the tidy service (kithcore/library_tidy.h) the sweep uses. */
#ifndef MC_LIBRARY_TIDY_INTERNAL_H
#define MC_LIBRARY_TIDY_INTERNAL_H

#include "kithcore/library_tidy.h"

/* Whether name, a file or folder name folded as mc_path_key() folds it, is MC_OTHER_FILES_DIR. */
int mc_tidy_is_other_files(const char *name);

/* A sweep after a sync session or import found music (found, the caller's still): the tidy
 * service on dir, if one is running, offers it, even what the user declined before. */
void mc_tidy_note_sweep(const char *dir, const mc_music_scan *found);

/* Tests only: how long after starting the service first sweeps, and MC_TIDY_QUIET_MS. Set
 * before mc_tidy_start(). */
#include <stdint.h>
extern uint32_t mc_tidy_start_delay_ms;
extern uint32_t mc_tidy_quiet_ms;

#endif
