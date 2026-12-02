#include "net/http.h"
#include "util/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <curl/curl.h>

#include "config.h"
#include "util/hex.h"

extern const unsigned char mc_cacert_pem[];
extern const size_t mc_cacert_pem_len;

/* Shared by every request: TLS sessions, so a new connection can resume one, and name
 * lookups. NULL if it couldn't be made: then nothing is shared. Open connections are not
 * shared through it: curl doesn't support a connection cache used by threads at once, and
 * doing so crashed (one thread closing a socket another had already closed, by then a
 * descriptor of something else's). They're kept in idle handles instead, below. */
static CURLSH *g_share;
static mc_mutex g_share_locks[CURL_LOCK_DATA_LAST];

/* Easy handles between requests, each with the connections it opened still open, so requests
 * to one host one after another reuse one rather than each making a new TLS handshake (some
 * servers, MusicBrainz's among them, drop a share of new connections when busy). A handle is
 * only ever used by one request at a time. Last returned, first reused. */
#define IDLE_MAX 4
static mc_mutex g_idle_lock;
static CURL *g_idle[IDLE_MAX];
static int g_idle_count;
static int g_idle_closed; /* after mc_http_global_cleanup(): handles are freed, not kept */

static void share_lock(CURL *handle, curl_lock_data data, curl_lock_access access, void *user) {
  (void)handle, (void)access, (void)user;
  mc_mutex_lock(&g_share_locks[data]);
}

static void share_unlock(CURL *handle, curl_lock_data data, void *user) {
  (void)handle, (void)user;
  mc_mutex_unlock(&g_share_locks[data]);
}

void mc_http_global_init(void) {
  for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) mc_mutex_init(&g_share_locks[i]);
  mc_mutex_init(&g_idle_lock);
  g_idle_count = 0;
  g_idle_closed = 0;
  g_share = curl_share_init();
  if (!g_share) return;
  curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, share_lock);
  curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, share_unlock);
  curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
  curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
}

void mc_http_global_cleanup(void) {
  mc_mutex_lock(&g_idle_lock);
  g_idle_closed = 1;
  int n = g_idle_count;
  CURL *idle[IDLE_MAX];
  memcpy(idle, g_idle, sizeof idle);
  g_idle_count = 0;
  mc_mutex_unlock(&g_idle_lock);
  for (int i = 0; i < n; i++) curl_easy_cleanup(idle[i]);
  /* Still in use (a request on a thread that outlived mc_shutdown): left as it is. */
  if (g_share && curl_share_cleanup(g_share) == CURLSHE_OK) g_share = NULL;
}

/* An idle handle with its options cleared (its open connections kept), or a new one. */
static CURL *handle_take(void) {
  CURL *curl = NULL;
  mc_mutex_lock(&g_idle_lock);
  if (g_idle_count > 0) curl = g_idle[--g_idle_count];
  mc_mutex_unlock(&g_idle_lock);
  if (curl) {
    curl_easy_reset(curl);
    return curl;
  }
  return curl_easy_init();
}

static void handle_give_back(CURL *curl) {
  /* Nothing of this request's may outlive it: its error buffer and cancel are on its stack. */
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, NULL);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, NULL);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, NULL);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, NULL);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, NULL);
  mc_mutex_lock(&g_idle_lock);
  int kept = !g_idle_closed && g_idle_count < IDLE_MAX;
  if (kept) g_idle[g_idle_count++] = curl;
  mc_mutex_unlock(&g_idle_lock);
  if (!kept) curl_easy_cleanup(curl);
}

void mc_buffer_free(mc_buffer *buf) {
  free(buf->data);
  buf->data = NULL;
  buf->len = 0;
}

char *mc_url_escape(const char *s) {
  return mc_percent_encode(s, NULL);
}

static size_t on_body(char *ptr, size_t size, size_t nmemb, void *user) {
  mc_buffer *buf = user;
  size_t n = size * nmemb;
  char *grown = realloc(buf->data, buf->len + n + 1);
  if (!grown) return 0; /* makes curl abort with CURLE_WRITE_ERROR */
  memcpy(grown + buf->len, ptr, n);
  buf->data = grown;
  buf->len += n;
  buf->data[buf->len] = '\0';
  return n;
}

/* Curl's progress callback: non-zero makes it stop with CURLE_ABORTED_BY_CALLBACK. */
static int on_progress(void *user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
                       curl_off_t ulnow) {
  (void)dltotal, (void)dlnow, (void)ultotal, (void)ulnow;
  const mc_http_cancel *cancel = user;
  return cancel->cancelled(cancel->user) ? 1 : 0;
}

/* GET url, or POST form when it isn't NULL. A transport failure's reason goes in why (if
 * why_len isn't 0). */
