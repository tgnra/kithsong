#include "sync/introduce.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>

#include "sync/noise.h"
#include "util/log.h"

#define ANSWER_MS 5000
/* The device that vouches may itself be new to the other, so its own voucher goes along, and so
 * on up to a device the other knows. */
#define CHAIN_MAX 8
#define MAC_LEN 32
#define HEX_LEN(n) (2 * (n) + 1)

static int is_uid(const char *s) {
  return s && strlen(s) == MC_UID_STRLEN - 1;
}

static void to_hex(const unsigned char *in, size_t n, char *out) {
  for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", in[i]);
}

static int nibble(char c) {
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int from_hex(const char *s, unsigned char *out, size_t n) {
  if (!s || strlen(s) != 2 * n) return 0;
  for (size_t i = 0; i < n; i++) {
    int hi = nibble(s[2 * i]), lo = nibble(s[2 * i + 1]);
    if (hi < 0 || lo < 0) return 0;
    out[i] = (unsigned char)(hi << 4 | lo);
  }
  return 1;
}

uint64_t mc_group_signature(mc_sync_conn *c) {
  sqlite3_stmt *stmt;
  if (!mc_sync_db_group_uid(c->sdb) ||
      sqlite3_prepare_v2(mc_sync_db_handle(c->sdb),
                         "SELECT uid || removed || hex(public_key) || coalesce(added_by, '')"
                         " FROM devices ORDER BY uid",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  uint64_t sig = 14695981039346656037u;
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    for (const unsigned char *t = sqlite3_column_text(stmt, 0); t && *t; t++)
      sig = (sig ^ *t) * 1099511628211u;
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE ? sig ? sig : 1 : 0;
}

/* --- Vouchers --- */

/* The key that this device and the member with their_key share for vouchers from issuer_key,
 * which is one of the two. */
static mc_status voucher_key(mc_sync_db *sdb, const unsigned char their_key[MC_SYNC_KEY_LEN],
                             const unsigned char issuer_key[MC_SYNC_KEY_LEN],
                             unsigned char out[MAC_LEN]) {
  static const char label[] = "kithsong voucher key v1";
  unsigned char dh[MC_NOISE_KEY_LEN], text[sizeof label + MC_SYNC_KEY_LEN];
  mc_status st = mc_noise_x25519(mc_sync_db_private_key(sdb), their_key, dh);
  memcpy(text, label, sizeof label);
  memcpy(text + sizeof label, issuer_key, MC_SYNC_KEY_LEN);
  if (st == MC_OK && mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), dh, sizeof dh,
                                     text, sizeof text, out) != 0)
    st = MC_ERR_NOMEM;
  mbedtls_platform_zeroize(dh, sizeof dh);
  return st;
}

static mc_status voucher_mac(const unsigned char key[MAC_LEN], const char *group,
                             const char *newcomer, const unsigned char newcomer_key[MC_SYNC_KEY_LEN],
                             unsigned char out[MAC_LEN]) {
  static const char label[] = "kithsong voucher v1";
  unsigned char text[sizeof label + 2 * MC_UID_STRLEN + MC_SYNC_KEY_LEN], *p = text;
  if (!is_uid(group) || !is_uid(newcomer)) return MC_ERR_INVALID_ARG;
  memcpy(p, label, sizeof label);
  memcpy(p += sizeof label, group, MC_UID_STRLEN);
  memcpy(p += MC_UID_STRLEN, newcomer, MC_UID_STRLEN);
  memcpy(p += MC_UID_STRLEN, newcomer_key, MC_SYNC_KEY_LEN);
  return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, MAC_LEN, text,
                         sizeof text, out) == 0
           ? MC_OK
           : MC_ERR_NOMEM;
}

static int same_mac(const unsigned char *a, const unsigned char *b) {
  unsigned char d = 0;
  for (int i = 0; i < MAC_LEN; i++) d |= a[i] ^ b[i];
  return d == 0;
}

