//
// Created by victor on 5/15/25.
//

#ifndef OFFS_WANTED_LIST_H
#define OFFS_WANTED_LIST_H

#include "../Bloom/bloom_filter.h"
#include "../Actor/actor.h"
#include "../Buffer/buffer.h"
#include "../Streams/stream.h"
#include "node_id.h"
#include <stdint.h>
#include <stdbool.h>

#define WANTED_BLOOM_SIZE       4096
#define WANTED_BLOOM_HASHES     3

/* Phase 2 (§2.4): the per-immediate-child table capacity on a wanted
   entry. The origin's fan-out (FIND_BLOCK_FORWARD_FANOUT) is well below
   this; a fan-out wider than the table (defensive — not reachable today)
   leaves child_count == 0, which keeps the legacy flat threshold. */
#define WANTED_CHILDREN_MAX     4

typedef struct wanted_requester_t {
  actor_t*  actor;
  /* The stream that owns `actor` (stream_t is the first member of every
     requester stream type, and actor->state points back at it). The list
     holds a reference: adopted from the NETWORK_LOCAL_FIND_BLOCK payload at
     registration (the sender had adopted it for the in-flight message), so
     the stream outlives every pending reply and the cleanup below releases
     it via stream_t::destructor. NULL for ownerless (fire-and-forget).
     requesters. */
  stream_t* owner;
  void (*owner_destructor)(stream_t*);
  struct wanted_requester_t* next;
} wanted_requester_t;

typedef struct wanted_entry_t {
  buffer_t* hash;
  wanted_requester_t* requesters;
  uint64_t deadline_ms;       /* 0 = no deadline (back-compat; never swept) */
  uint64_t message_id;        /* the FindBlock request's message_id; the origin
                                 checks this against a not-found response's
                                 message_id before counting it, so a stale or
                                 forged not-found for a different request
                                 can't prematurely fail the current search.
                                 0 = unset (no message_id check). */
  /* Search-level verify mode (respiration exhale shed): skip the find's
     local cache check and the origin's block-receipt re-store; the
     found result is still notified with its carried block attached. */
  uint8_t  verify_only;
  uint8_t  fanout_count;      /* # of next-hops the origin fanned out to */
  uint8_t  not_found_count;   /* # of not-found responses received */
  /* Phase 2 (§2.4): per-immediate-child branch terminals. `children[]`
     holds the direct next hops the origin's fan-out actually reached
     (one slot per unique hop); the origin marks a child terminal when
     ITS subtree's not-found relays back (response->path[1]). The flat
     `fanout_count`/`not_found_count` counters above remain as the
     fallback for entries with no recorded children — pathless or
     over-capacity fan-outs — which keep the legacy threshold exactly. */
  node_id_t children[WANTED_CHILDREN_MAX];
  uint8_t   child_terminal[WANTED_CHILDREN_MAX]; /* per-slot terminal flag */
  uint8_t   child_count;          /* # of recorded children (0 = flat mode) */
  uint8_t   child_terminal_count; /* children whose subtree has failed */
  struct wanted_entry_t* next;
} wanted_entry_t;

typedef struct wanted_list_t {
  bloom_filter_t* bloom;
  wanted_entry_t* entries;
  size_t          entry_count;
} wanted_list_t;

/* Callback invoked by wanted_list_sweep for each entry whose deadline_ms has
   passed. The callback takes ownership of the `requesters` list (it must
   release each requester with wanted_requester_list_destroy, which also
   releases the requester stream reference). The `hash` is owned by the sweep;
   the callback may REFERENCE it to keep it alive beyond the callback — the
   sweep calls buffer_destroy(entry->hash) after the callback returns, so a
   REFERENCE bumps the refcount and the sweep's buffer_destroy decrements it
   (net +1 for the callback's result). See audit #5/#9. `message_id` is the
   entry's bound request nonce (0 if unset) — the deadline sweep closes the
   lookup's churn ring record with it. */
typedef void (*wanted_list_sweep_cb)(buffer_t* hash,
                                     wanted_requester_t* requesters,
                                     uint64_t message_id, void* user_data);

