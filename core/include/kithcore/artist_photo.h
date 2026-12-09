/* Artists' photos, from Wikimedia Commons.
 *
 * An artist with a MusicBrainz id (artists.mb_artistid, which tagging fills in) is looked up
 * in three steps, none of which needs an API key: MusicBrainz's page for the artist
 * (inc=url-rels) gives their Wikidata item, whose image (property P18) names a file on
 * Wikimedia Commons, whose imageinfo gives a thumbnail and the file's author and licence.
 * When the artist has no Wikidata item, or it has no image, a Commons file MusicBrainz itself
 * links as the artist's image is taken instead. Artists without a MusicBrainz id are never
 * looked up: a search by name could too easily show somebody else.
 *
 * Photos are this device's own, like the playlists' pictures, and never synced: each device
 * fetches its own, of the artists it has something of. A photo is public, can always be
 * fetched again, and is only ever shown, never part of the library; album covers sync because
 * they're the library's own files, often the user's. They're kept in
 * <config_dir>/MC_ARTIST_PHOTO_DIR/<library uid>/ as <artist uid>.jpg, a square of at most
 * MC_ARTIST_PHOTO_SIZE pixels cut from the photo (the middle across, nearer the top than the
 * bottom down, where faces usually are, as photos of people are mostly upright), and
 * <artist uid>.json beside it: where it came from and the credit its licence asks for. An
 * artist found to have no photo gets a .json too, so they aren't asked about again for
 * MC_ARTIST_PHOTO_RECHECK_DAYS; a network failure leaves nothing, and is tried again later.
 *
 * Commons' photos are mostly CC BY or CC BY-SA, which require the author and licence to be
 * shown with the photo, with a link: frontends show mc_artist_photo_credit() wherever they
 * show the photo big enough to read it (the artist's page), and link it to source_url. */
#ifndef KITHCORE_ARTIST_PHOTO_H
#define KITHCORE_ARTIST_PHOTO_H

#include "kithcore/kithcore.h"
#include "kithcore/library.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The cache folder, in the per-device config folder (as for mc_scrobbler_new()). */
#define MC_ARTIST_PHOTO_DIR "artist-photos"
/* The longest side of a saved photo, in pixels: the biggest views draw an artist's picture
 * at about 200 logical pixels (the phone's artist page), which is 600 at 3x. */
#define MC_ARTIST_PHOTO_SIZE 640
/* How long an artist found to have no photo is left before being looked up again. */
#define MC_ARTIST_PHOTO_RECHECK_DAYS 60

/* artist_uid's photo as saved on this device (a square JPEG), or NULL if there's none (yet).
 * One file test, cheap enough to ask for every artist as a list loads. malloc'd: mc_free(). */
char *mc_artist_photo_path(mc_library *lib, const char *config_dir, const char *artist_uid);

/* Where a photo came from, for the credit its licence asks for. Any field but path and
 * source_url may be NULL when Commons doesn't say. */
typedef struct mc_artist_photo_info {
  char *path;        /* as mc_artist_photo_path() */
  char *author;      /* plain text: "Jane Doe" */
  char *license;     /* short name: "CC BY-SA 4.0", "Public domain" */
  char *license_url; /* the licence's text */
  char *source_url;  /* the file's page on Commons, which has all of the above */
} mc_artist_photo_info;

/* artist_uid's photo with its credit. MC_ERR_NOT_FOUND if there's none (yet). Free with
 * mc_artist_photo_info_free(). */
mc_status mc_artist_photo_get(mc_library *lib, const char *config_dir, const char *artist_uid,
                              mc_artist_photo_info **out);
void mc_artist_photo_info_free(mc_artist_photo_info *info);

/* The credit as one line in the UI language, to show under or beside the photo: "Photo: Jane
 * Doe, CC BY-SA 4.0", or with whichever of the two is known. Never NULL. mc_free() it. */
char *mc_artist_photo_credit(const mc_artist_photo_info *info);

/* --- Fetching --- */

/* A worker thread that fetches the photos of lib's artists who have something on this device
 * and none yet, one artist at a time, in the background. It keeps to MusicBrainz's limit of
 * a request a second (shared with the importer) and makes Wikimedia's requests one at a
 * time. While offline it waits, and tries again a while later or on mc_artist_photos_kick().
 *
 * lib must stay open while it exists, but is only read here: the worker opens its own
 * connection. Unlike most handles, it may be used from any thread. */
typedef struct mc_artist_photos mc_artist_photos;

/* Told on the worker thread that artist_uid's photo has come, or gone (a retry found none),
 * so a frontend reloads what shows it. Return quickly: post it to the UI thread. */
typedef void (*mc_artist_photo_fn)(void *user, const char *artist_uid);

/* Starts the worker, which looks for artists to fetch straight away. changed may be NULL. */
mc_status mc_artist_photos_new(mc_library *lib, const char *config_dir, mc_artist_photo_fn changed,
                               void *user, mc_artist_photos **out);
/* Stops the worker: a request in progress is cut short (within about a second). NULL is a
 * no-op. */
void mc_artist_photos_free(mc_artist_photos *ap);

/* The library has changed (an import, a sync, an artist's MusicBrainz id edited): looks for
 * artists without a photo again, after a few seconds, so a run of changes asks once. Also
 * tries again at once after a network failure. */
void mc_artist_photos_kick(mc_artist_photos *ap);

/* Looks artist_uid up again now, whether or not they have a photo or were found to have none,
 * replacing what's saved; with NULL, every artist found to have none. For a "Refresh photo"
 * command, or after the network was down. */
mc_status mc_artist_photos_retry(mc_artist_photos *ap, const char *artist_uid);

#ifdef __cplusplus
}
#endif

#endif
