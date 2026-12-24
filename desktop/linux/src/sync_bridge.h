/* Sync for the GTK app (the counterpart of desktop/windows/src/sync_bridge.c): owns this
 * device's mc_sync and carries its events onto the main thread. Core runs the sync callbacks
 * on its own threads; each is copied into a flat sync_event (strings copied) and handed to
 * the main loop with g_idle_add(). Progress is throttled to one event every 150 ms per
 * device, except a change of phase and the one that finishes the session's files, which
 * always go through. Automatic attempts that get no answer are left out altogether (see
 * "Showing sync" in sync.h): progress until the other device answers, and on_sync_done
 * unless it did, come through only for sessions the user asked for, so nothing shows while
 * sync is only trying a device that may be away. So do sessions refused for the other
 * device's version (MC_ERR_VERSION), which SYNC_EV_VERSION and the device's row tell of.
 *
 * Stopping bumps a generation counter carried with each event, so events still queued from
 * the old mc_sync are dropped rather than delivered. Every function runs on the main thread,
 * and so does the event callback. */
#ifndef KITHSONG_SYNC_BRIDGE_H
#define KITHSONG_SYNC_BRIDGE_H

#include <glib.h>
#include <stdint.h>

#include "kithcore/kithcore.h"

typedef enum {
  SYNC_EV_PEER,        /* on_peer: uid, online, member */
  SYNC_EV_PAIR_CODE,   /* on_pair_code: code, name (the requester), attempts_left */
  SYNC_EV_PAIR_RESULT, /* on_pair_result: uid, name, initiator, reason, attempts_left, status,
                        * joined, archive_name, archives, host, port, version */
  SYNC_EV_PROGRESS,    /* on_progress: uid, phase, rows_*, files_done, files_total, sends_*,
                        * bytes_*, pace, library_changed */
  SYNC_EV_DONE,        /* on_sync_done: uid, status, library_synced, converged, rows_*,
                        * files_received, files_sent, files_missing, files_corrupt, finished,
                        * bytes_*, cancelled, peer_cancelled, library_changed */
  SYNC_EV_REACH,       /* on_reach: uid ("" when much changed at once) */
  SYNC_EV_WAITING,     /* on_waiting, on_problems, on_outlook: read mc_sync_get_waiting(), mc_sync_get_problems() and mc_sync_get_outlook() again */
  SYNC_EV_DISSOLVED,   /* on_group_dissolved: name (this computer's) */
  SYNC_EV_VERSION,     /* on_version: uid; read the device and nearby lists again */
} sync_event_kind;

/* One core event. Fields that don't apply to the kind are zero. */
typedef struct sync_event {
  sync_event_kind kind;
  char uid[MC_UID_STRLEN]; /* the other device; "" if unknown */
  char name[MC_SYNC_DEVICE_NAME_MAX + 1]; /* UTF-8, cut at a character boundary */
  int online, member;
  char code[MC_PAIR_CODE_LEN + 1];
  int attempts_left;
  int initiator;
  mc_pair_reason reason;
  char host[MC_SYNC_ADDR_STRLEN]; /* pair result: where the other device can be asked back */
  guint16 port;
  mc_status status;
  mc_sync_phase phase;
  int64_t rows_sent, rows_received;
  int files_done, files_total; /* the files this device is fetching in the session */
  int sends_done, sends_total; /* the files the peer is fetching from it, as it announced */
  int files_received, files_sent;
  int files_missing, files_corrupt; /* done: wanted files still not here; failed their check */
  char finished[256]; /* done: mc_sync_finished_text(), "" when nothing is missing */
  int64_t bytes_received, bytes_sent;
  char pace[96]; /* progress: mc_sync_pace_text(), in UTF-8 */
  int library_synced, converged;
  int cancelled; /* mc_sync_cancel() here cut the session short */
  int peer_cancelled; /* the other device's user cancelled it: not a failure to show */
  /* Progress and done: library rows or a file arrived since the last event delivered for the
   * device, so the library views should reload. */
  int library_changed;
  /* Pair result: this computer joined, and the group's archive (the first of archives). */
  int joined, archives;
  char archive_name[MC_SYNC_DEVICE_NAME_MAX + 1];
  mc_sync_version version; /* pair result: MC_PAIR_VERSION's */
} sync_event;

/* Receives each event on the main thread. ev is valid during the call only. */
typedef void (*sync_bridge_event_fn)(void *user, const sync_event *ev);

/* Creates and starts sync for lib, with sync.db in config_dir, delivering events to on_event.
 * device_name (UTF-8) is what other devices show; NULL uses the host name. On failure sync
 * stays off and sync_bridge_error() says why. Stops any sync already running first. */
void sync_bridge_start(mc_library *lib, const char *config_dir, const char *device_name,
                       sync_bridge_event_fn on_event, void *user);
/* Stops and frees sync, blocking until its threads end, and drops events still queued.
 * Safe to call when not started. Call before closing the library. */
void sync_bridge_stop(void);
/* The running mc_sync, or NULL if sync is off. */
mc_sync *sync_bridge_get(void);
/* Why the last sync_bridge_start() failed; MC_OK while running or never started. */
mc_status sync_bridge_error(void);

#endif
