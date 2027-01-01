#include "topology_metrics.h"
#include "../Util/allocator.h"
#include "wire.h"
#include <string.h>
#include <time.h>

topology_metrics_t* topology_metrics_create(scheduler_pool_t* pool) {
  topology_metrics_t* metrics = get_clear_memory(sizeof(topology_metrics_t));
  if (metrics == NULL) return NULL;

  metrics->peer_snapshot_capacity = 16;
  metrics->peer_snapshots = get_clear_memory(metrics->peer_snapshot_capacity * sizeof(peer_metrics_snapshot_t));
  metrics->peer_snapshot_count = 0;

  metrics->ring_entry_capacity = 64;
  metrics->ring_entries = get_clear_memory(metrics->ring_entry_capacity * sizeof(ring_topology_entry_t));
  metrics->ring_entry_count = 0;

  metrics->collect_interval_ms = 300000;  // 5 minutes
  metrics->total_connections = 0;
  metrics->avg_hebbian_weight = 0.0f;
  memset(metrics->total_rpc_calls, 0, sizeof(metrics->total_rpc_calls));

  if (pool != NULL) {
    actor_init(&metrics->actor, metrics, topology_metrics_dispatch, pool);
  }
  return metrics;
}

void topology_metrics_destroy(topology_metrics_t* metrics) {
  if (metrics == NULL) return;
  free(metrics->peer_snapshots);
  free(metrics->ring_entries);
  if (metrics->actor.pool != NULL) {
    actor_destroy(&metrics->actor);
  }
  free(metrics);
}

void topology_metrics_dispatch(void* state, message_t* msg) {
  if (state == NULL || msg == NULL) return;
  topology_metrics_t* metrics = (topology_metrics_t*)state;
  (void)metrics;

  switch (msg->type) {
    case TOPOLOGY_METRICS_UPDATE: {
      // Peer/ring updates arrive via direct function calls
      // (topology_metrics_update_peers, topology_metrics_update_rings).
      // This message type is reserved for async push-based updates.
      break;
    }
    default:
      break;
  }

}

void topology_metrics_update_peers(topology_metrics_t* metrics,
                                    const peer_metrics_snapshot_t* snapshots,
                                    size_t count) {
  if (metrics == NULL || snapshots == NULL) return;
  if (count > metrics->peer_snapshot_capacity) {
    size_t new_capacity = count * 2;
    peer_metrics_snapshot_t* new_snapshots = get_clear_memory(new_capacity * sizeof(peer_metrics_snapshot_t));
    if (new_snapshots == NULL) return;
    free(metrics->peer_snapshots);
    metrics->peer_snapshots = new_snapshots;
    metrics->peer_snapshot_capacity = new_capacity;
  }
  memcpy(metrics->peer_snapshots, snapshots, count * sizeof(peer_metrics_snapshot_t));
  metrics->peer_snapshot_count = count;

  metrics->total_connections = 0;
  float total_weight = 0.0f;
  memset(metrics->total_rpc_calls, 0, sizeof(metrics->total_rpc_calls));
  for (size_t index = 0; index < count; index++) {
    if (snapshots[index].connected) {
      metrics->total_connections++;
    }
    total_weight += snapshots[index].hebbian_weight;
    for (size_t rpc = 0; rpc < PEER_RPC_TYPE_COUNT; rpc++) {
      metrics->total_rpc_calls[rpc] += snapshots[index].rpc_count[rpc];
    }
  }
  metrics->avg_hebbian_weight = count > 0 ? total_weight / (float)count : 0.0f;

  // Aggregate rate limit stats
  memset(metrics->total_rate_limit_accepted, 0, sizeof(metrics->total_rate_limit_accepted));
  memset(metrics->total_rate_limit_rejected, 0, sizeof(metrics->total_rate_limit_rejected));
  memset(metrics->avg_rate_limit_tokens, 0, sizeof(metrics->avg_rate_limit_tokens));

  for (size_t index = 0; index < count; index++) {
    for (size_t rpc = 0; rpc < RPC_TYPE_COUNT; rpc++) {
      metrics->total_rate_limit_accepted[rpc] += snapshots[index].rate_limit_accepted[rpc];
      metrics->total_rate_limit_rejected[rpc] += snapshots[index].rate_limit_rejected[rpc];
      metrics->avg_rate_limit_tokens[rpc] += snapshots[index].rate_limit_tokens[rpc];
    }
  }
  if (count > 0) {
    for (size_t rpc = 0; rpc < RPC_TYPE_COUNT; rpc++) {
      metrics->avg_rate_limit_tokens[rpc] /= (float)count;
    }
  }
  // Copy effective rates from first snapshot (all peers in same network see same rates)
  if (count > 0) {
    memcpy(metrics->effective_rate, snapshots[0].rate_limit_effective_rate,
           sizeof(metrics->effective_rate));
  }
}