wanted_list_t* wanted_list_create(void);
void wanted_list_destroy(wanted_list_t* wl);
bool wanted_list_check(wanted_list_t* wl, buffer_t* hash);
wanted_entry_t* wanted_list_find(wanted_list_t* wl, buffer_t* hash);

/* Get (without removing) an entry. Same as wanted_list_find; named for the
   fanout/not_found accounting use case and for the found-delivery sites that
   probe the entry's bound message_id BEFORE wanted_list_remove (Phase 0
   churn ring closes). */
wanted_entry_t* wanted_list_get(wanted_list_t* wl, buffer_t* hash);

/* Add `actor` as a requester for `hash`. If an entry already exists, only the
   requester is prepended (the existing deadline_ms is preserved). If this is
   a new entry, `deadline_ms` is stored on the entry (0 = no deadline, never
   swept — back-compat). fanout_count and not_found_count start at 0.
   `owner`/: its destructor: the in-flight requester stream reference the
   caller adopted — MOVED INTO this list (the caller must clear its copy);
   released by wanted_requester_list_destroy / wanted_list_prune_requester. */
void wanted_list_add(wanted_list_t* wl, buffer_t* hash, actor_t* actor,
                     stream_t* owner, uint64_t deadline_ms,
                     uint8_t verify_only);

wanted_requester_t* wanted_list_remove(wanted_list_t* wl, buffer_t* hash);
void wanted_requester_list_destroy(wanted_requester_t* requesters);

/* Unregister every requester node whose actor pointer matches. Nodes are
   released (owner stream reference included) via their normal release path.
   Entries left with no requesters are removed. Must be called on the same
   thread as all other wanted_list mutation (the network actor). */
void wanted_list_prune_requester(wanted_list_t* wl, const actor_t* actor);

/* Walk the list, remove every entry whose deadline_ms != 0 and
   deadline_ms <= now_ms, and invoke `cb` for each expired entry with its
   hash and requesters. Entries with deadline_ms == 0 are never swept.
   Returns the number of entries swept. See audit #5/#9. */
size_t wanted_list_sweep(wanted_list_t* wl, uint64_t now_ms,
                         wanted_list_sweep_cb cb, void* user_data);

/* Phase 2 (§2.4): record the immediate children the origin's fan-out
   actually reached (the ids whose find send returned 0) on the entry for
   `hash`. Up to WANTED_CHILDREN_MAX unique ids are recorded in arrival
   order; duplicate ids collapse into one slot and the terminal flags are
   zeroed (fresh fan-out). If `child_count` exceeds the table capacity (or
   is 0) the entry's child table is left EMPTY, which keeps the legacy flat
   threshold (0 children recorded = flat mode). The call REPLACES the
   entry's child table (the forwarding case calls it once, right after the
   entry's fanout_count is set). Same thread as all other wanted_list
   mutation. */
void wanted_list_record_children(wanted_list_t* wl, buffer_t* hash,
                                 const node_id_t* child_ids,
                                 uint8_t child_count);

/* Phase 2 (§2.4): mark the immediate child `child_id` terminal on the
   entry for `hash` — its subtree has reported not-found back to the
   origin. Returns true when `child_id` is among the entry's recorded
   children: the branch is terminal now (first arrival) or already was
   (an idempotent re-arrival — a subtree may relay more than one not-found
   for distinct dead-end branches, and every one of them must stay
   attributed to that child instead of falling back to the flat counter).
   Returns false when there is nothing to mark against — no entry, no
   recorded children (flat mode), or a `child_id` the fan-out never sent
   to (relay-reshaped path): the caller then applies the legacy flat
   threshold. Same thread as all other wanted_list mutation. */
bool wanted_list_mark_child_terminal(wanted_list_t* wl, buffer_t* hash,
                                     const node_id_t* child_id);

/* Phase 2 (§2.4): true when the entry has recorded children and every one
   of them is terminal — the origin's failing condition for entries in
   child mode. Always false for a flat-mode entry (child_count == 0) or a
   NULL entry. Same thread as all other wanted_list read/mutation. */
bool wanted_list_children_all_terminal(wanted_entry_t* entry);

#endif // OFFS_WANTED_LIST_H
