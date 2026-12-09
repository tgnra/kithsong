/* The first run: before there's a library, a dialog over the main window asks where it should
 * live, the same steps as Windows' first_run.c. The suggestion is Kithsong Library in the
 * user's Music folder, or in Kithsong's own storage for a Flatpak that can't use that (see
 * library_folder.h). A chosen folder may have things in it already (the Music folder itself,
 * say): Start looks through it on a thread, with a spinner, and asks first how many files will
 * be imported where they are and how many moved to Other Files, naming a few of each. Nothing
 * is made on disk before the dialog has gone. Closing the dialog quits, as nothing can go on
 * without a library.
 *
 * Needs libadwaita 1.5 (AdwDialog).
 */
#ifndef KITHSONG_FIRST_RUN_H
#define KITHSONG_FIRST_RUN_H

#include <adwaita.h>

#include "kithcore/kithcore.h"

/* Called once the dialog has gone, with the folder chosen; NULL if the user closed it. Nothing
 * has been made on disk yet. The folder is empty, doesn't exist yet or already holds a
 * library, and scan is NULL; or it has files in it, and scan (the receiver's, to free with
 * mc_music_scan_free()) is what the user agreed to: its music imported where it is and its
 * other files moved to MC_OTHER_FILES_DIR once the library is made there. */
typedef void (*first_run_done_fn)(void *user, const char *dir, mc_music_scan *scan);

/* Shows the dialog over parent (the main window). */
void first_run_present(GtkWidget *parent, first_run_done_fn done, void *user);

#endif