void topology_metrics_update_rings(topology_metrics_t* metrics,
                                    const ring_topology_entry_t* entries,
                                    size_t count) {
  if (metrics == NULL || entries == NULL) return;
  if (count > metrics->ring_entry_capacity) {
    size_t new_capacity = count * 2;
    ring_topology_entry_t* new_entries = get_clear_memory(new_capacity * sizeof(ring_topology_entry_t));
    if (new_entries == NULL) return;
    free(metrics->ring_entries);
    metrics->ring_entries = new_entries;
    metrics->ring_entry_capacity = new_capacity;
  }
  memcpy(metrics->ring_entries, entries, count * sizeof(ring_topology_entry_t));
  metrics->ring_entry_count = count;
}

/* ---- Phase 0 churn metrics (observation-only) ---- */

static const uint8_t churn_background_classes[] = {
  WIRE_SEEKING_BLOCKS, WIRE_SEEKING_BLOCKS_RESPONSE,
  WIRE_RANK_BLOCK,
  WIRE_PING_BLOCK, WIRE_PING_BLOCK_RESPONSE,
  WIRE_GOSSIP, WIRE_GOSSIP_PULL,
  WIRE_ANTI_ENTROPY, WIRE_ANTI_ENTROPY_OFFER, WIRE_ANTI_ENTROPY_RESPONSE,
  WIRE_CLOSEST_NODES, WIRE_CLOSEST_NODES_RESPONSE, WIRE_CLOSEST_NODES_PROGRESS,
  WIRE_MEASURE_NODES, WIRE_MEASURE_NODES_RESPONSE,
};

static bool churn_is_background_class(uint8_t wire_type) {
  for (size_t class_index = 0; class_index < sizeof(churn_background_classes);
       class_index++) {
    if (churn_background_classes[class_index] == wire_type) return true;
  }
  return false;
}

void topology_metrics_churn_tx(topology_metrics_t* metrics,
                               uint8_t wire_type, size_t wire_bytes) {
  if (metrics == NULL || wire_bytes == 0) return;
  switch (wire_type) {
    case WIRE_FIND_BLOCK:
      metrics->churn.stats.find_hops_forwarded++;
      break;
    case WIRE_SEEKING_BLOCKS:
      metrics->churn.stats.seeks_sent++;
      break;
    case WIRE_RANK_BLOCK:
      metrics->churn.stats.rank_sends++;
      break;
    default:
      break;
  }
  if (churn_is_background_class(wire_type)) {
    metrics->churn.stats.bg_tx_bytes += wire_bytes;
  }
}

void topology_metrics_churn_rx(topology_metrics_t* metrics,
                               uint8_t wire_type, size_t wire_bytes) {
  if (metrics == NULL || wire_bytes == 0) return;
  switch (wire_type) {
    case WIRE_STORE_BLOCK:
      metrics->churn.stats.store_requests++;
      break;
    case WIRE_STORE_BLOCK_RESPONSE:
      metrics->churn.stats.store_acks++;
      break;
    case WIRE_SEEKING_BLOCKS_RESPONSE:
      metrics->churn.stats.seek_offers_rx++;
      break;
    case WIRE_PING_BLOCK:
      metrics->churn.stats.ping_block_rx++;
      break;
    case WIRE_CLOSEST_NODES:
    case WIRE_CLOSEST_NODES_RESPONSE:
    case WIRE_CLOSEST_NODES_PROGRESS:
      metrics->churn.stats.closest_nodes_rx++;
      break;
    default:
      break;
  }
  if (churn_is_background_class(wire_type)) {
    metrics->churn.stats.bg_rx_bytes += wire_bytes;
  }
}

/* Find the open ring record matching (origin_id, message_id), or NULL.
   Only reason==OPEN records match. */
static churn_lookup_record_t* churn_find_open_record(
    churn_metrics_t* churn, const node_id_t* origin_id, uint64_t message_id) {
  if (churn == NULL || origin_id == NULL) return NULL;
  size_t start = churn->ring_count > CHURN_LOOKUP_RING_CAPACITY
                     ? churn->ring_count - CHURN_LOOKUP_RING_CAPACITY
                     : 0;
  for (size_t index = start; index < churn->ring_count; index++) {
    churn_lookup_record_t* record =
        &churn->ring[index % CHURN_LOOKUP_RING_CAPACITY];
    if (record->reason == CHURN_LOOKUP_OPEN &&
        record->message_id == message_id &&
        node_id_equals(&record->origin_id, origin_id)) {
      return record;
    }
  }
  return NULL;
}

