#include "first_run.h"

#include <string.h>

#include "brand_backdrop.h"
#include "library_folder.h"
#include "kithcore/kithcore.h"
#include "kithcore/source_run.h"

#if !ADW_CHECK_VERSION(1, 5, 0)
#error "first_run.c needs libadwaita 1.5 or later (AdwDialog)"
#endif

enum {
  WIDTH = 520,
  HEIGHT = 640, /* the logo, the text and the rows with a chosen folder, without scrolling */
};

/* Owned by the dialog: freed with it. */
typedef struct first_run {
  first_run_done_fn done;
  void *user;
  GtkWidget *dialog;
  GtkWidget *suggested_row, *chosen_row;
  GtkWidget *suggested_check, *chosen_check;
  GtkWidget *start;
  GtkWidget *scanning; /* a spinner and "Looking through…", while Start looks through a folder */
  GtkWidget *scanning_label;
  char *music;     /* the user's Music folder */
  char *suggested; /* Kithsong Library in it, or in Kithsong's own storage if that won't do */
  char *chosen;    /* the folder the user chose, once there is one */
  char *result;    /* what Start picked */
  mc_music_scan *scan; /* what's in it to import and move, when it has files */
  GCancellable *cancel; /* the look through it, while it runs */
} first_run;

static void first_run_free(gpointer data) {
  first_run *f = data;
  g_free(f->music);
  g_free(f->suggested);
  g_free(f->chosen);
  g_free(f->result);
  mc_music_scan_free(f->scan);
  if (f->cancel) g_object_unref(f->cancel);
  g_free(f);
}

static void update_start(first_run *f) {
  gtk_widget_set_sensitive(f->start, !f->cancel && (gtk_check_button_get_active(GTK_CHECK_BUTTON(f->suggested_check)) ||
                                                    gtk_check_button_get_active(GTK_CHECK_BUTTON(f->chosen_check))));
}

static void on_picked(GtkCheckButton *check, GParamSpec *pspec, gpointer data) {
  (void)check;
  (void)pspec;
  update_start(data);
}

/* A folder that passed the check: its row, picked. */
static void use_folder(first_run *f, const char *lib) {
  if (!strcmp(lib, f->suggested) && gtk_widget_get_visible(f->suggested_row)) { /* the suggestion after all */
    gtk_check_button_set_active(GTK_CHECK_BUTTON(f->suggested_check), TRUE);
    return;
  }
  g_free(f->chosen);
  f->chosen = g_strdup(lib);
  adw_action_row_set_subtitle(ADW_ACTION_ROW(f->chosen_row), lib);
  gtk_widget_set_visible(f->chosen_row, TRUE);
  gtk_check_button_set_active(GTK_CHECK_BUTTON(f->chosen_check), TRUE);
}

static void on_choose(AdwActionRow *row, gpointer data);

static void on_explained(gpointer data, library_folder_answer answer, const char *own) {
  GtkWidget *dialog = data; /* referenced while the alert is up */
  first_run *f = g_object_get_data(G_OBJECT(dialog), "first-run");
  if (answer == LIBRARY_FOLDER_AGAIN) on_choose(NULL, f);
  else if (answer == LIBRARY_FOLDER_OWN) use_folder(f, own);
  g_object_unref(dialog);
}

/* The picker's answer: the folder's row, picked, or why it won't do. */
static void on_folder_chosen(GObject *source, GAsyncResult *result, gpointer data) {
  GtkWidget *dialog = data; /* referenced while choosing */
  first_run *f = g_object_get_data(G_OBJECT(dialog), "first-run");
  GFile *file = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, NULL);
  char *dir = file ? g_file_get_path(file) : NULL;
  if (file) g_object_unref(file);
  /* A folder with things in it will do: Start says what happens to them. */
  mc_folder_problem problem = dir ? library_folder_check(dir, MC_FOLDER_USE_ANY) : MC_FOLDER_OK;
  if (dir && problem != MC_FOLDER_OK)
    library_folder_explain(dialog, NULL, NULL, problem, dir, MC_FOLDER_USE_ANY, NULL, on_explained,
                           g_object_ref(dialog));
  else if (dir)
    use_folder(f, dir);
  g_free(dir);
  g_object_unref(dialog);
}

static void on_choose(AdwActionRow *row, gpointer data) {
  (void)row;
  first_run *f = data;
  GtkFileDialog *chooser = gtk_file_dialog_new();
  gtk_file_dialog_set_title(chooser, mc_str(MC_STR_LIBRARY_FOLDER_CHOOSE));
  library_folder_start_in(chooser, f->chosen ? f->chosen : f->music);
  GtkRoot *root = gtk_widget_get_root(f->dialog);
  gtk_file_dialog_select_folder(chooser, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, on_folder_chosen,
                                g_object_ref(f->dialog));
  g_object_unref(chooser);
}

