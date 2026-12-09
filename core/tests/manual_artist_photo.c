/* Manual check of artists' photos against the real services (MusicBrainz, Wikidata, Commons):
 *   build/<preset>/core/tests/manual_artist_photo [scratch dir] [MusicBrainz artist id]
 * Makes a library with one artist in the scratch dir (default: the temp folder), looks them
 * up (default: Radiohead), and prints the saved photo's path and its credit. Four requests,
 * a second or so apart. Set KITHSONG_TAGGER_TRACE=1 to see them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

#include "art/artist_photo_internal.h"
#include "kithcore/kithcore.h"
#include "library/library_internal.h"
#include "util/platform.h"

#define ARTIST_UID "0192f1e4-7c3a-7b21-9d4e-0000000000aa"

int main(int argc, char **argv) {
  char *tmp = mc_temp_dir();
  const char *scratch = argc > 1 ? argv[1] : tmp;
  const char *mbid = argc > 2 ? argv[2] : "a74b1b7f-71a5-4011-9441-d0b5e4122711";
  if (!scratch || mc_init() != MC_OK) {
    fprintf(stderr, "mc_init failed\n");
    return 1;
  }
  char lib_dir[1024], config[1024];
  snprintf(lib_dir, sizeof lib_dir, "%s%ckithsong-manual-artist-photo", scratch, MC_PATH_SEP);
  snprintf(config, sizeof config, "%s%ckithsong-manual-artist-photo.config", scratch, MC_PATH_SEP);
  mc_remove_tree(lib_dir);
  mc_remove_tree(config);
  mc_library *lib = NULL;
  mc_status st = mc_library_open(lib_dir, &lib);
  if (st == MC_OK) {
    char sql[256];
    snprintf(sql, sizeof sql, "INSERT INTO artists (uid, name, mb_artistid) VALUES ('" ARTIST_UID "', 'X', '%s')",
             mbid);
    if (sqlite3_exec(mc_library_db(lib), sql, NULL, NULL, NULL) != SQLITE_OK) st = MC_ERR_DB;
  }
  if (st == MC_OK) st = ap_fetch_one(lib, config, ARTIST_UID, mbid, NULL, NULL);
  mc_artist_photo_info *info = NULL;
  if (st == MC_OK && (st = mc_artist_photo_get(lib, config, ARTIST_UID, &info)) == MC_OK) {
    char *credit = mc_artist_photo_credit(info);
    printf("Photo: %s\nCredit: %s\nSource: %s\nLicence: %s\n", info->path, credit, info->source_url,
           info->license_url ? info->license_url : "(none given)");
    mc_free(credit);
    mc_artist_photo_info_free(info);
  } else if (st == MC_ERR_NOT_FOUND) {
    printf("No photo for %s\n", mbid);
  } else {
    fprintf(stderr, "Failed: %s\n", mc_status_str(st));
  }
  mc_library_close(lib);
  mc_shutdown();
  free(tmp);
  return st == MC_OK || st == MC_ERR_NOT_FOUND ? 0 : 1;
}
