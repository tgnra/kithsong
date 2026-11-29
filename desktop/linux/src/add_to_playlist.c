#include "add_to_playlist.h"

#include <string.h>

#if !ADW_CHECK_VERSION(1, 5, 0)
#error "add_to_playlist.c needs libadwaita 1.5 or later (AdwDialog)"
#endif

/* Owned by the dialog: freed with it. */
typedef struct picker {
  mc_library *lib;
  char track_uid[MC_UID_STRLEN];
  void (*changed)(void *user);
  void *user;
  GtkWidget *dialog, *toasts, *name, *list;
} picker;

static void toast(picker *p, const char *text) {
  adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(p->toasts), adw_toast_new(text));
}

/* Lists the playlists, focusing the one with uid focus (or none for NULL). */
static void fill(picker *p, const char *focus) {
  gtk_list_box_remove_all(GTK_LIST_BOX(p->list));
  mc_playlist_list *lists = NULL;
  if (mc_library_list_playlists(p->lib, 0, &lists) != MC_OK) {
    toast(p, mc_str(MC_STR_LINUX_PLAYLISTS_LIST_FAILED));
    return;
  }
  for (int i = 0; i < lists->count; i++) {
    const mc_playlist_info *info = &lists->items[i];
    GtkWidget *row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), info->name);
    char count[64];
    mc_format(count, sizeof count, mc_str_plural(MC_STR_TRACKS, info->track_count), MC_D(info->track_count));
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), count);
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
    g_object_set_data_full(G_OBJECT(row), "uid", g_strdup(info->uid), g_free);
    gtk_list_box_append(GTK_LIST_BOX(p->list), row);
    if (focus && !strcmp(info->uid, focus)) adw_dialog_set_focus(ADW_DIALOG(p->dialog), row);
  }
  mc_playlist_list_free(lists);
}

static void on_create(AdwEntryRow *entry, gpointer data) {
  picker *p = data;
  char *name = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(entry))));
  char uid[MC_UID_STRLEN];
  if (*name && mc_playlist_create(p->lib, name, uid) == MC_OK) {
    gtk_editable_set_text(GTK_EDITABLE(entry), "");
    fill(p, uid);
    if (p->changed) p->changed(p->user);
  } else if (*name) {
    toast(p, mc_str(MC_STR_PLAYLIST_CREATE_FAILED));
  }
  g_free(name);
}

/* An add waiting on "Already in playlist". */
typedef struct pending_add {
  mc_library *lib;
  char playlist_uid[MC_UID_STRLEN], track_uid[MC_UID_STRLEN];
  void (*done)(void *user, add_result result);
  void *user;
} pending_add;

static add_result append(mc_library *lib, const char *playlist_uid, const char *track_uid) {
  if (mc_playlist_append(lib, playlist_uid, track_uid, NULL) != MC_OK) return ADD_FAILED;
  mc_library_record_opened(lib, MC_RECENT_PLAYLIST, playlist_uid); /* changed: first in the recents */
  return ADD_DONE;
}

static void finish(pending_add *a, add_result result) {
  if (a->done) a->done(a->user, result);
  g_free(a);
}

static void on_duplicate_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
  (void)dialog;
  pending_add *a = data;
  finish(a, strcmp(response, "add") ? ADD_CANCELLED : append(a->lib, a->playlist_uid, a->track_uid));
}

void add_to_playlist_append(GtkWidget *parent, mc_library *lib, const char *playlist_uid, const char *track_uid,
                            void (*done)(void *user, add_result result), void *user) {
  if (!lib || !playlist_uid || !track_uid || strlen(playlist_uid) >= MC_UID_STRLEN ||
      strlen(track_uid) >= MC_UID_STRLEN) {
    if (done) done(user, ADD_FAILED);
    return;
  }
  mc_track_list *tracks = NULL;
  if (mc_library_list_playlist_tracks(lib, playlist_uid, &tracks) != MC_OK) {
    if (done) done(user, ADD_FAILED);
    return;
  }
  gboolean there = FALSE;
  for (int i = 0; tracks && i < tracks->count && !there; i++) there = !strcmp(tracks->items[i].uid, track_uid);
  mc_track_list_free(tracks);
  if (!there) {
    add_result result = append(lib, playlist_uid, track_uid);
    if (done) done(user, result);
    return;
  }

  pending_add *a = g_new0(pending_add, 1);
  a->lib = lib;
  strcpy(a->playlist_uid, playlist_uid);
  strcpy(a->track_uid, track_uid);
  a->done = done;
  a->user = user;
  AdwDialog *alert = adw_alert_dialog_new(mc_str(MC_STR_PLAYLIST_DUPLICATE_TITLE), mc_str(MC_STR_PLAYLIST_DUPLICATE_TEXT));
  adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(alert), "cancel", mc_str_mnemonic(MC_STR_CANCEL), "add",
                                 mc_str_mnemonic(MC_STR_ADD_ANYWAY), NULL);
  adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(alert), "add", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(alert), "cancel");
  adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(alert), "cancel");
  g_signal_connect(alert, "response", G_CALLBACK(on_duplicate_response), a);
  adw_dialog_present(alert, parent);
}

