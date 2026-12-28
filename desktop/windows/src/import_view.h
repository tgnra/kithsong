/* The Import page, beside the sidebar. Clicking an item opens the review dialog. Its track list
 * shows the match's missing tracks and the files no track took (with those of other items from
 * the same folder); Use as Track N on a missing track and a file makes the file that track
 * (mc_import_assign), in review or already imported. While anything waits on MusicBrainz a
 * banner offers Retry MusicBrainz (mc_import_retry_unreachable) and Import Without Tagging
 * (mc_import_skip_tagging).
 */
#ifndef KITHSONG_IMPORT_VIEW_H
#define KITHSONG_IMPORT_VIEW_H

#include <windows.h>
#include <shellapi.h>

#include "kithcore/kithcore.h"

/* Posted to the main window: import events marshalled from the import thread, and a
 * notice that the library changed. */
#define WM_APP_IMPORT (WM_APP + 1)
#define WM_APP_LIBRARY_CHANGED (WM_APP + 2)
/* Posted to the main window when Done is clicked; import_view_confirm_close ends the session. */
#define WM_APP_IMPORT_CLOSE (WM_APP + 3)
/* Sent to the main window when an import session starts (wParam TRUE) or ends (FALSE). A
 * session lasts from the start of an import until Done. */
#define WM_APP_IMPORT_SESSION (WM_APP + 4)

void import_view_create(HWND parent, mc_library *lib);
void import_view_destroy(void);
/* Switches to another library; ends any finished import session first. */
void import_view_set_library(mc_library *lib);
void import_view_set_font(HFONT font);
void import_view_show(BOOL show);
void import_view_layout(int x, int y, int w, int h, UINT dpi);

/* Starts importing the given UTF-8 paths, or adds them to the open session while it's running or
 * has items that need a decision (mc_import_add); one with nothing left to do is replaced.
 * Returns FALSE, after telling the user why, if it couldn't. */
BOOL import_view_start(const char *const *paths, int count);
void import_view_browse(void);
/* For screenshots (--page import, import-review): starts the demo import (kithcore/demo.h)
 * instead, if no session is open. import_view_item_shown() says whether item idx is in the
 * list yet, and import_view_open_review() opens its review dialog (modeless, over the middle
 * of the window). */
BOOL import_view_start_demo(void);
BOOL import_view_item_shown(int idx);
void import_view_open_review(int idx);
/* Handles a WM_DROPFILES; returns TRUE if anything was imported. */
BOOL import_view_drop(HDROP drop);
/* Asks to stop a running import, or to leave out items that need a decision, then ends the
 * session. Returns FALSE if the user wants to keep it. Items already imported stay in the library. */
BOOL import_view_confirm_close(void);

void import_view_on_event(WPARAM wp, LPARAM lp);
/* Returns TRUE if cmd belonged to the import view. */
BOOL import_view_on_command(int id);
BOOL import_view_on_notify(const NMHDR *nm);
/* WM_CONTEXTMENU: an item's menu, to have it keep its existing tags. TRUE if from the list. */
BOOL import_view_on_context_menu(HWND from, LPARAM lp);

#endif
