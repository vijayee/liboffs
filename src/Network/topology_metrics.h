//
// Created by victor on 5/15/25.
//

#ifndef OFFS_TOPOLOGY_METRICS_H
#define OFFS_TOPOLOGY_METRICS_H

#include "../Actor/actor.h"
#include "peer_connection.h"
#include "node_id.h"
#include "rate_limit.h"
#include "wire.h"
#include "route_tally.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct ring_topology_entry_t {
  node_id_t node_id;
  uint32_t ring_level;
  double rtt_ms;
  float capacity;
  bool is_active_connection;
} ring_topology_entry_t;

/* Create-time back-pointer to the owning network (immutable: set
   once in network_create before any actor runs; read-only field,
   same class as the config/actor-address reads the actor-boundary
   rule blesses). Lets health snapshots ride the network actor's
   round-trip machinery without a separate health context field. */
typedef struct network_t network_t;

/* ---- Phase 0 churn metrics (SELF_INFLICTED_CHURN.md §8, slice 1) ----
   Observation-only counters, duplicate-arrival LRU and 64-record lookup
   ring. Single writer: the network actor. Plain uint64_t — no locks. */

#define CHURN_LOOKUP_RING_CAPACITY 64
#define CHURN_DUP_LRU_CAPACITY 256
#define CHURN_RESPONSE_LRU_CAPACITY 64

typedef enum churn_lookup_reason_e {
  CHURN_LOOKUP_OPEN = 0,      /* in-flight */
  CHURN_LOOKUP_FOUND = 1,
  CHURN_LOOKUP_NOT_FOUND = 2,
  CHURN_LOOKUP_TTL = 3,
  CHURN_LOOKUP_DEADLINE = 4,  /* 30s wanted-list deadline sweep */
  CHURN_LOOKUP_CANCELLED = 5, /* requester stream died, entry pruned */
} churn_lookup_reason_e;

/* Counter-only view (also the snapshot/render struct — the dup LRU array
   and the ring array are deliberately excluded from snapshots; the LRU
   occupancy rides in stats as dup_lru_count). Granularity: find_requested,
   find_hops_forwarded, ttl_expiries, and the store/background counters are
   ONE per event; not_found_notifies is one per notified requester;
   block_reply_events/bytes are one per requester DELIVERY (an entry with N
   requesters counts N events at a found branch). */
typedef struct churn_metrics_stats_t {
  /* find */
  uint64_t find_requested;
  uint64_t find_hops_forwarded;
  uint64_t duplicate_query_arrivals;
  uint64_t not_found_notifies;
  uint64_t ttl_expiries;
  uint64_t block_reply_events;
  uint64_t block_reply_bytes;
  /* store */
  uint64_t store_requests;
  uint64_t store_acks;
  uint64_t store_ops_started;   /* origin store fan-outs tracked in the ring */
  uint64_t store_ops_zero_acks; /* finalized non-aborted stores with 0 acks */
  /* route choice (Phase 0 slice 3) — each counter is ONE per event */
  uint64_t route_sel_connmgr;
  uint64_t route_sel_eabf;
  uint64_t route_sel_ring;
  uint64_t route_sel_flood;
  uint64_t route_rej_dedup;
  uint64_t route_rej_weight;
  uint64_t route_rej_relay;
  uint64_t route_rej_liveness;
  uint64_t route_rej_other;
  uint64_t ring_admissions_unmeasured;
  uint64_t ring_insert_dropped_full;
  uint64_t closest_cache_short_circuit;
  /* Phase 2 §2.3: ONE per duplicate found-response relay dropped (an
     intermediate that already relayed this (origin, message_id) once). */
  uint64_t found_dup_relays_dropped;
  /* Phase 2 §2.3 (find cancel): ONE per origin CANCEL EVENT (all peers —
     the per-peer sends are not counted separately). */
  uint64_t find_cancels_sent;
  /* ONE per node that RELAYED the cancel ONCE for a (origin, message_id)
     (cancel-marker claim; repeat cancels for the same query never re-relay). */
  uint64_t find_cancels_relayed;
  /* Phase 3 §3.3: ONE per successful re-bin where the measurement actually
     moved the node into a different ring (ring_set_rebin via the three
     measurement hooks — ping RTT, closest-nodes samples, measure-nodes
     samples). Same-ring re-bins do NOT count: the placement never changed. */
  uint64_t ring_rebins;
  /* background */
  uint64_t seeks_sent;
  uint64_t seek_offers_rx;
  uint64_t rank_sends;
  uint64_t ping_block_rx;
  uint64_t closest_nodes_rx;
  uint64_t bg_rx_bytes;
  uint64_t bg_tx_bytes;
  size_t dup_lru_count;   /* observation LRU occupancy (render/snapshot) */
} churn_metrics_stats_t;