static churn_dup_entry_t* churn_dup_find(churn_metrics_t* churn,
                                         const node_id_t* origin_id,
                                         uint64_t message_id) {
  for (size_t entry_index = 0; entry_index < churn->stats.dup_lru_count;
       entry_index++) {
    if (churn->dup_lru[entry_index].message_id == message_id &&
        node_id_equals(&churn->dup_lru[entry_index].origin_id, origin_id)) {
      return &churn->dup_lru[entry_index];
    }
  }
  return NULL;
}

/* Claim a (origin_id, message_id) query (Phase 2 §2.2): a repeat arrival is
   counted (duplicate_query_arrivals + matching OPEN record dup_arrivals) and
   reported as false; a first-seen arrival is entered into the dup LRU and
   reported as true. */
bool topology_metrics_churn_query_claim(topology_metrics_t* metrics,
                                        const node_id_t* origin_id,
                                        uint64_t message_id, uint64_t now_ms) {
  if (metrics == NULL || origin_id == NULL) return false;
  churn_metrics_t* churn = &metrics->churn;
  churn_dup_entry_t* entry = churn_dup_find(churn, origin_id, message_id);
  if (entry != NULL) {
    churn->stats.duplicate_query_arrivals++;
    entry->last_seen_ms = now_ms;
    churn_lookup_record_t* record =
        churn_find_open_record(churn, origin_id, message_id);
    if (record != NULL) record->dup_arrivals++;
    return false;
  }
  if (churn->stats.dup_lru_count < CHURN_DUP_LRU_CAPACITY) {
    entry = &churn->dup_lru[churn->stats.dup_lru_count++];
    entry->origin_id = *origin_id;
    entry->message_id = message_id;
    entry->last_seen_ms = now_ms;
  } else {
    /* LRU evict: overwrite the least recently seen entry. */
    size_t oldest = 0;
    for (size_t entry_index = 1; entry_index < churn->stats.dup_lru_count;
         entry_index++) {
      if (churn->dup_lru[entry_index].last_seen_ms <
          churn->dup_lru[oldest].last_seen_ms) {
        oldest = entry_index;
      }
    }
    entry = &churn->dup_lru[oldest];
    entry->origin_id = *origin_id;
    entry->message_id = message_id;
    entry->last_seen_ms = now_ms;
  }
  return true;
}

/* Observation-only wrapper over the claim: counters and the OPEN record's
   dup_arrivals are bumped on every arrival (first or repeat) exactly as
   before enforcement, so the churn report stays a faithful record. */
void topology_metrics_churn_query_rx(topology_metrics_t* metrics,
                                     const node_id_t* origin_id,
                                     uint64_t message_id, uint64_t now_ms) {
  (void)topology_metrics_churn_query_claim(metrics, origin_id, message_id,
                                           now_ms);
}

/* Phase 2 §2.3: found-response relay LRU. Dedups (origin_id, message_id);
   capacity-evict without recency (a first-seen key overwrites slot 0 when
   full — an evicted key that re-arrives claims first-seen again). */
static bool churn_response_find(const churn_metrics_t* churn,
                                const node_id_t* origin_id,
                                uint64_t message_id) {
  for (size_t entry_index = 0; entry_index < churn->response_lru_count;
       entry_index++) {
    if (churn->response_lru[entry_index].message_id == message_id &&
        node_id_equals(&churn->response_lru[entry_index].origin_id, origin_id)) {
      return true;
    }
  }
  return false;
}

/* Claim a found response for relaying: the first claimant relays (true);
   a repeat while the key is resident is a dropped duplicate (false +
   found_dup_relays_dropped). Callers NULL-guard the metrics (the query
   claim site pattern) so no-metrics operation never suppresses relays. */
