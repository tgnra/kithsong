/* Artists' photos (kithcore/artist_photo.h): the parts tests reach into. */
#ifndef MC_ART_ARTIST_PHOTO_INTERNAL_H
#define MC_ART_ARTIST_PHOTO_INTERNAL_H

#include "kithcore/artist_photo.h"
#include "net/http.h"

/* Called from mc_init(). */
void mc_artist_photo_global_init(void);

/* For tests: Wikimedia's requests (Wikidata, the Commons API, the thumbnail) go to get instead
 * of the network, without the rate limit, until set back to NULL. MusicBrainz's is faked with
 * mb_set_artist_links_fake(). Set it while no worker is running, or one that only waits. */
typedef mc_status (*ap_http_fn)(const char *url, mc_buffer *body, long *http_status,
                                const mc_http_cancel *cancel);
void ap_set_http_fake(ap_http_fn get);

/* For tests: how long a kick waits for more (normally a few seconds), and how long the worker
 * leaves it after a network failure (normally a quarter of an hour). */
void ap_set_delays(uint32_t kick_ms, uint32_t offline_ms);

/* For tests: waits up to timeout_ms for the worker to finish a look through the library
 * beyond the first after of them, and returns how many it has finished (after, if none). */
int ap_wait_pass(mc_artist_photos *ap, int after, uint32_t timeout_ms);

/* Looks up one artist now, on the calling thread, and saves what's found as the worker would:
 * MC_OK with a photo saved, MC_ERR_NOT_FOUND with none (which is saved too, as a miss),
 * MC_ERR_NET with nothing saved (a photo already there stays). *changed (may be NULL) says
 * whether the photo shown has changed: come, gone or replaced. */
mc_status ap_fetch_one(mc_library *lib, const char *config_dir, const char *artist_uid,
                       const char *mbid, const mc_http_cancel *cancel, int *changed);

/* The Commons file a Wikidata wbgetclaims answer names as the item's image (P18), the
 * preferred one if any is, into out without "File:". MC_ERR_NOT_FOUND if none. */
mc_status ap_wikidata_image_parse(const char *json, size_t len, char *out, size_t cap);

/* What the Commons API's imageinfo answer says of a file. */
typedef struct ap_commons {
  char *thumb_url;  /* the thumbnail asked for, or the file itself if it's smaller */
  char *source_url; /* the file's page */
  char *author;     /* plain text (Commons gives HTML) */
  char *license;
  char *license_url;
} ap_commons;
void ap_commons_clear(ap_commons *c);
/* MC_ERR_NOT_FOUND if Commons has no such file. */
mc_status ap_commons_parse(const char *json, size_t len, ap_commons *out);

/* An HTML fragment as plain text: tags dropped, entities decoded, white space run together,
 * cut to a few hundred bytes. malloc'd, or NULL if nothing's left. */
char *ap_html_text(const char *html);

/* The square JPEG saved for a JPEG or PNG photo (see artist_photo.h), into *out. */
mc_status ap_square(const mc_buffer *img, mc_buffer *out);

#endif