typedef struct churn_dup_entry_t {
  node_id_t origin_id;
  uint64_t message_id;
  uint64_t last_seen_ms;
} churn_dup_entry_t;

/* Found-response relay LRU entry (Phase 2 §2.3): first found response per
   (origin, message_id) relays; within-window repeats are dropped. No
   recency is tracked — capacity-evict only. */
typedef struct churn_response_entry_t {
  node_id_t origin_id;
  uint64_t message_id;
} churn_response_entry_t;

/* Find-cancel relay marker (Phase 2 §2.3): a node relays a given
   (origin, message_id) cancel at most once; the second arrival of the same
   cancel at the same node is a no-op. Kept as a tiny fixed table (separate
   from the query/response namespaces so repeat cancels never pollute
   duplicate_query_arrivals or found_dup_relays_dropped); capacity-evict
   overwrites the oldest slot (index 0, insert order shift). */
#define CHURN_CANCEL_MARKER_CAPACITY 16

typedef struct churn_cancel_marker_t {
  node_id_t origin_id;
  uint64_t message_id;
} churn_cancel_marker_t;

typedef struct churn_lookup_record_t {
  node_id_t origin_id;
  uint64_t message_id;
  uint8_t hash_prefix[8];   /* first 8 bytes of the block hash */
  uint64_t start_time_ms;
  uint32_t hops_forwarded;
  uint32_t dup_arrivals;
  uint64_t reply_bytes;
  uint8_t reason;           /* churn_lookup_reason_e */
} churn_lookup_record_t;

#define CHURN_STORE_RING_CAPACITY 32

typedef enum churn_store_reason_e {
  CHURN_STORE_OPEN = 0,            /* in-flight */
  CHURN_STORE_COMPLETED = 1,       /* every forward slot answered */
  CHURN_STORE_TIMEOUT = 2,         /* deadline sweep finalized the pending */
  CHURN_STORE_NO_HOPS = 3,         /* next_hop_count == 0 at fan-out */
  CHURN_STORE_ABORTED_NO_DATA = 4, /* carried bytes unreadable; never sent */
} churn_store_reason_e;

typedef struct churn_store_record_t {
  uint64_t message_id;
  uint8_t hash_prefix[8];     /* first 8 bytes of the block hash */
  uint16_t replicas_needed;
  uint16_t hops_sent;
  uint16_t accepted_count;
  uint16_t decline_count;
  uint16_t replicas_remaining; /* pending's post-decrement value at last ack */
  uint64_t start_time_ms;
  uint64_t finalize_time_ms;
  uint8_t reason;             /* churn_store_reason_e; OPEN = in-flight */
} churn_store_record_t;

