/* A device that joins a group through one member, and the members that haven't heard of it yet
 * ("Hearing of a new member" in docs/sync-protocol.md): what it's told when it tries one, how
 * the news gets there, and pairing the two directly. Devices in one process over loopback,
 * discovery off, as in test_sync_rate.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kithcore/kithcore.h"
#include "net/socket.h"
#include "sync/channel.h"
#include "sync/sync_db.h"
#include "sync/sync_internal.h"
#include "test.h"
#include "util/platform.h"

#define WAIT_MS 30000
#define MAX_EVENTS 64

/* --- Scratch dirs --- */

typedef struct names {
  char (*items)[512];
  int count;
} names;

static void collect(void *user, const char *name, int is_dir) {
  names *n = user;
  char (*more)[512] = realloc(n->items, (size_t)(n->count + 1) * sizeof *more);
  if (!more) return;
  n->items = more;
  snprintf(n->items[n->count], 512, "%c%s", is_dir ? 'd' : 'f', name);
  n->count++;
}

static void remove_tree(const char *dir) {
  names n = {NULL, 0};
  mc_list_dir(dir, collect, &n);
  for (int i = 0; i < n.count; i++) {
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", dir, n.items[i] + 1);
    if (n.items[i][0] == 'd')
      remove_tree(path);
    else
      mc_remove(path);
  }
  free(n.items);
  mc_rmdir(dir);
}

/* --- A device --- */

typedef struct dev {
  const char *label;
  char config[1024], libdir[1024];
  mc_library *lib;
  mc_sync *sync;
  char uid[MC_UID_STRLEN];

  mc_mutex m;
  mc_cond c;
  char code[MC_PAIR_CODE_LEN + 1];
  int codes;
  int results;
  mc_pair_reason reason;
  mc_status done[MAX_EVENTS];
  char done_peer[MAX_EVENTS][MC_UID_STRLEN];
  int ndone;
  int connecting_user;  /* user in the latest MC_SYNC_PHASE_CONNECTING */
  int unconnected_data; /* progress past connecting that said it wasn't connected */
} dev;

static void on_pair_code(void *user, const char *code, const char *name, int attempts) {
  dev *d = user;
  (void)name;
  (void)attempts;
  mc_mutex_lock(&d->m);
  snprintf(d->code, sizeof d->code, "%s", code);
  d->codes++;
  mc_cond_broadcast(&d->c);
  mc_mutex_unlock(&d->m);
}

static void on_pair_result(void *user, const mc_pair_result *r) {
  dev *d = user;
  mc_mutex_lock(&d->m);
  d->reason = r->reason;
  d->results++;
  mc_cond_broadcast(&d->c);
  mc_mutex_unlock(&d->m);
}

static void on_sync_done(void *user, const mc_sync_result *r) {
  dev *d = user;
  mc_mutex_lock(&d->m);
  if (d->ndone < MAX_EVENTS) {
    snprintf(d->done_peer[d->ndone], MC_UID_STRLEN, "%s", r->device_uid ? r->device_uid : "");
    d->done[d->ndone++] = r->status;
  }
  mc_cond_broadcast(&d->c);
  mc_mutex_unlock(&d->m);
}

static void on_progress(void *user, const mc_sync_progress *p) {
  dev *d = user;
  mc_mutex_lock(&d->m);
  if (p->phase == MC_SYNC_PHASE_CONNECTING) {
    d->connecting_user = p->user;
    if (p->connected) d->unconnected_data++; /* not yet, by definition */
  } else if (p->phase != MC_SYNC_PHASE_DONE && !p->connected) {
    d->unconnected_data++;
  }
  mc_mutex_unlock(&d->m);
}

static const mc_sync_events k_events = {NULL, on_pair_code, on_pair_result, on_progress, on_sync_done,
                                        NULL, NULL, NULL, NULL, NULL, NULL, NULL};