/* --- A folder with files in it --- */

/* Up to LISTED of paths' names, relative to dir, one a line, and "and N more". */
enum { LISTED = 5 };

static void add_list(GString *text, const char *dir, char *const *paths, int count) {
  size_t skip = strlen(dir);
  for (int i = 0; i < count && i < LISTED; i++) {
    const char *rel = paths[i];
    if (!strncmp(rel, dir, skip) && (rel[skip] == '/' || rel[skip] == '\\')) rel += skip + 1;
    g_string_append_printf(text, "\n%s", rel);
  }
  if (count > LISTED) {
    char *more = mc_format_alloc(mc_str_plural(MC_STR_FIRST_RUN_AND_MORE, count - LISTED), MC_D(count - LISTED));
    g_string_append_printf(text, "\n%s", more ? more : "");
    mc_free(more);
  }
}

static void set_scanning(first_run *f, gboolean on) {
  gtk_widget_set_visible(f->scanning, on);
  if (!on && f->cancel) g_clear_object(&f->cancel);
  update_start(f);
}

static void on_confirmed(AdwAlertDialog *alert, const char *response, gpointer data) {
  (void)alert;
  first_run *f = data;
  if (!g_strcmp0(response, "use")) {
    adw_dialog_force_close(ADW_DIALOG(f->dialog)); /* on_closed passes the scan on */
    return;
  }
  g_clear_pointer(&f->result, g_free);
  mc_music_scan_free(f->scan);
  f->scan = NULL;
}

static void confirm(first_run *f) {
  const mc_music_scan *s = f->scan;
  GString *text = g_string_new(NULL);
  if (s->music_count) {
    char *head = mc_format_alloc(mc_str_plural(MC_STR_FIRST_RUN_WILL_IMPORT, s->music_count), MC_D(s->music_count));
    g_string_append(text, head ? head : "");
    mc_free(head);
    add_list(text, f->result, s->music, s->music_count);
  }
  if (s->other_count) {
    char *head = mc_format_alloc(mc_str_plural(MC_STR_FIRST_RUN_WILL_MOVE, s->other_count), MC_D(s->other_count));
    g_string_append_printf(text, "%s%s", text->len ? "\n\n" : "", head ? head : "");
    mc_free(head);
    add_list(text, f->result, s->others, s->other_count);
  }
  AdwDialog *alert = adw_alert_dialog_new(mc_str(MC_STR_FIRST_RUN_CONFIRM_TITLE), text->str);
  g_string_free(text, TRUE);
  AdwAlertDialog *a = ADW_ALERT_DIALOG(alert);
  adw_alert_dialog_add_response(a, "cancel", mc_str_mnemonic(MC_STR_CANCEL));
  adw_alert_dialog_add_response(a, "use", mc_str_mnemonic(MC_STR_FIRST_RUN_USE_FOLDER));
  adw_alert_dialog_set_response_appearance(a, "use", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response(a, "use");
  adw_alert_dialog_set_close_response(a, "cancel");
  g_signal_connect(alert, "response", G_CALLBACK(on_confirmed), f);
  adw_dialog_present(alert, f->dialog);
}

typedef struct scan_job {
  char *dir;
  GCancellable *cancel;
  mc_music_scan *scan;
  mc_status status;
} scan_job;

static void scan_job_free(gpointer data) {
  scan_job *j = data;
  g_free(j->dir);
  g_object_unref(j->cancel);
  mc_music_scan_free(j->scan);
  g_free(j);
}

static int scan_progress(void *user, int seen) {
  (void)seen;
  return g_cancellable_is_cancelled(user);
}

static void scan_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
  (void)task;
  (void)source;
  (void)cancel;
  scan_job *j = data;
  j->status = mc_folder_scan(j->dir, scan_progress, j->cancel, &j->scan);
}

