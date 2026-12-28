/* Introductions: how a new member gets through to one that hasn't heard of it.
 *
 * A device that joins a group learns every member's key at once, but the members other than the
 * one it was paired with hear of it only as their own sessions bring the news. Until then they'd
 * refuse it. So every member vouches for each member to each other one: a MAC over its uid and
 * key, under a key only the one that vouches and the one it's meant for can derive (from their
 * static keys). The vouchers are published in capabilities.state, so the new device has some from
 * its first session, and needs nobody else around to use them. When a member doesn't recognise
 * it, it shows that member its vouchers (MC_MODE_INTRO), and the ordinary session handshake then proves that it holds the key.
 *
 * Unlike a secret shared by the group, a voucher is of no use to anyone but the device it
 * names, and a removed device can't use what it knows to get another one in. See
 * "Introductions" in docs/sync-protocol.md. Internal to core. */
#ifndef MC_SYNC_INTRODUCE_H
#define MC_SYNC_INTRODUCE_H

#include <stdint.h>

#include <yyjson.h>

#include "sync/channel.h"
#include "sync/sync_internal.h"

/* A signature of who's in the group, with which keys; 0 outside a group or on an error. */
uint64_t mc_group_signature(mc_sync_conn *c);

/* Adds this device's vouchers to its capabilities.state (root of doc): "vouch", an object of
 * members, each an object of the other members and the MAC for each. */
void mc_vouch_state_add(mc_sync *sync, mc_sync_conn *c, yyjson_mut_doc *doc, yyjson_mut_val *root);

/* The new member, on a channel connected in MC_MODE_INTRO to the device that should be peer:
 * shows it the vouchers. MC_OK if it now knows this device; MC_ERR_NOT_FOUND if there's no
 * voucher to show. */
mc_status mc_introduce_ask(mc_sync_conn *c, mc_channel *ch, const char *peer);

/* The other, on an accepted MC_MODE_INTRO channel. Whether a member was added. */
int mc_introduce_serve(mc_sync_conn *c, mc_channel *ch);

#endif