static int dev_open(dev *d, const char *root, const char *label) {
  d->label = label;
  snprintf(d->config, sizeof d->config, "%s/%s/config", root, label);
  snprintf(d->libdir, sizeof d->libdir, "%s/%s/music", root, label);
  mc_mutex_init(&d->m);
  mc_cond_init(&d->c);
  CHECK(mc_library_open(d->libdir, &d->lib) == MC_OK);
  if (!d->lib) return 0;
  CHECK(mc_sync_new(d->lib, d->config, label, MC_DEVICE_DESKTOP, &k_events, d, &d->sync) == MC_OK);
  if (!d->sync) return 0;
  snprintf(d->uid, sizeof d->uid, "%s", mc_sync_device_uid(d->sync));
  return 1;
}

static int dev_start(dev *d) {
  mc_sync_set_test_options(d->sync, 0, 0);
  mc_sync_set_test_manual(d->sync, 1);
  CHECK(mc_sync_start(d->sync) == MC_OK);
  char hints[64];
  snprintf(hints, sizeof hints, "[\"127.0.0.1:%u\"]", (unsigned)mc_sync_port(d->sync));
  mc_sync_set_test_hints(d->sync, hints);
  return mc_sync_port(d->sync) != 0;
}

static void dev_free(dev *d) {
  mc_sync_free(d->sync);
  mc_library_close(d->lib);
  mc_cond_destroy(&d->c);
  mc_mutex_destroy(&d->m);
}

static int count_done(dev *d) {
  mc_mutex_lock(&d->m);
  int n = d->ndone;
  mc_mutex_unlock(&d->m);
  return n;
}

/* The status of d's first session with peer after the seen first of any device. One with another
 * device may only just be ending. */
static mc_status wait_done_with(dev *d, dev *peer, int seen, int wait_ms) {
  uint64_t end = mc_mono_ms() + (uint64_t)wait_ms;
  mc_status st = MC_ERR_UNIMPLEMENTED;
  int found = 0;
  mc_mutex_lock(&d->m);
  while (!found) {
    for (int i = seen; i < d->ndone && !found; i++)
      if ((found = !strcmp(d->done_peer[i], peer->uid)) != 0) st = d->done[i];
    if (found || mc_mono_ms() >= end) break;
    mc_cond_wait_ms(&d->c, &d->m, 50);
  }
  mc_mutex_unlock(&d->m);
  return st;
}

/* x pairs with y, by address or (seen) as the device discovery shows, and on success they finish
 * their first session. The reason x was given. */
static mc_pair_reason pair(dev *x, dev *y, int seen) {
  int codes = y->codes, results = x->results, sx = count_done(x), sy = count_done(y);
  if (seen)
    CHECK(mc_sync_pair_request(x->sync, y->uid) == MC_OK);
  else { /* the pairing before may still be on its way out */
    mc_status st;
    for (int i = 0; (st = mc_sync_pair_request_address(x->sync, "127.0.0.1", mc_sync_port(y->sync))) == MC_ERR_LOCKED && i < 100; i++)
      mc_sleep_ms(50);
    CHECK(st == MC_OK);
  }
  uint64_t end = mc_mono_ms() + WAIT_MS;
  char code[MC_PAIR_CODE_LEN + 1] = "";
  for (int given = 0; mc_mono_ms() < end;) {
    mc_mutex_lock(&x->m);
    int over = x->results != results;
    mc_mutex_unlock(&x->m);
    if (over) break;
    mc_mutex_lock(&y->m);
    int shown = y->codes != codes;
    memcpy(code, y->code, sizeof code);
    mc_mutex_unlock(&y->m);
    if (shown && !given) given = mc_sync_pair_enter(x->sync, code) == MC_OK;
    mc_sleep_ms(20);
  }
  mc_mutex_lock(&x->m);
  mc_pair_reason r = x->results != results ? x->reason : MC_PAIR_FAILED;
  mc_mutex_unlock(&x->m);
  if (r == MC_PAIR_PAIRED) {
    CHECK(wait_done_with(x, y, sx, WAIT_MS) == MC_OK);
    CHECK(wait_done_with(y, x, sy, WAIT_MS) == MC_OK);
  }
  return r;
}

