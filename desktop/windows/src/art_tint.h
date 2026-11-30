/* The main window's frame (the toolbar and the sidebar column, wherever it shows Mica) tinted
 * with the colours of the cover of what's playing: Linux's art backdrop (art_backdrop.c) laid
 * over Mica. DWM draws Mica from the wallpaper and takes no content of ours, so the tint is a
 * translucent layer drawn where the frame would otherwise be fully transparent: four soft
 * glows, one towards each corner of the window, from mc_art_glows(), so it reads as one
 * gradient across the toolbar and sidebar however they're split into child windows.
 *
 * The glows are toned for the theme (dark or light) so text over them keeps its contrast,
 * and kept translucent so Mica still shows through. Without Mica (Windows 10, or Mica
 * unavailable) the same tint goes over the solid frame colour, which is also what Windows
 * shows in Mica's place while the window is inactive, so both look alike. High contrast gets
 * no tint at all.
 *
 * Colours are found on a thread pool thread and remembered; they fade from one cover's to the
 * next, and out when nothing is shown. Purely decorative: nothing here is seen by UI
 * Automation. UI thread only.
 */
#ifndef KITHSONG_ART_TINT_H
#define KITHSONG_ART_TINT_H

#include <windows.h>

#include "canvas.h"

/* wnd is the main window, in whose client area the tint is laid out. invalidate is called
 * when the tint changes (each step of a fade), to repaint the parts of the frame it shows in:
 * the main window's frame areas and its children over them. */
void art_tint_init(HWND wnd, void (*invalidate)(void));
void art_tint_free(void);

/* The folder of the cover now showing as playing (the now-playing strip's), or NULL for none,
 * which fades the tint out. The same folder again changes nothing. */
void art_tint_set_cover(const wchar_t *cover_dir);
/* That folder's cover file was replaced: its colours are found again. */
void art_tint_art_changed(void);
/* After theme_update() and theme_apply_window(): the colours are toned again, at once. */
void art_tint_theme_changed(void);
/* Whether any tint shows now, e.g. to repaint the frame after a resize, as it's laid out
 * across the whole window. */
BOOL art_tint_shown(void);

/* In place of canvas_clear(c, r, theme.frame, theme.mica ? 0 : 255) for the main window's
 * frame: that, with the tint over it. from is the window whose client coordinates c's are
 * (the main window or one of its descendants). */
void art_tint_clear(canvas *c, const RECT *r, HWND from);
/* In place of canvas_round_corners(c, r, radius, corners, theme.frame, theme.mica ? 0 : 255),
 * where content meets the frame. */
void art_tint_round_corners(canvas *c, const RECT *r, int radius, int corners, HWND from);

#endif