typedef struct churn_metrics_t {
  churn_metrics_stats_t stats;
  /* Observation-only LRU of (origin_id, message_id): repeat arrival ->
     stats.duplicate_query_arrivals++ only. NEVER consulted by routing.
     Occupancy is stats.dup_lru_count. */
  churn_dup_entry_t dup_lru[CHURN_DUP_LRU_CAPACITY];
  /* Found-response relay LRU: first claimed (origin_id, message_id) found
     response relays upstream; repeat claims within the window drop the
     relay (found_dup_relays_dropped++). Capacity-evict: entries append
     while there is room and otherwise overwrite slot 0 — no recency, so an
     evicted key that re-arrives claims first-seen again. Occupancy is
     stats-independent (rendered nowhere). */
  churn_response_entry_t response_lru[CHURN_RESPONSE_LRU_CAPACITY];
  size_t response_lru_count;
  /* Find-cancel relay markers: one entry per (origin_id, message_id) this
     node has already relayed a cancel for. Full table overwrites the oldest
     (slot 0, insert-order shift). Occupancy is marker_count. */
  churn_cancel_marker_t cancel_markers[CHURN_CANCEL_MARKER_CAPACITY];
  size_t marker_count;
  /* Recent lookups ring: records written at index ring_count % capacity;
     overwrite is silent (oldest record). ring_count is monotonic. */
  churn_lookup_record_t ring[CHURN_LOOKUP_RING_CAPACITY];
  size_t ring_count;
  /* Recent store origins ring: records written at store_ring_count %
     capacity; overwrite is silent. Only pending-tracked (reply_to set)
     origins and unreadable-carry aborts are recorded. */
  churn_store_record_t store_ring[CHURN_STORE_RING_CAPACITY];
  size_t store_ring_count;
} churn_metrics_t;

typedef struct topology_metrics_t {
  actor_t actor;

  peer_metrics_snapshot_t* peer_snapshots;
  size_t peer_snapshot_count;
  size_t peer_snapshot_capacity;

  ring_topology_entry_t* ring_entries;
  size_t ring_entry_count;
  size_t ring_entry_capacity;

  size_t total_connections;
  float avg_hebbian_weight;
  uint64_t total_rpc_calls[PEER_RPC_TYPE_COUNT];

  // Aggregated rate limit stats across all peers
  uint64_t total_rate_limit_accepted[RPC_TYPE_COUNT];
  uint64_t total_rate_limit_rejected[RPC_TYPE_COUNT];
  float avg_rate_limit_tokens[RPC_TYPE_COUNT];
  float effective_rate[RPC_TYPE_COUNT];  // Inverse-scaled effective rate at current network size

  struct network_t* network;   /* create-time back-pointer, immutable */
  uint64_t collect_interval_ms;
  churn_metrics_t churn;
} topology_metrics_t;

topology_metrics_t* topology_metrics_create(scheduler_pool_t* pool);
void topology_metrics_destroy(topology_metrics_t* metrics);
void topology_metrics_dispatch(void* state, message_t* msg);

void topology_metrics_update_peers(topology_metrics_t* metrics,
                                    const peer_metrics_snapshot_t* snapshots,
                                    size_t count);
void topology_metrics_update_rings(topology_metrics_t* metrics,
                                    const ring_topology_entry_t* entries,
                                    size_t count);

/* Phase 0 churn — observation hooks (all run on the network actor). */
void topology_metrics_churn_tx(topology_metrics_t* metrics,
                               uint8_t wire_type, size_t wire_bytes);
void topology_metrics_churn_rx(topology_metrics_t* metrics,
                               uint8_t wire_type, size_t wire_bytes);
/* Observe an inbound find query (origin, message_id): dup LRU +
   duplicate_query_arrivals + matching open-record dup_arrivals bump. */
void topology_metrics_churn_query_rx(topology_metrics_t* metrics,
                                     const node_id_t* origin_id,
                                     uint64_t message_id, uint64_t now_ms);
/* Claim a (origin_id, message_id) query for processing (Phase 2 §2.2
   enforcement). Returns true for the FIRST claimant (process the query);
   false for repeats (already claimed in this window — drop). Repeats still
   bump duplicate_query_arrivals and the matching OPEN record's
   dup_arrivals. */
