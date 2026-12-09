#include "tidy_prompt.h"

static struct {
  app *a;
  mc_tidy *tidy;
  guint gen;         /* which start an offer came from: one from a stopped service is dropped */
  AdwDialog *dialog; /* the question, while it's up */
} g;

/* What on_music found, taken to the main thread. */
typedef struct offer {
  guint gen;
  int releases;
  GPtrArray *paths; /* char *, owned */
} offer;

static void offer_free(offer *o) {
  g_ptr_array_unref(o->paths);
  g_free(o);
}

static void on_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
  (void)dialog;
  offer *o = data;
  g.dialog = NULL;
  if (o->gen == g.gen && g.tidy) {
    gboolean import = !g_strcmp0(response, "import");
    /* An import still open says so and keeps its session; this music isn't declined, so it's
     * asked about again once that import has let go of the folder. */
    if (import) app_import_paths(g.a, (const char *const *)o->paths->pdata, (int)o->paths->len);
    mc_tidy_answered(g.tidy, import);
  }
  offer_free(o);
}

static gboolean show_offer(gpointer data) {
  offer *o = data;
  if (o->gen != g.gen || !g.tidy || !g.a) {
    offer_free(o);
    return G_SOURCE_REMOVE;
  }
  int files = (int)o->paths->len;
  char *title = mc_format_alloc(mc_str_plural(MC_STR_LIBRARY_MUSIC_TITLE, o->releases), MC_D(o->releases));
  char *text = mc_format_alloc(mc_str_plural(MC_STR_LIBRARY_MUSIC_TEXT, files), MC_D(files));
  AdwDialog *alert = adw_alert_dialog_new(title ? title : "", text ? text : "");
  mc_free(title);
  mc_free(text);
  AdwAlertDialog *a = ADW_ALERT_DIALOG(alert);
  adw_alert_dialog_add_response(a, "later", mc_str_mnemonic(MC_STR_LIBRARY_MUSIC_LATER));
  adw_alert_dialog_add_response(a, "import", mc_str_mnemonic(MC_STR_IMPORT_BUTTON));
  adw_alert_dialog_set_response_appearance(a, "import", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response(a, "import");
  adw_alert_dialog_set_close_response(a, "later");
  g_signal_connect(alert, "response", G_CALLBACK(on_response), o);
  g.dialog = alert;
  adw_dialog_present(alert, GTK_WIDGET(g.a->win));
  return G_SOURCE_REMOVE;
}

/* On the service's thread. */
static void on_music(void *user, const mc_music_scan *found) {
  offer *o = g_new0(offer, 1);
  o->gen = GPOINTER_TO_UINT(user);
  o->releases = found->release_count;
  o->paths = g_ptr_array_new_full((guint)found->music_count, g_free);
  for (int i = 0; i < found->music_count; i++) g_ptr_array_add(o->paths, g_strdup(found->music[i]));
  g_idle_add(show_offer, o);
}

void tidy_prompt_start(app *a) {
  tidy_prompt_stop();
  if (!a->lib || a->demo || mc_library_is_stress(a->lib)) return;
  g.a = a;
  g.gen++;
  if (mc_tidy_start(mc_library_dir(a->lib), a->settings_dir, on_music, GUINT_TO_POINTER(g.gen), &g.tidy) != MC_OK)
    g.tidy = NULL;
}

void tidy_prompt_stop(void) {
  g.gen++; /* offers on their way are dropped */
  if (g.dialog) {
    AdwDialog *dialog = g.dialog;
    g.dialog = NULL;
    adw_dialog_force_close(dialog); /* its response comes from the old service: dropped */
  }
  mc_tidy_stop(g.tidy);
  g.tidy = NULL;
}