/* The vouchers as JSON text (malloc'd), NULL if this device paired nobody. */
static char *make_vouchers(mc_sync_conn *c) {
  const char *me = mc_sync_db_device_uid(c->sdb), *group = mc_sync_db_group_uid(c->sdb);
  sqlite3_stmt *stmt;
  if (!group || sqlite3_prepare_v2(mc_sync_db_handle(c->sdb),
                                   "SELECT m.uid, m.public_key, n.uid, n.public_key"
                                   " FROM devices m JOIN devices n ON n.uid <> m.uid"
                                   " WHERE m.removed = 0 AND n.removed = 0 AND n.added_by = ?1"
                                   " AND m.uid <> ?1 AND n.uid <> ?1 AND length(m.public_key) = ?2"
                                   " AND length(n.public_key) = ?2 ORDER BY m.uid, n.uid",
                                   -1, &stmt, NULL) != SQLITE_OK)
    return NULL;
  sqlite3_bind_text(stmt, 1, me, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 2, MC_SYNC_KEY_LEN);
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
  if (root) yyjson_mut_doc_set_root(doc, root);
  char member[MC_UID_STRLEN] = "";
  unsigned char key[MAC_LEN], mac[MAC_LEN];
  while (root && sqlite3_step(stmt) == SQLITE_ROW) {
    const char *m = (const char *)sqlite3_column_text(stmt, 0);
    const char *n = (const char *)sqlite3_column_text(stmt, 2);
    if (!is_uid(m) || !is_uid(n)) continue;
    if (strcmp(member, m) != 0) {
      if (voucher_key(c->sdb, sqlite3_column_blob(stmt, 1), mc_sync_db_public_key(c->sdb), key) !=
          MC_OK)
        continue;
      memcpy(member, m, MC_UID_STRLEN);
    }
    if (voucher_mac(key, group, n, sqlite3_column_blob(stmt, 3), mac) != MC_OK) continue;
    char hex[HEX_LEN(MAC_LEN)];
    to_hex(mac, MAC_LEN, hex);
    yyjson_mut_val *of = yyjson_mut_obj_get(root, n);
    if (!of && (of = yyjson_mut_obj(doc)))
      yyjson_mut_obj_add(root, yyjson_mut_strcpy(doc, n), of);
    if (of) yyjson_mut_obj_add(of, yyjson_mut_strcpy(doc, m), yyjson_mut_strcpy(doc, hex));
  }
  sqlite3_finalize(stmt);
  mbedtls_platform_zeroize(key, sizeof key);
  char *json = root && yyjson_mut_obj_size(root) ? yyjson_mut_write(doc, 0, NULL) : NULL;
  yyjson_mut_doc_free(doc);
  return json;
}

void mc_vouch_state_add(mc_sync *sync, mc_sync_conn *c, yyjson_mut_doc *doc, yyjson_mut_val *root) {
  /* The state is worked out every few seconds, and the vouchers take a key exchange per member:
   * they're kept until the group changes. */
  uint64_t sig = mc_group_signature(c);
  if (!sig) return;
  char *json = NULL;
  mc_mutex_lock(&sync->lock);
  int fresh = sync->vouch_sig == sig;
  if (fresh && sync->vouch) json = mc_strdup(sync->vouch);
  mc_mutex_unlock(&sync->lock);
  if (!fresh) {
    json = make_vouchers(c);
    char *keep = json ? mc_strdup(json) : NULL;
    mc_mutex_lock(&sync->lock);
    free(sync->vouch);
    sync->vouch = keep;
    sync->vouch_sig = !json || keep ? sig : 0;
    mc_mutex_unlock(&sync->lock);
  }
  yyjson_doc *parsed = json ? yyjson_read(json, strlen(json), 0) : NULL;
  yyjson_mut_val *v = parsed ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed)) : NULL;
  if (v) yyjson_mut_obj_add_val(doc, root, "vouch", v);
  yyjson_doc_free(parsed);
  free(json);
}

/* --- Showing one --- */

typedef struct link {
  char uid[MC_UID_STRLEN], by[MC_UID_STRLEN];
  char name[MC_SYNC_NAME_MAX], kind[16], host[MC_SYNC_NAME_MAX];
  unsigned char key[MC_SYNC_KEY_LEN];
  unsigned char mac[MAC_LEN];
} link;

static void column(sqlite3_stmt *stmt, int i, char *out, size_t cap) {
  const char *v = (const char *)sqlite3_column_text(stmt, i);
  snprintf(out, cap, "%s", v && strlen(v) < cap ? v : "");
}