bool topology_metrics_churn_response_claim(topology_metrics_t* metrics,
                                           const node_id_t* origin_id,
                                           uint64_t message_id) {
  if (metrics == NULL || origin_id == NULL) return false;
  churn_metrics_t* churn = &metrics->churn;
  if (churn_response_find(churn, origin_id, message_id)) {
    churn->stats.found_dup_relays_dropped++;
    return false;
  }
  churn_response_entry_t* entry;
  if (churn->response_lru_count < CHURN_RESPONSE_LRU_CAPACITY) {
    entry = &churn->response_lru[churn->response_lru_count++];
  } else {
    /* Capacity-evict: no recency window is tracked, so slot 0 goes. */
    entry = &churn->response_lru[0];
  }
  entry->origin_id = *origin_id;
  entry->message_id = message_id;
  return true;
}

/* Pure read of the dup LRU (no write, no counter — a cancel arrival must
   not pollute the duplicate-arrival observation record). */
bool topology_metrics_churn_query_claimed(topology_metrics_t* metrics,
                                          const node_id_t* origin_id,
                                          uint64_t message_id) {
  if (metrics == NULL || origin_id == NULL) return false;
  return churn_dup_find(&metrics->churn, origin_id, message_id) != NULL;
}

/* Find-cancel relay marker: the first claim for a (origin_id, message_id)
   inserts the marker and returns true; repeats return false. The table is
   capacity-evict without recency: when full, the oldest entry (slot 0)
   shifts out (memmove preserves insert order). */
bool topology_metrics_churn_cancel_marked(topology_metrics_t* metrics,
                                          const node_id_t* origin_id,
                                          uint64_t message_id) {
  if (metrics == NULL || origin_id == NULL) return false;
  churn_metrics_t* churn = &metrics->churn;
  for (size_t index = 0; index < churn->marker_count; index++) {
    churn_cancel_marker_t* marker = &churn->cancel_markers[index];
    if (marker->message_id == message_id &&
        node_id_equals(&marker->origin_id, origin_id)) {
      return false;
    }
  }
  if (churn->marker_count < CHURN_CANCEL_MARKER_CAPACITY) {
    churn->cancel_markers[churn->marker_count].origin_id = *origin_id;
    churn->cancel_markers[churn->marker_count].message_id = message_id;
    churn->marker_count++;
    return true;
  }
  /* Full: drop the oldest marker (slot 0) and append at the tail. */
  memmove(churn->cancel_markers, churn->cancel_markers + 1,
          (CHURN_CANCEL_MARKER_CAPACITY - 1) * sizeof(churn_cancel_marker_t));
  churn->cancel_markers[CHURN_CANCEL_MARKER_CAPACITY - 1].origin_id = *origin_id;
  churn->cancel_markers[CHURN_CANCEL_MARKER_CAPACITY - 1].message_id = message_id;
  return true;
}

void topology_metrics_churn_record_hop(topology_metrics_t* metrics,
                                       const node_id_t* origin_id,
                                       uint64_t message_id) {
  if (metrics == NULL) return;
  churn_lookup_record_t* record = churn_find_open_record(
      &metrics->churn, origin_id, message_id);
  if (record != NULL) record->hops_forwarded++;
}

void topology_metrics_churn_lookup_open(topology_metrics_t* metrics,
                                        uint64_t message_id,
                                        const node_id_t* origin_id,
                                        const uint8_t* block_hash,
                                        uint64_t now_ms) {
  if (metrics == NULL || origin_id == NULL || block_hash == NULL) return;
  churn_metrics_t* churn = &metrics->churn;
  if (churn_find_open_record(churn, origin_id, message_id) != NULL) return;
  churn_lookup_record_t* record =
      &churn->ring[churn->ring_count % CHURN_LOOKUP_RING_CAPACITY];
  memset(record, 0, sizeof(*record));
  record->origin_id = *origin_id;
  record->message_id = message_id;
  memcpy(record->hash_prefix, block_hash, sizeof(record->hash_prefix));
  record->start_time_ms = now_ms;
  record->reason = CHURN_LOOKUP_OPEN;
  churn->ring_count++;
  churn->stats.find_requested++;
}

void topology_metrics_churn_lookup_close(topology_metrics_t* metrics,
                                         uint64_t message_id,
                                         const node_id_t* origin_id,
                                         churn_lookup_reason_e reason,
                                         uint64_t reply_bytes) {
  if (metrics == NULL) return;
  /* OPEN is never a valid close — records must terminate with a real reason
     (allowing it would strand the record open forever). */
  if (reason <= CHURN_LOOKUP_OPEN || reason > CHURN_LOOKUP_CANCELLED) return;
  churn_lookup_record_t* record =
      churn_find_open_record(&metrics->churn, origin_id, message_id);
  if (record == NULL) return;
  record->reason = (uint8_t)reason;
  record->reply_bytes = reply_bytes;
}

