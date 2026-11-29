/* The Add to Playlist dialog, from a track's right-click menu. For a track with no file here, a
 * note says a playlist of it won't show on the Playlists page until one of its tracks is here.
 *
 * Needs libadwaita 1.5 (AdwDialog).
 */
#ifndef KITHSONG_ADD_TO_PLAYLIST_H
#define KITHSONG_ADD_TO_PLAYLIST_H

#include <adwaita.h>

#include "kithcore/kithcore.h"

/* Shows the dialog over parent (any widget in the main window) for track_uid, which has a
 * file here if here. changed is called whenever the library's playlists change: one is
 * created, or the track is added. */
void add_to_playlist_present(GtkWidget *parent, mc_library *lib, const char *track_uid, gboolean here,
                             void (*changed)(void *user), void *user);

/* How an add_to_playlist_append() came out. */
typedef enum add_result {
  ADD_DONE,      /* added, and the playlist put first in the recents */
  ADD_FAILED,    /* couldn't be added (or checked); nothing was said */
  ADD_CANCELLED, /* it was in the playlist already, and the user chose not to add it again */
} add_result;

/* Adds track_uid to the end of playlist_uid, as every Add to playlist and drop onto a playlist
 * does. If the playlist has it already, first asks over parent whether to add it again. done,
 * if not NULL, is called once with the outcome, then or later. */
void add_to_playlist_append(GtkWidget *parent, mc_library *lib, const char *playlist_uid, const char *track_uid,
                            void (*done)(void *user, add_result result), void *user);

#endif