/* uid's voucher for peer, from the member that paired it. */
static int find_voucher(mc_sync_conn *c, const char *uid, const char *peer, link *out) {
  sqlite3_stmt *stmt;
  memset(out, 0, sizeof *out);
  if (sqlite3_prepare_v2(mc_sync_db_handle(c->sdb),
                         "SELECT d.uid, d.added_by, d.name, d.kind, d.host, d.public_key, c.state"
                         " FROM devices d JOIN capabilities c ON c.device_uid = d.added_by"
                         " WHERE d.uid = ?1 AND d.removed = 0 AND length(d.public_key) = ?2",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, uid, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 2, MC_SYNC_KEY_LEN);
  int ok = 0;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    column(stmt, 0, out->uid, sizeof out->uid);
    column(stmt, 1, out->by, sizeof out->by);
    column(stmt, 2, out->name, sizeof out->name);
    column(stmt, 3, out->kind, sizeof out->kind);
    column(stmt, 4, out->host, sizeof out->host);
    memcpy(out->key, sqlite3_column_blob(stmt, 5), MC_SYNC_KEY_LEN);
    const char *state = (const char *)sqlite3_column_text(stmt, 6);
    yyjson_doc *doc = state ? yyjson_read(state, strlen(state), 0) : NULL;
    yyjson_val *all = yyjson_obj_get(yyjson_doc_get_root(doc), "vouch");
    ok = is_uid(out->uid) && is_uid(out->by) &&
         from_hex(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(all, uid), peer)), out->mac, MAC_LEN);
    yyjson_doc_free(doc);
  }
  sqlite3_finalize(stmt);
  return ok;
}

mc_status mc_introduce_ask(mc_sync_conn *c, mc_channel *ch, const char *peer) {
  link chain[CHAIN_MAX];
  int n = 0;
  char uid[MC_UID_STRLEN];
  snprintf(uid, sizeof uid, "%s", mc_sync_db_device_uid(c->sdb));
  while (n < CHAIN_MAX && strcmp(uid, peer) != 0 && find_voucher(c, uid, peer, &chain[n]))
    memcpy(uid, chain[n++].by, MC_UID_STRLEN);
  if (!n) return MC_ERR_NOT_FOUND;

  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
  yyjson_mut_val *arr = root ? yyjson_mut_arr(doc) : NULL;
  if (!arr) {
    yyjson_mut_doc_free(doc);
    return MC_ERR_NOMEM;
  }
  yyjson_mut_doc_set_root(doc, root);
  /* The one the peer is likeliest to know the voucher's issuer of goes first. */
  for (int i = n - 1; i >= 0; i--) {
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, arr);
    char key[HEX_LEN(MC_SYNC_KEY_LEN)], mac[HEX_LEN(MAC_LEN)];
    to_hex(chain[i].key, MC_SYNC_KEY_LEN, key);
    to_hex(chain[i].mac, MAC_LEN, mac);
    yyjson_mut_obj_add_str(doc, o, "dev", chain[i].uid);
    yyjson_mut_obj_add_str(doc, o, "name", chain[i].name);
    yyjson_mut_obj_add_str(doc, o, "kind", chain[i].kind);
    yyjson_mut_obj_add_str(doc, o, "host", chain[i].host);
    yyjson_mut_obj_add_strcpy(doc, o, "key", key);
    yyjson_mut_obj_add_str(doc, o, "by", chain[i].by);
    yyjson_mut_obj_add_strcpy(doc, o, "mac", mac);
  }
  yyjson_mut_obj_add_val(doc, root, "vouchers", arr);
  size_t len = 0;
  char *json = yyjson_mut_write(doc, 0, &len);
  yyjson_mut_doc_free(doc);
  if (!json) return MC_ERR_NOMEM;
  mc_channel_set_timeout(ch, ANSWER_MS);
  mc_status st = mc_channel_send_clear(ch, MC_MSG_INTRO_REQ, json, len);
  free(json);
  uint8_t type;
  const unsigned char *payload;
  if (st == MC_OK) st = mc_channel_recv_clear(ch, &type, &payload, &len);
  if (st != MC_OK) return st;
  yyjson_doc *resp = type == MC_MSG_INTRO_RESP ? yyjson_read((const char *)payload, len, 0) : NULL;
  st = yyjson_is_true(yyjson_obj_get(yyjson_doc_get_root(resp), "ok")) ? MC_OK : MC_ERR_FORMAT;
  yyjson_doc_free(resp);
  return st;
}

/* --- Taking one --- */

/* uid's row here: 1 a member (its key in key), 0 none, -1 removed, without a key or an error. */
static int member_key(mc_sync_conn *c, const char *uid, unsigned char key[MC_SYNC_KEY_LEN]) {
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_sync_db_handle(c->sdb),
                         "SELECT public_key, removed FROM devices WHERE uid = ?1", -1, &stmt,
                         NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, uid, -1, SQLITE_STATIC);
  int rc = sqlite3_step(stmt), found = rc == SQLITE_DONE ? 0 : -1;
  if (rc == SQLITE_ROW && !sqlite3_column_int(stmt, 1) &&
      sqlite3_column_bytes(stmt, 0) == MC_SYNC_KEY_LEN) {
    memcpy(key, sqlite3_column_blob(stmt, 0), MC_SYNC_KEY_LEN);
    found = 1;
  }
  sqlite3_finalize(stmt);
  return found;
}