/* The picker is held (a ref on its dialog) while its add is asked about. */
static void on_picker_added(void *user, add_result result) {
  picker *p = user;
  if (result == ADD_FAILED) {
    toast(p, mc_str(MC_STR_PLAYLIST_ADD_FAILED));
  } else if (result == ADD_DONE) {
    /* Close first: changed reloads the window behind. */
    adw_dialog_close(ADW_DIALOG(p->dialog));
    if (p->changed) p->changed(p->user);
  }
  g_object_unref(p->dialog);
}

static void on_playlist_activated(GtkListBox *list, GtkListBoxRow *row, gpointer data) {
  (void)list;
  picker *p = data;
  const char *uid = g_object_get_data(G_OBJECT(row), "uid");
  if (!uid) {
    toast(p, mc_str(MC_STR_PLAYLIST_ADD_FAILED));
    return;
  }
  g_object_ref(p->dialog);
  add_to_playlist_append(p->dialog, p->lib, uid, p->track_uid, on_picker_added, p);
}

void add_to_playlist_present(GtkWidget *parent, mc_library *lib, const char *track_uid, gboolean here,
                             void (*changed)(void *user), void *user) {
  if (!lib || !track_uid || strlen(track_uid) >= MC_UID_STRLEN) return;
  picker *p = g_new0(picker, 1);
  p->lib = lib;
  strcpy(p->track_uid, track_uid);
  p->changed = changed;
  p->user = user;

  p->dialog = GTK_WIDGET(adw_dialog_new());
  g_object_set_data_full(G_OBJECT(p->dialog), "add-to-playlist", p, g_free);
  adw_dialog_set_title(ADW_DIALOG(p->dialog), mc_str(MC_STR_ADD_TO_PLAYLIST));
  adw_dialog_set_content_width(ADW_DIALOG(p->dialog), 360);
  adw_dialog_set_content_height(ADW_DIALOG(p->dialog), 460);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);
  gtk_widget_set_margin_top(box, 6);
  gtk_widget_set_margin_bottom(box, 12);

  GtkWidget *create = gtk_list_box_new();
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(create), GTK_SELECTION_NONE);
  gtk_widget_add_css_class(create, "boxed-list");
  p->name = adw_entry_row_new();
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(p->name), mc_str(MC_STR_NEW_PLAYLIST));
  adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(p->name), TRUE);
  g_signal_connect(p->name, "apply", G_CALLBACK(on_create), p);
  gtk_list_box_append(GTK_LIST_BOX(create), p->name);
  if (here) {
    gtk_box_append(GTK_BOX(box), create);
  } else {
    /* Added to a new playlist, it'd be hidden from the Playlists page at once: say so. */
    GtkWidget *group = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_append(GTK_BOX(group), create);
    GtkWidget *note = gtk_label_new(mc_str(MC_STR_NEW_PLAYLIST_TRACK_AWAY));
    gtk_label_set_wrap(GTK_LABEL(note), TRUE);
    gtk_label_set_xalign(GTK_LABEL(note), 0);
    gtk_widget_add_css_class(note, "dim-label");
    gtk_widget_add_css_class(note, "caption");
    gtk_box_append(GTK_BOX(group), note);
    gtk_box_append(GTK_BOX(box), group);
  }

  p->list = gtk_list_box_new();
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(p->list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class(p->list, "boxed-list");
  gtk_widget_set_valign(p->list, GTK_ALIGN_START);
  GtkWidget *none = gtk_label_new(mc_str(MC_STR_NO_PLAYLISTS_TITLE));
  gtk_widget_add_css_class(none, "dim-label");
  gtk_widget_set_margin_top(none, 12);
  gtk_widget_set_margin_bottom(none, 12);
  gtk_list_box_set_placeholder(GTK_LIST_BOX(p->list), none);
  g_signal_connect(p->list, "row-activated", G_CALLBACK(on_playlist_activated), p);
  gtk_box_append(GTK_BOX(box), p->list);

  GtkWidget *scroller = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), box);
  p->toasts = adw_toast_overlay_new();
  adw_toast_overlay_set_child(ADW_TOAST_OVERLAY(p->toasts), scroller);

  GtkWidget *toolbar = adw_toolbar_view_new();
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), p->toasts);
  adw_dialog_set_child(ADW_DIALOG(p->dialog), toolbar);

  fill(p, NULL);
  adw_dialog_present(ADW_DIALOG(p->dialog), parent);
}
