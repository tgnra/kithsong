#include "tidy_prompt.h"

#include <stdlib.h>
#include <string.h>

#include "prompt_dialog.h"
#include "wstr.h"

static struct {
  HWND wnd;
  mc_tidy *tidy;
  UINT gen;  /* which start an offer came from: one from a stopped service is dropped */
  BOOL asking;
} g;

typedef struct offer {
  UINT gen;
  int releases;
  int count;
  char **paths;
} offer;

static void offer_free(offer *o) {
  for (int i = 0; i < o->count; i++) free(o->paths[i]);
  free(o->paths);
  free(o);
}

static char *dup_str(const char *s) {
  size_t n = strlen(s) + 1;
  char *d = malloc(n);
  if (d) memcpy(d, s, n);
  return d;
}

/* On the service's thread. */
static void on_music(void *user, const mc_music_scan *found) {
  offer *o = calloc(1, sizeof *o);
  if (!o) return;
  o->gen = (UINT)(UINT_PTR)user;
  o->releases = found->release_count;
  o->paths = calloc((size_t)found->music_count + 1, sizeof *o->paths);
  for (int i = 0; o->paths && i < found->music_count; i++)
    if ((o->paths[o->count] = dup_str(found->music[i]))) o->count++;
  if (!o->paths || !PostMessageW(g.wnd, WM_APP_TIDY, 0, (LPARAM)o)) offer_free(o);
}

void tidy_prompt_start(HWND wnd, mc_library *lib, const char *config_dir) {
  tidy_prompt_stop();
  if (!lib || mc_library_is_stress(lib)) return;
  g.wnd = wnd;
  g.gen++;
  if (mc_tidy_start(mc_library_dir(lib), config_dir, on_music, (void *)(UINT_PTR)g.gen, &g.tidy) != MC_OK)
    g.tidy = NULL;
}

void tidy_prompt_stop(void) {
  g.gen++; /* offers on their way are dropped */
  mc_tidy_stop(g.tidy);
  g.tidy = NULL;
}

void tidy_prompt_receive(LPARAM lp, BOOL (*import)(const char *const *paths, int count)) {
  offer *o = (offer *)lp;
  if (!o) return;
  if (o->gen != g.gen || !g.tidy || g.asking) {
    offer_free(o);
    return;
  }
  wchar_t title[256], text[1024];
  mc_wformat(title, 256, mc_str_plural(MC_STR_LIBRARY_MUSIC_TITLE, o->releases), MC_D(o->releases));
  mc_wformat(text, 1024, mc_str_plural(MC_STR_LIBRARY_MUSIC_TEXT, o->count), MC_D(o->count));
  prompt_dialog p = {0};
  p.caption = mc_wstr(MC_STR_APP_NAME);
  p.icon = MB_ICONQUESTION;
  p.heading = title;
  p.text = text;
  p.ok = mc_wstr_mnemonic(MC_STR_IMPORT_BUTTON);
  p.cancel = mc_wstr_mnemonic(MC_STR_LIBRARY_MUSIC_LATER);
  g.asking = TRUE;
  UINT gen = o->gen;
  INT_PTR answer = prompt_dialog_show(g.wnd, &p);
  g.asking = FALSE;
  /* The library may have changed while the question was up. */
  if (gen == g.gen && g.tidy) {
    /* An import that couldn't start (another still open) says why; this music isn't
     * declined, so it's asked about again once that one has let go of the folder. */
    BOOL yes = answer == IDOK;
    if (yes) import((const char *const *)o->paths, o->count);
    mc_tidy_answered(g.tidy, yes);
  }
  offer_free(o);
}