static void scan_done(GObject *source, GAsyncResult *result, gpointer data) {
  (void)source;
  GtkWidget *dialog = data; /* referenced while looking */
  first_run *f = g_object_get_data(G_OBJECT(dialog), "first-run");
  scan_job *j = g_task_get_task_data(G_TASK(result));
  gboolean live = f->cancel == j->cancel && !g_cancellable_is_cancelled(j->cancel);
  if (live) set_scanning(f, FALSE);
  if (!live || !f->result) {
    /* closed meanwhile, or another try started */
  } else if (j->status != MC_OK) {
    char *why = mc_format_alloc(mc_str(MC_STR_FIRST_RUN_SCAN_FAILED), MC_S(f->result), MC_S(mc_status_str(j->status)));
    AdwDialog *alert = adw_alert_dialog_new(mc_str(MC_STR_LINUX_LIBRARY_FOLDER_CANT_TITLE), why ? why : "");
    mc_free(why);
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(alert), "close", mc_str_mnemonic(MC_STR_CLOSE));
    adw_dialog_present(alert, f->dialog);
    g_clear_pointer(&f->result, g_free);
  } else if (!j->scan->music_count && !j->scan->other_count) {
    adw_dialog_force_close(ADW_DIALOG(f->dialog)); /* nothing to import or move after all */
  } else {
    f->scan = j->scan;
    j->scan = NULL;
    confirm(f);
  }
  g_object_unref(dialog);
}

static void on_start(GtkButton *button, gpointer data) {
  (void)button;
  first_run *f = data;
  gboolean suggested = gtk_check_button_get_active(GTK_CHECK_BUTTON(f->suggested_check));
  g_free(f->result);
  f->result = g_strdup(suggested ? f->suggested : f->chosen);
  /* Empty, missing, or a library already: nothing to ask, and nothing's made until the
   * library opens. */
  if (mc_folder_fits_library(f->result)) {
    adw_dialog_force_close(ADW_DIALOG(f->dialog));
    return;
  }
  char *label = mc_format_alloc(mc_str(MC_STR_FIRST_RUN_SCANNING), MC_S(f->result));
  gtk_label_set_text(GTK_LABEL(f->scanning_label), label ? label : "");
  mc_free(label);
  f->cancel = g_cancellable_new();
  set_scanning(f, TRUE);
  scan_job *j = g_new0(scan_job, 1);
  j->dir = g_strdup(f->result);
  j->cancel = g_object_ref(f->cancel);
  GTask *task = g_task_new(NULL, NULL, scan_done, g_object_ref(f->dialog));
  g_task_set_task_data(task, j, scan_job_free);
  g_task_run_in_thread(task, scan_thread);
  g_object_unref(task);
}

static void on_closed(AdwDialog *dialog, gpointer data) {
  (void)dialog;
  first_run *f = data;
  if (f->cancel) g_cancellable_cancel(f->cancel); /* closed while looking: nothing is made */
  mc_music_scan *scan = f->cancel ? NULL : f->scan;
  const char *dir = f->cancel ? NULL : f->result;
  if (scan) f->scan = NULL;
  if (f->done) f->done(f->user, dir, scan);
  else mc_music_scan_free(scan);
}

/* A folder's row: its name over its path, with a radio button. Paths aren't markup. */
static GtkWidget *folder_row(first_run *f, enum mc_str_id title, const char *path, GtkWidget **check) {
  GtkWidget *row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), mc_str(title));
  adw_action_row_set_subtitle(ADW_ACTION_ROW(row), path);
  *check = gtk_check_button_new();
  gtk_widget_set_valign(*check, GTK_ALIGN_CENTER);
  gtk_accessible_update_relation(GTK_ACCESSIBLE(*check), GTK_ACCESSIBLE_RELATION_LABELLED_BY, row, NULL, -1);
  g_signal_connect(*check, "notify::active", G_CALLBACK(on_picked), f);
  adw_action_row_add_prefix(ADW_ACTION_ROW(row), *check);
  adw_action_row_set_activatable_widget(ADW_ACTION_ROW(row), *check);
  return row;
}