/* Not logged: the group's own row of it arrives with the first session, whose changes then
 * count whatever their time. A logged one would be newer than, say, a removal this device
 * hasn't heard of, and undo it for everyone. */
static mc_status add_member(mc_sync_conn *c, const link *l) {
  mc_sync_db *sdb = c->sdb;
  mc_status st = mc_sync_db_begin_write(sdb);
  if (st != MC_OK) return st;
  sdb->applying_remote = 1;
  sqlite3_stmt *stmt;
  st = MC_ERR_DB;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                         "INSERT INTO devices (uid, name, kind, host, public_key, added_by, removed)"
                         " VALUES (?1, ?2, ?3, ?4, ?5, ?6, 0)",
                         -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, l->uid, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, l->name, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, l->kind, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, l->host, -1, SQLITE_STATIC);
    sqlite3_bind_blob(stmt, 5, l->key, MC_SYNC_KEY_LEN, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 6, l->by, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) == SQLITE_DONE) st = MC_OK;
    sqlite3_finalize(stmt);
  }
  sdb->applying_remote = 0;
  if (st == MC_OK) st = mc_sync_db_commit(sdb);
  if (st != MC_OK) mc_sync_db_rollback(sdb);
  return st;
}

static void text(yyjson_val *o, const char *key, char *out, size_t cap) {
  const char *v = yyjson_get_str(yyjson_obj_get(o, key));
  snprintf(out, cap, "%s", v && strlen(v) < cap ? v : "");
}

/* Takes one voucher. 1 if its device was added, 0 if it's a member already, -1 if it isn't to
 * be believed. */
static int take(mc_sync_conn *c, yyjson_val *o) {
  link l;
  unsigned char known[MC_SYNC_KEY_LEN], issuer[MC_SYNC_KEY_LEN], key[MAC_LEN], mac[MAC_LEN];
  memset(&l, 0, sizeof l);
  text(o, "dev", l.uid, sizeof l.uid);
  text(o, "by", l.by, sizeof l.by);
  text(o, "name", l.name, sizeof l.name);
  text(o, "kind", l.kind, sizeof l.kind);
  text(o, "host", l.host, sizeof l.host);
  if (!is_uid(l.uid) || !is_uid(l.by) || !strcmp(l.uid, mc_sync_db_device_uid(c->sdb)) ||
      !from_hex(yyjson_get_str(yyjson_obj_get(o, "key")), l.key, MC_SYNC_KEY_LEN) ||
      !from_hex(yyjson_get_str(yyjson_obj_get(o, "mac")), l.mac, MAC_LEN))
    return -1;
  int have = member_key(c, l.uid, known);
  if (have) return have > 0 && !memcmp(known, l.key, MC_SYNC_KEY_LEN) ? 0 : -1;
  if (member_key(c, l.by, issuer) != 1) return -1;
  int ok = voucher_key(c->sdb, issuer, issuer, key) == MC_OK &&
           voucher_mac(key, mc_sync_db_group_uid(c->sdb), l.uid, l.key, mac) == MC_OK &&
           same_mac(mac, l.mac);
  mbedtls_platform_zeroize(key, sizeof key);
  mbedtls_platform_zeroize(mac, sizeof mac);
  if (!ok || add_member(c, &l) != MC_OK) return -1;
  mc_log("kithcore: sync: %.8s joined the group through %.8s\n", l.uid, l.by);
  return 1;
}

int mc_introduce_serve(mc_sync_conn *c, mc_channel *ch) {
  uint8_t type;
  const unsigned char *payload;
  size_t len;
  int added = 0, ok = 0;
  mc_channel_set_timeout(ch, ANSWER_MS);
  if (mc_channel_recv_clear(ch, &type, &payload, &len) != MC_OK || type != MC_MSG_INTRO_REQ)
    return 0;
  yyjson_doc *doc = yyjson_read((const char *)payload, len, 0);
  yyjson_val *arr = yyjson_obj_get(yyjson_doc_get_root(doc), "vouchers");
  if (mc_sync_db_group_uid(c->sdb) && yyjson_is_arr(arr) && yyjson_arr_size(arr) <= CHAIN_MAX) {
    size_t i, max;
    yyjson_val *o;
    yyjson_arr_foreach(arr, i, max, o) {
      int r = take(c, o);
      ok = r >= 0;
      if (r > 0) added = 1;
    }
  }
  yyjson_doc_free(doc);
  /* Only the last is the device itself. */
  const char *resp = ok ? "{\"ok\":true}" : "{\"ok\":false}";
  mc_channel_send_clear(ch, MC_MSG_INTRO_RESP, resp, strlen(resp));
  return added;
}