/* Whether y is in the group, as far as x has heard. */
static int knows(dev *x, dev *y) {
  mc_sync_device_list *list = NULL;
  int v = 0;
  if (mc_sync_list_devices(x->sync, &list) != MC_OK) return 0;
  for (int i = 0; i < list->count; i++)
    if (!strcmp(list->items[i].uid, y->uid) && !list->items[i].removed) v = 1;
  mc_sync_device_list_free(list);
  return v;
}

static int wait_knows(dev *x, dev *y, int wait_ms) {
  uint64_t end = mc_mono_ms() + (uint64_t)wait_ms;
  while (!knows(x, y) && mc_mono_ms() < end) mc_sleep_ms(50);
  return knows(x, y);
}

/* Whether x's problems say that y doesn't know it, worded as such. */
static int says_unmet(dev *x, dev *y) {
  mc_sync_problems *p = NULL;
  int found = 0;
  if (mc_sync_get_problems(x->sync, &p) != MC_OK) return 0;
  for (int i = 0; i < p->issue_count; i++) {
    const mc_sync_issue *is = &p->issues[i];
    if (is->kind != MC_ISSUE_WRONG_DEVICE || strcmp(is->device_uid, y->uid) != 0) continue;
    mc_sync_issue_text t;
    mc_sync_issue_describe(is, 0, &t);
    found = !is->detail && strstr(t.title, "doesn't know this device") != NULL;
  }
  mc_sync_problems_free(p);
  return found;
}

static int wait_unmet(dev *x, dev *y, int want) {
  uint64_t end = mc_mono_ms() + WAIT_MS;
  while (says_unmet(x, y) != want && mc_mono_ms() < end) mc_sleep_ms(50);
  return says_unmet(x, y) == want;
}

/* Discovery on x sees y announce its group. */
static void see(dev *x, dev *y) {
  char grp[MC_GROUP_HASH_STRLEN];
  mc_mutex_lock(&y->sync->lock);
  memcpy(grp, y->sync->group_hash, sizeof grp);
  mc_mutex_unlock(&y->sync->lock);
  CHECK(grp[0]);
  mc_sync_test_peer(x->sync, y->uid, y->label, "desktop", grp, "127.0.0.1", mc_sync_port(y->sync), 1);
}

static int nearby(dev *x, dev *y) {
  mc_sync_nearby_list *list = NULL;
  int v = 0;
  if (mc_sync_list_nearby(x->sync, &list) != MC_OK) return 0;
  for (int i = 0; i < list->count; i++)
    if (!strcmp(list->items[i].uid, y->uid)) v = !list->items[i].in_other_group;
  mc_sync_nearby_list_free(list);
  return v;
}

/* x knows where y listens now. */
static void point_at(dev *x, dev *y) {
  mc_sync_test_peer(x->sync, y->uid, y->label, "desktop", "", "127.0.0.1", mc_sync_port(y->sync), 1);
}

static mc_status press(dev *x, dev *y) {
  int sx = count_done(x);
  CHECK(mc_sync_now(x->sync, y->uid) == MC_OK);
  return wait_done_with(x, y, sx, WAIT_MS);
}

static int group_int(dev *d, const char *sql) {
  mc_sync_db *sdb = NULL;
  int v = -1;
  sqlite3_stmt *stmt;
  if (mc_sync_db_open(d->config, &sdb) != MC_OK) return -1;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb), sql, -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) v = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
  }
  mc_sync_db_close(sdb);
  return v;
}

/* Runs sql on d's sync.db as rows from another device would come: nothing is logged. */
static void group_edit(dev *d, const char *sql) {
  mc_sync_db *sdb = NULL;
  CHECK(mc_sync_db_open(d->config, &sdb) == MC_OK);
  if (!sdb) return;
  CHECK(mc_sync_db_begin_write(sdb) == MC_OK);
  sdb->applying_remote = 1;
  CHECK(sqlite3_exec(mc_sync_db_handle(sdb), sql, NULL, NULL, NULL) == SQLITE_OK);
  sdb->applying_remote = 0;
  CHECK(mc_sync_db_commit(sdb) == MC_OK);
  mc_sync_db_close(sdb);
}