static mc_status perform(const char *url, const char *form, mc_buffer *body, long *http_status,
                         const mc_http_cancel *cancel, char *why, size_t why_len) {
  if (!url || !body) return MC_ERR_INVALID_ARG;
  body->data = NULL;
  body->len = 0;
  char err[CURL_ERROR_SIZE] = "";

  CURL *curl = handle_take();
  if (!curl) return MC_ERR_NOMEM;

  struct curl_blob ca = {(void *)mc_cacert_pem, mc_cacert_pem_len, CURL_BLOB_NOCOPY};
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "Kithsong/" MC_VERSION_STRING " ( " MC_CONTACT " )");
  curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &ca);
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
  /* TLS 1.3 handshakes fail with curl 8.11.1 + Mbed TLS 3.6.2 ("SSL - Internal error",
   * -0x6C00) against every host tried, with or without psa_crypto_init(). Cap at 1.2 until
   * the pinned versions move on, then remove this and re-run manual_mb_ping. */
  curl_easy_setopt(curl, CURLOPT_SSLVERSION, (long)(CURL_SSLVERSION_TLSv1_2 | CURL_SSLVERSION_MAX_TLSv1_2));
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, err);
  if (g_share) curl_easy_setopt(curl, CURLOPT_SHARE, g_share);
  /* A name lookup still running when the call times out or is cancelled is left to finish
   * on curl's resolver thread rather than waited for: otherwise a network with broken DNS
   * holds every failed call until the lookup itself gives up, whatever the timeouts say. */
  curl_easy_setopt(curl, CURLOPT_QUICK_EXIT, 1L);
  if (cancel && cancel->cancelled) {
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)cancel);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  }
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, body);
  if (form) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, form); /* form-urlencoded by default */

  CURLcode rc = curl_easy_perform(curl);
  if (rc == CURLE_OK && http_status) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, http_status);
  handle_give_back(curl);

  if (rc == CURLE_ABORTED_BY_CALLBACK) { /* cancelled */
    mc_buffer_free(body);
    return MC_ERR_NET;
  }
  if (rc != CURLE_OK) {
    /* The error buffer has the details ("Failed to connect to ... after 10002 ms: Timed
     * out"); the code's own text is the fallback. */
    const char *reason = *err ? err : curl_easy_strerror(rc);
    mc_log("kithcore: %s %s failed: %s\n", form ? "POST" : "GET", url, reason);
    if (why_len) snprintf(why, why_len, "%s", reason);
    mc_buffer_free(body);
    return rc == CURLE_WRITE_ERROR ? MC_ERR_NOMEM : MC_ERR_NET;
  }
  return MC_OK;
}

mc_status mc_http_get(const char *url, mc_buffer *body, long *http_status) {
  return perform(url, NULL, body, http_status, NULL, NULL, 0);
}

mc_status mc_http_get_cancel(const char *url, mc_buffer *body, long *http_status,
                             const mc_http_cancel *cancel, char *why, size_t why_len) {
  return perform(url, NULL, body, http_status, cancel, why, why_len);
}

mc_status mc_http_post_form(const char *url, const char *form, mc_buffer *body, long *http_status,
                            const mc_http_cancel *cancel) {
  if (!form) return MC_ERR_INVALID_ARG;
  return perform(url, form, body, http_status, cancel, NULL, 0);
}

void mc_ratelimit_init(mc_ratelimit *rl, uint32_t interval_ms) {
  mc_mutex_init(&rl->lock);
  rl->next_ms = 0;
  rl->interval_ms = interval_ms;
}

/* Callers reserve consecutive slots under the lock, then sleep outside it. */
void mc_ratelimit_wait(mc_ratelimit *rl) {
  mc_mutex_lock(&rl->lock);
  uint64_t now = mc_mono_ms();
  uint64_t slot = rl->next_ms > now ? rl->next_ms : now;
  rl->next_ms = slot + rl->interval_ms;
  mc_mutex_unlock(&rl->lock);

  if (slot > now) mc_sleep_ms((uint32_t)(slot - now));
}

int mc_ratelimit_wait_cancel(mc_ratelimit *rl, const mc_http_cancel *cancel) {
  if (!cancel || !cancel->cancelled) {
    mc_ratelimit_wait(rl);
    return 0;
  }
  mc_mutex_lock(&rl->lock);
  uint64_t now = mc_mono_ms();
  uint64_t slot = rl->next_ms > now ? rl->next_ms : now;
  rl->next_ms = slot + rl->interval_ms;
  mc_mutex_unlock(&rl->lock);

  for (;;) {
    if (cancel->cancelled(cancel->user)) return 1;
    now = mc_mono_ms();
    if (now >= slot) return 0;
    mc_sleep_ms(slot - now < 100 ? (uint32_t)(slot - now) : 100);
  }
}