bool topology_metrics_churn_query_claim(topology_metrics_t* metrics,
                                        const node_id_t* origin_id,
                                        uint64_t message_id, uint64_t now_ms);
/* Claim a found RESPONSE for relaying (Phase 2 §2.3): true = first (relay it);
   false = duplicate of an already-relayed found for this (origin, message_id)
   (drop the relay; the block still may be cached by the caller). Repeats
   bump stats.found_dup_relays_dropped. The LRU is capacity-evict (see the
   churn_metrics_t comment): a first-seen key appends while there is room and
   otherwise overwrites slot 0. Callers NULL-guard the metrics like the
   churn_query_claim site (no metrics must not suppress relays). */
bool topology_metrics_churn_response_claim(topology_metrics_t* metrics,
                                           const node_id_t* origin_id,
                                           uint64_t message_id);
/* PURE peek (Phase 2 §2.3 find cancel): reports whether the (origin_id,
   message_id) key is resident in the dup LRU WITHOUT claiming or counting —
   a cancel arrival must never pollute duplicate_query_arrivals or refresh
   the query window. */
bool topology_metrics_churn_query_claimed(topology_metrics_t* metrics,
                                          const node_id_t* origin_id,
                                          uint64_t message_id);
/* Find-cancel relay marker (Phase 2 §2.3): true = this node has NOT yet
   relayed a cancel for this (origin, message_id) and now marks it (relay
   once per node); false = already marked (skip the relay). Capacity-evict
   overwrites the oldest marker (see churn_metrics_t). Separate from the
   query/response namespaces so cancel bookkeeping never pollutes
   duplicate_query_arrivals or found_dup_relays_dropped. */
bool topology_metrics_churn_cancel_marked(topology_metrics_t* metrics,
                                          const node_id_t* origin_id,
                                          uint64_t message_id);
/* Bump hops_forwarded on the open record matching (origin_id, message_id). */
void topology_metrics_churn_record_hop(topology_metrics_t* metrics,
                                       const node_id_t* origin_id,
                                       uint64_t message_id);
/* Origin-side lifecycle: open on a NEW wanted entry, close at a
   termination site. Close on a missing/already-closed record is a no-op. */
void topology_metrics_churn_lookup_open(topology_metrics_t* metrics,
                                        uint64_t message_id,
                                        const node_id_t* origin_id,
                                        const uint8_t* block_hash,
                                        uint64_t now_ms);
void topology_metrics_churn_lookup_close(topology_metrics_t* metrics,
                                         uint64_t message_id,
                                         const node_id_t* origin_id,
                                         churn_lookup_reason_e reason,
                                         uint64_t reply_bytes);

/* Aggregate one route-choice tally (Phase 0 slice 3, observation only):
   increments the 4 route_sel_* counters by the tally's selection source
   and the 5 route_rej_* counters from its reject fields. Both arguments
   NULL-tolerant; run on the network actor right after find/store execute
   returns. */
void topology_metrics_churn_route_observed(topology_metrics_t* metrics,
                                           const churn_route_tally_t* route);

/* Store lifecycle (origin-side; all on the network actor). */
void topology_metrics_churn_store_open(topology_metrics_t* metrics,
                                       uint64_t message_id,
                                       const uint8_t* block_hash,
                                       uint16_t replicas_needed,
                                       uint16_t hops_sent,
                                       uint64_t now_ms);
/* Observe a store ack at the origin: bumps accepted/decline on the open
   record and mirrors the pending's post-decrement replicas_remaining. */
void topology_metrics_churn_store_ack(topology_metrics_t* metrics,
                                      uint64_t message_id, uint8_t accepted,
                                      uint16_t replicas_remaining_at_origin);
/* Finalize a store record with a real reason (OPEN is not valid). Finalize
   on a missing/already-closed record is a no-op. */
void topology_metrics_churn_store_close(topology_metrics_t* metrics,
                                        uint64_t message_id,
                                        churn_store_reason_e reason);

#endif