/* d has no vouchers, as when nobody runs a version that makes them. */
static void drop_vouchers(dev *d) {
  group_edit(d, "UPDATE capabilities SET state = json_remove(state, '$.vouch') WHERE state IS NOT NULL");
}

int main(int argc, char **argv) {
  const char *scratch = argc > 1 ? argv[1] : ".";
  CHECK(mc_init() == MC_OK);
  char root[1024], sql[512];
  snprintf(root, sizeof root, "%s/test_sync_join.d", scratch);
  remove_tree(root);

  enum { DEVICES = 11 };
  static const char *const labels[DEVICES] = {"a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k"};
  static dev devs[DEVICES];
  dev *a = &devs[0], *b = &devs[1], *c = &devs[2], *d = &devs[3], *e = &devs[4], *f = &devs[5],
      *g = &devs[6], *h = &devs[7], *i1 = &devs[8], *i2 = &devs[9], *i3 = &devs[10];
  for (int i = 0; i < DEVICES; i++)
    if (!dev_open(&devs[i], root, labels[i]) || !dev_start(&devs[i])) return TEST_RESULT();

  /* A and B are a group, and have just synced: the rate limit holds both back. */
  CHECK(pair(a, b, 0) == MC_PAIR_PAIRED);
  for (int i = 0; i < 2; i++) CHECK(press(a, b) == MC_OK);
  CHECK(pair(a, b, 0) == MC_PAIR_ALREADY_PAIRED);

  /* C joins through B, and then B is off. A hasn't heard of C, but B vouched for it: C gets
   * through at the first try. */
  CHECK(pair(c, b, 0) == MC_PAIR_PAIRED);
  CHECK(knows(c, a) && !knows(a, c));
  mc_sync_stop(b->sync);
  CHECK(press(c, a) == MC_OK);
  CHECK(knows(a, c));
  CHECK(!says_unmet(c, a));
  snprintf(sql, sizeof sql, "SELECT count(*) FROM devices WHERE uid = '%s' AND name = 'c' AND added_by = '%s'",
           c->uid, b->uid);
  CHECK(group_int(a, sql) == 1);
  /* What A wrote itself isn't logged as A's change: the row's history is B's and C's. */
  snprintf(sql, sizeof sql, "SELECT count(*) FROM changelog WHERE entity = 'devices' AND row_uid = '%s'"
           " AND origin_uid = '%s'", c->uid, a->uid);
  CHECK(group_int(a, sql) == 0);

  /* D joins through C, with B still off: B knows neither. C vouches for D, but B doesn't know C;
   * A vouches for C, though, and B knows A. (B's own voucher for C isn't needed.) */
  CHECK(pair(d, c, 0) == MC_PAIR_PAIRED);
  CHECK(mc_sync_start(b->sync) == MC_OK);
  point_at(a, b); /* at a new port */
  snprintf(sql, sizeof sql, "DELETE FROM devices WHERE uid = '%s'", c->uid);
  group_edit(b, sql);
  CHECK(!knows(b, c) && !knows(b, d));
  point_at(d, b);
  CHECK(press(c, a) == MC_OK); /* A's vouchers for C reach C, and from there D */
  CHECK(press(d, c) == MC_OK);
  CHECK(press(d, b) == MC_OK);
  CHECK(knows(b, d) && knows(b, c));

  /* No vouchers, as from older versions: E is refused, and says that A doesn't know it, at
   * once, rather than that something else has A's address. */
  CHECK(pair(e, b, 0) == MC_PAIR_PAIRED);
  CHECK(!knows(a, e));
  drop_vouchers(e);
  CHECK(press(e, a) != MC_OK);
  CHECK(!knows(a, e));
  CHECK(wait_unmet(e, a, 1));
  /* B tells A by itself, rate limit or not, and then E gets through. */
  mc_sleep_ms(2500); /* B's scheduler has seen E join */
  point_at(b, a);
  mc_sync_set_test_manual(b->sync, 0);
  CHECK(wait_knows(a, e, 15000));
  mc_sync_set_test_manual(b->sync, 1);
  mc_sleep_ms(500);
  CHECK(press(e, a) == MC_OK);
  CHECK(wait_unmet(e, a, 0));

  /* A forged voucher, one for another key, and one for a device that A knows was removed. */
  CHECK(pair(f, b, 0) == MC_PAIR_PAIRED);
  CHECK(!knows(a, f));
  snprintf(sql, sizeof sql,
           "UPDATE capabilities SET state = json_set(state, '$.vouch.\"%s\".\"%s\"',"
           " '00112233445566778899aabbccddeeff') WHERE json_extract(state, '$.vouch.\"%s\"') IS NOT NULL",
           f->uid, a->uid, f->uid);
  group_edit(f, sql);
  CHECK(press(f, a) != MC_OK);
  CHECK(!knows(a, f));
  CHECK(pair(g, b, 0) == MC_PAIR_PAIRED);
  snprintf(sql, sizeof sql, "INSERT INTO devices (uid, name, public_key, removed) VALUES ('%s', 'g', randomblob(32), 1)",
           g->uid);
  group_edit(a, sql);
  CHECK(press(g, a) != MC_OK);
  snprintf(sql, sizeof sql, "SELECT removed FROM devices WHERE uid = '%s'", g->uid);
  CHECK(group_int(a, sql) == 1);

  /* Removed by B before A had heard of it, H still gets in with its voucher (as any member
   * would that A hasn't heard was removed), but only until A hears: letting it in doesn't undo
   * the removal. */
  CHECK(pair(h, b, 0) == MC_PAIR_PAIRED);
  CHECK(mc_sync_remove_device(b->sync, h->uid) == MC_OK);
  CHECK(press(h, a) == MC_OK);
  CHECK(knows(a, h));
  CHECK(press(a, b) == MC_OK);
  CHECK(!knows(a, h) && !knows(b, h));

  /* Pairing two members directly introduces them too, whichever starts it. */
  CHECK(pair(i1, b, 0) == MC_PAIR_PAIRED);
  CHECK(knows(i1, a) && !knows(a, i1));
  see(a, i1);
  for (int i = 0; i < 100 && !nearby(a, i1); i++) mc_sleep_ms(50);
  CHECK(nearby(a, i1));
  CHECK(pair(a, i1, 1) == MC_PAIR_PAIRED);
  CHECK(knows(a, i1) && !nearby(a, i1));
  CHECK(pair(i2, b, 0) == MC_PAIR_PAIRED);
  CHECK(!knows(a, i2));
  CHECK(pair(i2, a, 0) == MC_PAIR_PAIRED);
  CHECK(knows(a, i2));
  CHECK(pair(i2, a, 0) == MC_PAIR_ALREADY_PAIRED);

  /* A, seeing a device it hasn't heard of announce the group, asks the members about it. */
  CHECK(pair(i3, b, 0) == MC_PAIR_PAIRED);
  CHECK(!knows(a, i3));
  mc_mutex_lock(&a->sync->lock);
  a->sync->stranger_ms = 0; /* the one before had them asked a moment ago */
  mc_mutex_unlock(&a->sync->lock);
  mc_sync_set_test_manual(a->sync, 0);
  see(a, i3);
  CHECK(wait_knows(a, i3, 15000));

  for (int i = 0; i < DEVICES; i++) mc_sync_stop(devs[i].sync);
  for (int i = 0; i < DEVICES; i++) dev_free(&devs[i]);
  mc_shutdown();
  if (!test_failures) remove_tree(root);
  return TEST_RESULT();
}