/* ---- Phase 0 churn slice 3: route-choice aggregation (observation) ---- */

void topology_metrics_churn_route_observed(topology_metrics_t* metrics,
                                           const churn_route_tally_t* route) {
  if (metrics == NULL || route == NULL) return;
  switch (route->source) {
    case CHURN_ROUTE_SOURCE_CONNMGR:
      metrics->churn.stats.route_sel_connmgr += route->selected;
      break;
    case CHURN_ROUTE_SOURCE_EABF:
      metrics->churn.stats.route_sel_eabf += route->selected;
      break;
    case CHURN_ROUTE_SOURCE_RING:
      metrics->churn.stats.route_sel_ring += route->selected;
      break;
    case CHURN_ROUTE_SOURCE_FLOOD:
      metrics->churn.stats.route_sel_flood += route->selected;
      break;
    default:
      break;
  }
  metrics->churn.stats.route_rej_dedup += route->rejects_dedup;
  metrics->churn.stats.route_rej_weight += route->rejects_weight;
  metrics->churn.stats.route_rej_relay += route->rejects_relay;
  metrics->churn.stats.route_rej_liveness += route->rejects_liveness;
  metrics->churn.stats.route_rej_other += route->rejects_other;
}

/* ---- Phase 0 churn: store lifecycle (observation-only) ---- */

/* Find the open store ring record matching message_id, or NULL.
   Only reason==OPEN records match. */
static churn_store_record_t* churn_store_find_open_record(
    churn_metrics_t* churn, uint64_t message_id) {
  if (churn == NULL) return NULL;
  size_t start = churn->store_ring_count > CHURN_STORE_RING_CAPACITY
                     ? churn->store_ring_count - CHURN_STORE_RING_CAPACITY
                     : 0;
  for (size_t index = start; index < churn->store_ring_count; index++) {
    churn_store_record_t* record =
        &churn->store_ring[index % CHURN_STORE_RING_CAPACITY];
    if (record->reason == CHURN_STORE_OPEN &&
        record->message_id == message_id) {
      return record;
    }
  }
  return NULL;
}

void topology_metrics_churn_store_open(topology_metrics_t* metrics,
                                       uint64_t message_id,
                                       const uint8_t* block_hash,
                                       uint16_t replicas_needed,
                                       uint16_t hops_sent,
                                       uint64_t now_ms) {
  if (metrics == NULL || block_hash == NULL) return;
  churn_metrics_t* churn = &metrics->churn;
  if (churn_store_find_open_record(churn, message_id) != NULL) return;
  churn_store_record_t* record =
      &churn->store_ring[churn->store_ring_count % CHURN_STORE_RING_CAPACITY];
  memset(record, 0, sizeof(*record));
  record->message_id = message_id;
  memcpy(record->hash_prefix, block_hash, sizeof(record->hash_prefix));
  record->replicas_needed = replicas_needed;
  record->hops_sent = hops_sent;
  record->start_time_ms = now_ms;
  record->reason = CHURN_STORE_OPEN;
  churn->store_ring_count++;
  churn->stats.store_ops_started++;
}

void topology_metrics_churn_store_ack(topology_metrics_t* metrics,
                                      uint64_t message_id, uint8_t accepted,
                                      uint16_t replicas_remaining_at_origin) {
  if (metrics == NULL) return;
  churn_store_record_t* record = churn_store_find_open_record(
      &metrics->churn, message_id);
  if (record == NULL) return;
  if (accepted) {
    record->accepted_count++;
  } else {
    record->decline_count++;
  }
  /* Mirror the pending's post-decrement replicas_remaining. */
  record->replicas_remaining = replicas_remaining_at_origin;
}

void topology_metrics_churn_store_close(topology_metrics_t* metrics,
                                        uint64_t message_id,
                                        churn_store_reason_e reason) {
  if (metrics == NULL) return;
  /* OPEN is never a valid close — records must terminate with a real reason
     (allowing it would strand the record open forever). */
  if (reason <= CHURN_STORE_OPEN || reason > CHURN_STORE_ABORTED_NO_DATA) {
    return;
  }
  churn_store_record_t* record = churn_store_find_open_record(
      &metrics->churn, message_id);
  if (record == NULL) return;
  record->reason = (uint8_t)reason;
  record->finalize_time_ms = (uint64_t)time(NULL) * 1000;
  if (reason != CHURN_STORE_ABORTED_NO_DATA &&
      record->accepted_count == 0) {
    metrics->churn.stats.store_ops_zero_acks++;
  }
}