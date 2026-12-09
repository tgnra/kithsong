#include "add_to_playlist.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "playlist_dialogs.h"
#include "prompt_dialog.h"
#include "wstr.h"

/* A menu item's text for name: & doubled, so it isn't taken for an accelerator. */
static wchar_t *menu_text(const char *name) {
  if (!name || !*name) name = mc_str(MC_STR_UNTITLED);
  int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, NULL, 0);
  wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
  wchar_t *out = w ? malloc((size_t)n * 2 * sizeof *out) : NULL;
  if (out) {
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, n);
    wchar_t *o = out;
    for (const wchar_t *p = w; *p; p++) {
      if (*p == L'&') *o++ = L'&';
      *o++ = *p;
    }
    *o = L'\0';
  }
  free(w);
  return out;
}

HMENU add_to_playlist_menu(mc_library *lib, UINT first_id, UINT new_id, mc_playlist_list **lists) {
  *lists = NULL;
  HMENU menu = CreatePopupMenu();
  if (!menu) return NULL;
  if (lib && mc_library_list_playlists(lib, 0, lists) == MC_OK && (*lists)->count) {
    for (int i = 0; i < (*lists)->count; i++) {
      wchar_t *text = menu_text((*lists)->items[i].name);
      if (text) AppendMenuW(menu, MF_STRING, first_id + (UINT)i, text);
      free(text);
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
  }
  AppendMenuW(menu, MF_STRING | (lib ? 0 : MF_GRAYED), new_id, mc_wstr_mnemonic(MC_STR_NEW_PLAYLIST_MENU));
  return menu;
}

BOOL add_to_playlist(HWND owner, mc_library *lib, const char *track_uid, BOOL here, const char *playlist_uid) {
  if (!lib || !track_uid || !*track_uid) return FALSE;
  char uid[MC_UID_STRLEN], track[MC_UID_STRLEN];
  BOOL created = FALSE;
  if (!playlist_uid) {
    if (!playlist_create_dialog(owner, lib, here, uid)) return FALSE;
    playlist_uid = uid;
    created = TRUE;
  } else { /* asks before adding it again */
    /* Copies: the question's message loop repaints the window, which may reload what they're in. */
    if (strlen(track_uid) >= sizeof track || strlen(playlist_uid) >= sizeof uid) return FALSE;
    strcpy(track, track_uid);
    strcpy(uid, playlist_uid);
    track_uid = track;
    playlist_uid = uid;
    mc_track_list *tracks = NULL;
    if (mc_library_list_playlist_tracks(lib, playlist_uid, &tracks) != MC_OK) {
      message_dialog(owner, mc_wstr(MC_STR_ADD_TO_PLAYLIST), mc_wstr(MC_STR_PLAYLIST_ADD_FAILED), MB_ICONERROR);
      return FALSE;
    }
    BOOL there = FALSE;
    for (int i = 0; tracks && i < tracks->count && !there; i++) there = !strcmp(tracks->items[i].uid, track_uid);
    mc_track_list_free(tracks);
    if (there && !confirm_dialog(owner, mc_wstr(MC_STR_PLAYLIST_DUPLICATE_TITLE), mc_wstr(MC_STR_PLAYLIST_DUPLICATE_TEXT),
                                 MB_ICONQUESTION, mc_wstr_mnemonic(MC_STR_ADD_ANYWAY), mc_wstr_mnemonic(MC_STR_CANCEL),
                                 TRUE))
      return FALSE;
  }
  if (mc_playlist_append(lib, playlist_uid, track_uid, NULL) != MC_OK) {
    message_dialog(owner, mc_wstr(MC_STR_ADD_TO_PLAYLIST), mc_wstr(MC_STR_PLAYLIST_ADD_FAILED), MB_ICONERROR);
    return created;
  }
  return TRUE;
}

BOOL add_to_playlist_tracks(HWND owner, mc_library *lib, const char *const *track_uids, int count, BOOL here,
                            const char *playlist_uid) {
  if (!lib || !track_uids || count < 1) return FALSE;
  if (count == 1) return add_to_playlist(owner, lib, track_uids[0], here, playlist_uid);
  /* Copies: the dialogs' message loops repaint the window, which may reload what they're in. */
  char uid[MC_UID_STRLEN];
  char (*tracks)[MC_UID_STRLEN] = malloc((size_t)count * sizeof *tracks);
  if (!tracks) return FALSE;
  for (int i = 0; i < count; i++) snprintf(tracks[i], MC_UID_STRLEN, "%s", track_uids[i]);
  BOOL created = FALSE;
  if (!playlist_uid) {
    if (!playlist_create_dialog(owner, lib, here, uid)) {
      free(tracks);
      return FALSE;
    }
    created = TRUE;
  } else { /* asks the once, if any is there already */
    snprintf(uid, sizeof uid, "%s", playlist_uid);
    mc_track_list *list = NULL;
    if (mc_library_list_playlist_tracks(lib, uid, &list) != MC_OK) {
      message_dialog(owner, mc_wstr(MC_STR_ADD_TO_PLAYLIST), mc_wstr(MC_STR_PLAYLIST_ADD_FAILED), MB_ICONERROR);
      free(tracks);
      return FALSE;
    }
    BOOL there = FALSE;
    for (int i = 0; list && i < list->count && !there; i++)
      for (int k = 0; k < count && !there; k++) there = !strcmp(list->items[i].uid, tracks[k]);
    mc_track_list_free(list);
    if (there && !confirm_dialog(owner, mc_wstr(MC_STR_PLAYLIST_DUPLICATE_TITLE), mc_wstr(MC_STR_PLAYLIST_DUPLICATE_TEXT),
                                 MB_ICONQUESTION, mc_wstr_mnemonic(MC_STR_ADD_ANYWAY), mc_wstr_mnemonic(MC_STR_CANCEL),
                                 TRUE)) {
      free(tracks);
      return FALSE;
    }
  }
  BOOL added = FALSE;
  for (int i = 0; i < count; i++) {
    if (mc_playlist_append(lib, uid, tracks[i], NULL) != MC_OK) {
      message_dialog(owner, mc_wstr(MC_STR_ADD_TO_PLAYLIST), mc_wstr(MC_STR_PLAYLIST_ADD_FAILED), MB_ICONERROR);
      break;
    }
    added = TRUE;
  }
  free(tracks);
  return added || created;
}

HMENU add_to_album_group_menu(mc_library *lib, UINT first_id, UINT new_id, mc_album_group_list **groups) {
  *groups = NULL;
  HMENU menu = CreatePopupMenu();
  if (!menu) return NULL;
  if (lib && mc_library_list_album_groups(lib, 0, groups) == MC_OK && (*groups)->count) {
    for (int i = 0; i < (*groups)->count; i++) {
      wchar_t *text = menu_text((*groups)->items[i].name);
      if (text) AppendMenuW(menu, MF_STRING, first_id + (UINT)i, text);
      free(text);
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
  }
  AppendMenuW(menu, MF_STRING | (lib ? 0 : MF_GRAYED), new_id, mc_wstr_mnemonic(MC_STR_NEW_ALBUM_GROUP_MENU));
  return menu;
}

BOOL add_to_album_group(HWND owner, mc_library *lib, const char *album_uid, const char *group_uid) {
  if (!lib || !album_uid || !*album_uid) return FALSE;
  char uid[MC_UID_STRLEN];
  BOOL created = FALSE;
  if (!group_uid) {
    if (!album_group_create_dialog(owner, lib, uid)) return FALSE;
    group_uid = uid;
    created = TRUE;
  }
  if (mc_album_group_add(lib, group_uid, album_uid) != MC_OK) {
    message_dialog(owner, mc_wstr(MC_STR_ADD_TO_ALBUM_GROUP), mc_wstr(MC_STR_ALBUM_GROUP_ADD_FAILED), MB_ICONERROR);
    return created;
  }
  return TRUE;
}
