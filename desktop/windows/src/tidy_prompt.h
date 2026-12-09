/* Music the library doesn't know, found in the library folder (kithcore/library_tidy.h): the
 * tidy service runs while a library is open (from start_sync() to stop_sync() in main.c), and
 * when it finds such music this asks "Import N releases in the library folder?" (the Linux
 * counterpart is desktop/linux/src/tidy_prompt.c). Import starts an import of those files,
 * which moves them into place; Not Now leaves them, to be asked about again later. Not for
 * the demo library. UI thread only. */
#ifndef KITHSONG_TIDY_PROMPT_H
#define KITHSONG_TIDY_PROMPT_H

#include <windows.h>

#include "kithcore/kithcore.h"

/* Posted to the main window with an offer in lParam, for tidy_prompt_receive(). */
#define WM_APP_TIDY (WM_APP + 12)

/* Starts the service on lib, posting its offers to wnd. */
void tidy_prompt_start(HWND wnd, mc_library *lib, const char *config_dir);
void tidy_prompt_stop(void);

/* WM_APP_TIDY: asks, and on Import calls import(paths, count), which starts the import or
 * says why it can't. */
void tidy_prompt_receive(LPARAM lp, BOOL (*import)(const char *const *paths, int count));

#endif