void first_run_present(GtkWidget *parent, first_run_done_fn done, void *user) {
  first_run *f = g_new0(first_run, 1);
  f->done = done;
  f->user = user;
  f->music = library_folder_music();
  f->suggested = g_build_filename(f->music, mc_str(MC_STR_FIRST_RUN_FOLDER_NAME), NULL);
  /* Never the Music folder itself, nor a folder of that name with other things in it, and
   * nothing in there from a checkout, which only asks if its own library couldn't be made.
   * A Flatpak that can't use it suggests Kithsong's own storage instead. */
  gboolean suggest = !mc_source_run() && library_folder_check(f->suggested, MC_FOLDER_USE_LIBRARY) == MC_FOLDER_OK;
  gboolean own = FALSE;
  if (!suggest && !mc_source_run() && library_folder_sandboxed()) {
    char *dir = library_folder_own();
    own = suggest = library_folder_check(dir, MC_FOLDER_USE_LIBRARY) == MC_FOLDER_OK;
    g_free(own ? f->suggested : dir);
    if (own) f->suggested = dir;
  }

  GtkWidget *list = gtk_list_box_new();
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class(list, "boxed-list");
  f->suggested_row = folder_row(f, own ? MC_STR_LINUX_LIBRARY_FOLDER_OWN : MC_STR_FIRST_RUN_SUGGESTED, f->suggested,
                                &f->suggested_check);
  gtk_list_box_append(GTK_LIST_BOX(list), f->suggested_row);
  gtk_widget_set_visible(f->suggested_row, suggest);
  f->chosen_row = folder_row(f, MC_STR_FIRST_RUN_CHOSEN, "", &f->chosen_check);
  gtk_check_button_set_group(GTK_CHECK_BUTTON(f->chosen_check), GTK_CHECK_BUTTON(f->suggested_check));
  gtk_widget_set_visible(f->chosen_row, FALSE);
  gtk_list_box_append(GTK_LIST_BOX(list), f->chosen_row);
  GtkWidget *choose = adw_action_row_new();
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(choose), mc_str(MC_STR_FIRST_RUN_CHOOSE));
  adw_action_row_add_prefix(ADW_ACTION_ROW(choose), gtk_image_new_from_icon_name("folder-open-symbolic"));
  gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(choose), TRUE);
  g_signal_connect(choose, "activated", G_CALLBACK(on_choose), f);
  gtk_list_box_append(GTK_LIST_BOX(list), choose);

  f->start = gtk_button_new_with_label(mc_str(MC_STR_FIRST_RUN_START));
  gtk_widget_add_css_class(f->start, "pill");
  gtk_widget_add_css_class(f->start, "suggested-action");
  gtk_widget_set_halign(f->start, GTK_ALIGN_CENTER);
  gtk_widget_set_sensitive(f->start, FALSE);
  g_signal_connect(f->start, "clicked", G_CALLBACK(on_start), f);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 24);
  gtk_box_append(GTK_BOX(box), list);
  if (own) {
    GtkWidget *note = gtk_label_new(mc_str(MC_STR_LINUX_LIBRARY_FOLDER_OWN_NOTE));
    gtk_label_set_wrap(GTK_LABEL(note), TRUE);
    gtk_label_set_xalign(GTK_LABEL(note), 0);
    gtk_widget_add_css_class(note, "dim-label");
    gtk_widget_set_margin_top(note, -12); /* with the list, rather than the box's spacing apart */
    gtk_box_append(GTK_BOX(box), note);
  }
  gtk_box_append(GTK_BOX(box), f->start);
  f->scanning = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(f->scanning, GTK_ALIGN_CENTER);
  GtkWidget *spinner = gtk_spinner_new();
  gtk_spinner_start(GTK_SPINNER(spinner));
  gtk_box_append(GTK_BOX(f->scanning), spinner);
  f->scanning_label = gtk_label_new(NULL);
  gtk_label_set_ellipsize(GTK_LABEL(f->scanning_label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_add_css_class(f->scanning_label, "dim-label");
  gtk_box_append(GTK_BOX(f->scanning), f->scanning_label);
  gtk_widget_set_visible(f->scanning, FALSE);
  gtk_box_append(GTK_BOX(box), f->scanning);

  GtkWidget *page = adw_status_page_new();
  gtk_widget_add_css_class(page, "compact");
  adw_status_page_set_paintable(ADW_STATUS_PAGE(page), GDK_PAINTABLE(brand_logo()));
  adw_status_page_set_title(ADW_STATUS_PAGE(page), mc_str(MC_STR_FIRST_RUN_HEADING));
  adw_status_page_set_description(ADW_STATUS_PAGE(page), mc_str(MC_STR_FIRST_RUN_TEXT));
  adw_status_page_set_child(ADW_STATUS_PAGE(page), box);

  GtkWidget *toolbar = adw_toolbar_view_new();
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), page);

  f->dialog = GTK_WIDGET(adw_dialog_new());
  g_object_set_data_full(G_OBJECT(f->dialog), "first-run", f, first_run_free);
  adw_dialog_set_title(ADW_DIALOG(f->dialog), mc_str(MC_STR_WELCOME_TITLE));
  adw_dialog_set_content_width(ADW_DIALOG(f->dialog), WIDTH);
  adw_dialog_set_content_height(ADW_DIALOG(f->dialog), HEIGHT);
  adw_dialog_set_child(ADW_DIALOG(f->dialog), toolbar);
  g_signal_connect(f->dialog, "closed", G_CALLBACK(on_closed), f);
  adw_dialog_set_focus(ADW_DIALOG(f->dialog), f->suggested_row);
  adw_dialog_present(ADW_DIALOG(f->dialog), parent);
}
