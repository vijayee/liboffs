/*
 * topology_report.c — CBOR wire protocol for topology metrics reports
 */

#include "topology_report.h"
#include "endpoint.h"
#include "../Util/allocator.h"
#include "../Util/log.h"
#include "../Platform/platform_posix_compat.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#define CLOSE_SOCKET closesocket
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#define CLOSE_SOCKET close
#endif

static cbor_item_t* _node_id_to_cbor(const node_id_t* node_id) {
  return cbor_build_bytestring(node_id->hash, NODE_ID_HASH_SIZE);
}

static int _cbor_to_node_id(cbor_item_t* item, node_id_t* out) {
  if (!cbor_isa_bytestring(item)) return -1;
  size_t byte_len = cbor_bytestring_length(item);
  if (byte_len < NODE_ID_HASH_SIZE) return -1;
  const unsigned char* data = cbor_bytestring_handle(item);
  if (data == NULL) return -1;
  memcpy(out->hash, data, NODE_ID_HASH_SIZE);
  snprintf(out->str, NODE_ID_STRING_SIZE, "%02x%02x%02x%02x...",
           data[0], data[1], data[2], data[3]);
  return 0;
}

/* Encode the Phase 0 churn counters as a nested string-keyed map.
   Returns NULL only when the caller passed no stats pointer (no churn
   section is emitted) or a libcbor map operation failed. */
static cbor_item_t* churn_report_encode(const churn_metrics_stats_t* churn_stats) {
  if (churn_stats == NULL) return NULL;

  static const char* churn_counter_keys[] = {
    "find_requested",          "find_hops_forwarded",
    "duplicate_query_arrivals", "not_found_notifies",
    "ttl_expiries",            "block_reply_events",
    "block_reply_bytes",       "store_requests",
    "store_acks",              "store_ops_started",
    "store_ops_zero_acks",     "route_sel_connmgr",
    "route_sel_eabf",          "route_sel_ring",
    "route_sel_flood",         "route_rej_dedup",
    "route_rej_weight",        "route_rej_relay",
    "route_rej_liveness",      "route_rej_other",
    "ring_admissions_unmeasured",
    "ring_insert_dropped_full",
    "closest_cache_short_circuit",
    "found_dup_relays_dropped",
    "find_cancels_sent",       "find_cancels_relayed",
    "ring_rebins",             "seeks_sent",
    "seek_offers_rx",
    "rank_sends",              "ping_block_rx",
    "closest_nodes_rx",        "bg_rx_bytes",
    "bg_tx_bytes"};
  const uint64_t* churn_counter_values[] = {
    &churn_stats->find_requested,           &churn_stats->find_hops_forwarded,
    &churn_stats->duplicate_query_arrivals, &churn_stats->not_found_notifies,
    &churn_stats->ttl_expiries,             &churn_stats->block_reply_events,
    &churn_stats->block_reply_bytes,        &churn_stats->store_requests,
    &churn_stats->store_acks,               &churn_stats->store_ops_started,
    &churn_stats->store_ops_zero_acks,      &churn_stats->route_sel_connmgr,
    &churn_stats->route_sel_eabf,           &churn_stats->route_sel_ring,
    &churn_stats->route_sel_flood,          &churn_stats->route_rej_dedup,
    &churn_stats->route_rej_weight,         &churn_stats->route_rej_relay,
    &churn_stats->route_rej_liveness,       &churn_stats->route_rej_other,
    &churn_stats->ring_admissions_unmeasured,
    &churn_stats->ring_insert_dropped_full,
    &churn_stats->closest_cache_short_circuit,
    &churn_stats->found_dup_relays_dropped,
    &churn_stats->find_cancels_sent,
    &churn_stats->find_cancels_relayed,
    &churn_stats->ring_rebins,
    &churn_stats->seeks_sent,               &churn_stats->seek_offers_rx,
    &churn_stats->rank_sends,               &churn_stats->ping_block_rx,
    &churn_stats->closest_nodes_rx,         &churn_stats->bg_rx_bytes,
    &churn_stats->bg_tx_bytes};
  size_t churn_counter_count =
    sizeof(churn_counter_keys) / sizeof(churn_counter_keys[0]);

  /* 34 uint64 counters above + the dup LRU occupancy appended last. */
  cbor_item_t* churn_map = cbor_new_definite_map(churn_counter_count + 1);
  for (size_t churn_index = 0; churn_index < churn_counter_count; churn_index++) {
    bool added = cbor_map_add(churn_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string(churn_counter_keys[churn_index])),
      .value = cbor_move(cbor_build_uint64(*churn_counter_values[churn_index]))});
    if (!added) {
      cbor_decref(&churn_map);
      return NULL;
    }
  }

  /* dup_lru_count is size_t, not uint64_t, so it rides outside the
     counter table instead of through a pointer cast. */
  bool dup_added = cbor_map_add(churn_map, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("dup_lru_count")),
    .value = cbor_move(cbor_build_uint64((uint64_t)churn_stats->dup_lru_count))});
  if (!dup_added) {
    cbor_decref(&churn_map);
    return NULL;
  }
  return churn_map;
}

cbor_item_t* topology_report_encode(const node_id_t* reporter_id,
                                    uint64_t timestamp_ms,
                                    const topology_metrics_t* metrics) {
  cbor_item_t* root = cbor_new_definite_map(12);

  /* reporter node_id */
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("node_id")),
    .value = cbor_move(_node_id_to_cbor(reporter_id))
  });

  /* timestamp */
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("timestamp_ms")),
    .value = cbor_move(cbor_build_uint64(timestamp_ms))
  });

  /* total_connections */
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("total_connections")),
    .value = cbor_move(cbor_build_uint64(metrics->total_connections))
  });

  /* avg_hebbian_weight */
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("avg_hebbian_weight")),
    .value = cbor_move(cbor_build_float8(metrics->avg_hebbian_weight))
  });

  /* total_rpc_calls array [PEER_RPC_TYPE_COUNT] */
  cbor_item_t* rpc_calls = cbor_new_definite_array(PEER_RPC_TYPE_COUNT);
  for (int index = 0; index < PEER_RPC_TYPE_COUNT; index++) {
    cbor_array_push(rpc_calls,
                    cbor_move(cbor_build_uint64(metrics->total_rpc_calls[index])));
  }
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("total_rpc_calls")),
    .value = cbor_move(rpc_calls)
  });

  /* rate limit aggregates */
  cbor_item_t* rl_accepted = cbor_new_definite_array(RPC_TYPE_COUNT);
  cbor_item_t* rl_rejected = cbor_new_definite_array(RPC_TYPE_COUNT);
  cbor_item_t* rl_tokens = cbor_new_definite_array(RPC_TYPE_COUNT);
  cbor_item_t* rl_rate = cbor_new_definite_array(RPC_TYPE_COUNT);
  for (int index = 0; index < RPC_TYPE_COUNT; index++) {
    cbor_array_push(rl_accepted, cbor_move(cbor_build_uint64(metrics->total_rate_limit_accepted[index])));
    cbor_array_push(rl_rejected, cbor_move(cbor_build_uint64(metrics->total_rate_limit_rejected[index])));
    cbor_array_push(rl_tokens, cbor_move(cbor_build_float8(metrics->avg_rate_limit_tokens[index])));
    cbor_array_push(rl_rate, cbor_move(cbor_build_float8(metrics->effective_rate[index])));
  }
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("rl_accepted")), .value = cbor_move(rl_accepted)});
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("rl_rejected")), .value = cbor_move(rl_rejected)});
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("rl_tokens")), .value = cbor_move(rl_tokens)});
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("rl_rate")), .value = cbor_move(rl_rate)});

  /* peers array */
  cbor_item_t* peers = cbor_new_definite_array(metrics->peer_snapshot_count);
  for (size_t peer_index = 0; peer_index < metrics->peer_snapshot_count; peer_index++) {
    const peer_metrics_snapshot_t* snap = &metrics->peer_snapshots[peer_index];
    cbor_item_t* peer_map = cbor_new_definite_map(11);

    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("node_id")),
      .value = cbor_move(_node_id_to_cbor(&snap->node_id))});
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("hebbian_weight")),
      .value = cbor_move(cbor_build_float8(snap->hebbian_weight))});
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("rtt_ewma_ms")),
      .value = cbor_move(cbor_build_float8((float)snap->rtt_ewma_ms))});
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("connected")),
      .value = cbor_move(cbor_build_bool(snap->connected))});
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("connected_at_ms")),
      .value = cbor_move(cbor_build_uint64((uint64_t)snap->connected_at_ms))});

    /* Per-peer RPC counts (first RPC_TYPE_COUNT entries) */
    cbor_item_t* peer_rpc = cbor_new_definite_array(RPC_TYPE_COUNT);
    for (int rpc_index = 0; rpc_index < RPC_TYPE_COUNT; rpc_index++) {
      cbor_array_push(peer_rpc, cbor_move(cbor_build_uint64(snap->rpc_count[rpc_index])));
    }
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("rpc_count")), .value = cbor_move(peer_rpc)});

    /* Per-peer rate limits */
    cbor_item_t* prl_tokens = cbor_new_definite_array(RPC_TYPE_COUNT);
    cbor_item_t* prl_accepted = cbor_new_definite_array(RPC_TYPE_COUNT);
    cbor_item_t* prl_rejected = cbor_new_definite_array(RPC_TYPE_COUNT);
    cbor_item_t* prl_rate = cbor_new_definite_array(RPC_TYPE_COUNT);
    for (int rl_index = 0; rl_index < RPC_TYPE_COUNT; rl_index++) {
      cbor_array_push(prl_tokens, cbor_move(cbor_build_float8(snap->rate_limit_tokens[rl_index])));
      cbor_array_push(prl_accepted, cbor_move(cbor_build_uint64(snap->rate_limit_accepted[rl_index])));
      cbor_array_push(prl_rejected, cbor_move(cbor_build_uint64(snap->rate_limit_rejected[rl_index])));
      cbor_array_push(prl_rate, cbor_move(cbor_build_float8(snap->rate_limit_effective_rate[rl_index])));
    }
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("rl_tokens")), .value = cbor_move(prl_tokens)});
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("rl_accepted")), .value = cbor_move(prl_accepted)});
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("rl_rejected")), .value = cbor_move(prl_rejected)});
    cbor_map_add(peer_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("rl_rate")), .value = cbor_move(prl_rate)});

    cbor_array_push(peers, cbor_move(peer_map));
  }
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("peers")), .value = cbor_move(peers)});

  /* rings array */
  cbor_item_t* rings = cbor_new_definite_array(metrics->ring_entry_count);
  for (size_t ring_index = 0; ring_index < metrics->ring_entry_count; ring_index++) {
    const ring_topology_entry_t* entry = &metrics->ring_entries[ring_index];
    cbor_item_t* ring_map = cbor_new_definite_map(5);

    cbor_map_add(ring_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("node_id")),
      .value = cbor_move(_node_id_to_cbor(&entry->node_id))});
    cbor_map_add(ring_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("ring_level")),
      .value = cbor_move(cbor_build_uint32(entry->ring_level))});
    cbor_map_add(ring_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("rtt_ms")),
      .value = cbor_move(cbor_build_float8((float)entry->rtt_ms))});
    cbor_map_add(ring_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("capacity")),
      .value = cbor_move(cbor_build_float8(entry->capacity))});
    cbor_map_add(ring_map, (struct cbor_pair){
      .key = cbor_move(cbor_build_string("is_active")),
      .value = cbor_move(cbor_build_bool(entry->is_active_connection))});

    cbor_array_push(rings, cbor_move(ring_map));
  }
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("rings")), .value = cbor_move(rings)});

  /* churn counters (Phase 0): appended last so existing report consumers
     that skip unknown keys stay unaffected (append-only wire change). */
  cbor_item_t* churn_map = churn_report_encode(&metrics->churn.stats);
  if (churn_map == NULL) {
    cbor_decref(&root);
    return NULL;
  }
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("churn")), .value = cbor_move(churn_map)});

  return root;
}

/* Decode the nested "churn" counter map into metrics_out (Phase 0).
   Unknown subkeys are skipped so newer reporters stay decodable; a
   subvalue that is not an unsigned integer leaves the counter at 0. */
static void _decode_churn_map(cbor_item_t* value,
                              topology_metrics_t* metrics_out) {
  if (!cbor_isa_map(value)) return;

  size_t churn_map_size = cbor_map_size(value);
  struct cbor_pair* churn_pairs = cbor_map_handle(value);
  for (size_t churn_index = 0; churn_index < churn_map_size; churn_index++) {
    if (!cbor_isa_string(churn_pairs[churn_index].key)) {
      /* Non-string key on untrusted wire data — skip before handle/length. */
      continue;
    }
    const char* churn_key =
      (const char*)cbor_string_handle(churn_pairs[churn_index].key);
    size_t churn_key_len = cbor_string_length(churn_pairs[churn_index].key);
    cbor_item_t* churn_value = churn_pairs[churn_index].value;
    uint64_t decoded = cbor_isa_uint(churn_value)
                         ? cbor_get_int(churn_value)
                         : 0;

    if (churn_key_len == 14 && strncmp(churn_key, "find_requested", 14) == 0) {
      metrics_out->churn.stats.find_requested = decoded;
    } else if (churn_key_len == 19 &&
               strncmp(churn_key, "find_hops_forwarded", 19) == 0) {
      metrics_out->churn.stats.find_hops_forwarded = decoded;
    } else if (churn_key_len == 24 &&
               strncmp(churn_key, "duplicate_query_arrivals", 24) == 0) {
      metrics_out->churn.stats.duplicate_query_arrivals = decoded;
    } else if (churn_key_len == 18 &&
               strncmp(churn_key, "not_found_notifies", 18) == 0) {
      metrics_out->churn.stats.not_found_notifies = decoded;
    } else if (churn_key_len == 12 &&
               strncmp(churn_key, "ttl_expiries", 12) == 0) {
      metrics_out->churn.stats.ttl_expiries = decoded;
    } else if (churn_key_len == 18 &&
               strncmp(churn_key, "block_reply_events", 18) == 0) {
      metrics_out->churn.stats.block_reply_events = decoded;
    } else if (churn_key_len == 17 &&
               strncmp(churn_key, "block_reply_bytes", 17) == 0) {
      metrics_out->churn.stats.block_reply_bytes = decoded;
    } else if (churn_key_len == 14 &&
               strncmp(churn_key, "store_requests", 14) == 0) {
      metrics_out->churn.stats.store_requests = decoded;
    } else if (churn_key_len == 10 &&
               strncmp(churn_key, "store_acks", 10) == 0) {
      metrics_out->churn.stats.store_acks = decoded;
    } else if (churn_key_len == 17 &&
               strncmp(churn_key, "store_ops_started", 17) == 0) {
      metrics_out->churn.stats.store_ops_started = decoded;
    } else if (churn_key_len == 19 &&
               strncmp(churn_key, "store_ops_zero_acks", 19) == 0) {
      metrics_out->churn.stats.store_ops_zero_acks = decoded;
    } else if (churn_key_len == 17 &&
               strncmp(churn_key, "route_sel_connmgr", 17) == 0) {
      metrics_out->churn.stats.route_sel_connmgr = decoded;
    } else if (churn_key_len == 14 &&
               strncmp(churn_key, "route_sel_eabf", 14) == 0) {
      metrics_out->churn.stats.route_sel_eabf = decoded;
    } else if (churn_key_len == 14 &&
               strncmp(churn_key, "route_sel_ring", 14) == 0) {
      metrics_out->churn.stats.route_sel_ring = decoded;
    } else if (churn_key_len == 15 &&
               strncmp(churn_key, "route_sel_flood", 15) == 0) {
      metrics_out->churn.stats.route_sel_flood = decoded;
    } else if (churn_key_len == 15 &&
               strncmp(churn_key, "route_rej_dedup", 15) == 0) {
      metrics_out->churn.stats.route_rej_dedup = decoded;
    } else if (churn_key_len == 16 &&
               strncmp(churn_key, "route_rej_weight", 16) == 0) {
      metrics_out->churn.stats.route_rej_weight = decoded;
    } else if (churn_key_len == 15 &&
               strncmp(churn_key, "route_rej_relay", 15) == 0) {
      metrics_out->churn.stats.route_rej_relay = decoded;
    } else if (churn_key_len == 18 &&
               strncmp(churn_key, "route_rej_liveness", 18) == 0) {
      metrics_out->churn.stats.route_rej_liveness = decoded;
    } else if (churn_key_len == 15 &&
               strncmp(churn_key, "route_rej_other", 15) == 0) {
      metrics_out->churn.stats.route_rej_other = decoded;
    } else if (churn_key_len == 26 &&
               strncmp(churn_key, "ring_admissions_unmeasured", 26) == 0) {
      metrics_out->churn.stats.ring_admissions_unmeasured = decoded;
    } else if (churn_key_len == 24 &&
               strncmp(churn_key, "ring_insert_dropped_full", 24) == 0) {
      metrics_out->churn.stats.ring_insert_dropped_full = decoded;
    } else if (churn_key_len == 27 &&
               strncmp(churn_key, "closest_cache_short_circuit", 27) == 0) {
      metrics_out->churn.stats.closest_cache_short_circuit = decoded;
    } else if (churn_key_len == 24 &&
               strncmp(churn_key, "found_dup_relays_dropped", 24) == 0) {
      metrics_out->churn.stats.found_dup_relays_dropped = decoded;
    } else if (churn_key_len == 17 &&
               strncmp(churn_key, "find_cancels_sent", 17) == 0) {
      metrics_out->churn.stats.find_cancels_sent = decoded;
    } else if (churn_key_len == 20 &&
               strncmp(churn_key, "find_cancels_relayed", 20) == 0) {
      metrics_out->churn.stats.find_cancels_relayed = decoded;
    } else if (churn_key_len == 11 &&
               strncmp(churn_key, "ring_rebins", 11) == 0) {
      metrics_out->churn.stats.ring_rebins = decoded;
    } else if (churn_key_len == 10 &&
               strncmp(churn_key, "seeks_sent", 10) == 0) {
      metrics_out->churn.stats.seeks_sent = decoded;
    } else if (churn_key_len == 14 &&
               strncmp(churn_key, "seek_offers_rx", 14) == 0) {
      metrics_out->churn.stats.seek_offers_rx = decoded;
    } else if (churn_key_len == 10 &&
               strncmp(churn_key, "rank_sends", 10) == 0) {
      metrics_out->churn.stats.rank_sends = decoded;
    } else if (churn_key_len == 13 &&
               strncmp(churn_key, "ping_block_rx", 13) == 0) {
      metrics_out->churn.stats.ping_block_rx = decoded;
    } else if (churn_key_len == 16 &&
               strncmp(churn_key, "closest_nodes_rx", 16) == 0) {
      metrics_out->churn.stats.closest_nodes_rx = decoded;
    } else if (churn_key_len == 11 &&
               strncmp(churn_key, "bg_rx_bytes", 11) == 0) {
      metrics_out->churn.stats.bg_rx_bytes = decoded;
    } else if (churn_key_len == 11 &&
               strncmp(churn_key, "bg_tx_bytes", 11) == 0) {
      metrics_out->churn.stats.bg_tx_bytes = decoded;
    } else if (churn_key_len == 13 &&
               strncmp(churn_key, "dup_lru_count", 13) == 0) {
      metrics_out->churn.stats.dup_lru_count = (size_t)decoded;
    }
  }
}

int topology_report_decode(cbor_item_t* item,
                           node_id_t* reporter_id_out,
                           uint64_t* timestamp_ms_out,
                           topology_metrics_t* metrics_out) {
  if (!cbor_isa_map(item)) return -1;
  memset(metrics_out, 0, sizeof(*metrics_out));

  size_t map_size = cbor_map_size(item);
  struct cbor_pair* pairs = cbor_map_handle(item);

  for (size_t index = 0; index < map_size; index++) {
    const char* key = (const char*)cbor_string_handle(pairs[index].key);
    size_t key_len = cbor_string_length(pairs[index].key);

    if (key_len == 7 && strncmp(key, "node_id", 7) == 0) {
      _cbor_to_node_id(pairs[index].value, reporter_id_out);
    } else if (key_len == 12 && strncmp(key, "timestamp_ms", 12) == 0) {
      *timestamp_ms_out = cbor_isa_uint(pairs[index].value)
                            ? cbor_get_int(pairs[index].value) : 0;
    } else if (key_len == 17 && strncmp(key, "total_connections", 17) == 0) {
      metrics_out->total_connections = cbor_isa_uint(pairs[index].value)
                                         ? (size_t)cbor_get_int(pairs[index].value)
                                         : 0;
    } else if (key_len == 18 && strncmp(key, "avg_hebbian_weight", 18) == 0) {
      metrics_out->avg_hebbian_weight = (float)cbor_float_get_float8(pairs[index].value);
    } else if (key_len == 5 && strncmp(key, "peers", 5) == 0) {
      cbor_item_t* peers = pairs[index].value;
      if (cbor_isa_array(peers)) {
        size_t peer_count = cbor_array_size(peers);
        metrics_out->peer_snapshots = get_clear_memory(
          peer_count * sizeof(peer_metrics_snapshot_t));
        if (metrics_out->peer_snapshots != NULL) {
          metrics_out->peer_snapshot_count = peer_count;
          metrics_out->peer_snapshot_capacity = peer_count;
          for (size_t peer_index = 0; peer_index < peer_count; peer_index++) {
            cbor_item_t* peer_item = cbor_array_get(peers, peer_index);
            if (!cbor_isa_map(peer_item)) {
              cbor_decref(&peer_item);
              continue;
            }
            peer_metrics_snapshot_t* snap = &metrics_out->peer_snapshots[peer_index];
            size_t pmap_size = cbor_map_size(peer_item);
            struct cbor_pair* ppairs = cbor_map_handle(peer_item);
            for (size_t pidx = 0; pidx < pmap_size; pidx++) {
              const char* pkey = (const char*)cbor_string_handle(ppairs[pidx].key);
              size_t pklen = cbor_string_length(ppairs[pidx].key);
              if (pklen == 7 && strncmp(pkey, "node_id", 7) == 0) {
                _cbor_to_node_id(ppairs[pidx].value, &snap->node_id);
              } else if (pklen == 14 && strncmp(pkey, "hebbian_weight", 14) == 0) {
                snap->hebbian_weight = (float)cbor_float_get_float8(ppairs[pidx].value);
              } else if (pklen == 11 && strncmp(pkey, "rtt_ewma_ms", 11) == 0) {
                snap->rtt_ewma_ms = cbor_float_get_float8(ppairs[pidx].value);
              } else if (pklen == 9 && strncmp(pkey, "connected", 9) == 0) {
                snap->connected = cbor_get_bool(ppairs[pidx].value);
              } else if (pklen == 15 && strncmp(pkey, "connected_at_ms", 15) == 0) {
                snap->connected_at_ms = cbor_isa_uint(ppairs[pidx].value)
                                          ? (int64_t)cbor_get_int(ppairs[pidx].value)
                                          : 0;
              }
            }
            /* cbor_array_get returned its own reference. */
            cbor_decref(&peer_item);
          }
        }
      }
    } else if (key_len == 5 && strncmp(key, "churn", 5) == 0) {
      _decode_churn_map(pairs[index].value, metrics_out);
    }
  }
  return 0;
}

/* Parse a port digit run between text and text_end (1..65535).
 * Returns 0 on success, -1 on malformed or out-of-range ports. */
static int _parse_port(const char* text, const char* text_end, uint16_t* port) {
  if (text >= text_end) return -1;
  long value = 0;
  for (const char* digit = text; digit != text_end; digit++) {
    if (*digit < '0' || *digit > '9') return -1;
    value = value * 10 + (*digit - '0');
    if (value > 65535) return -1;
  }
  if (value < 1) return -1;
  *port = (uint16_t)value;
  return 0;
}

/* Parse a URL like "http://host:port/path" or "http://[ipv6-literal]:port/path"
 * into host (brackets stripped), port, path components.
 * Returns 0 on success, -1 on parse failure. */
static int _parse_url(const char* url, char* host, size_t host_size,
                       uint16_t* port, char* path, size_t path_size) {
  if (url == NULL) return -1;
  const char* start = url;
  if (strncmp(start, "http://", 7) == 0) {
    start += 7;
    *port = 80;
  } else {
    return -1; /* only http supported */
  }
  const char* slash = strchr(start, '/');
  const char* host_start = start;
  size_t host_len;
  const char* port_start = NULL;

  /* Bracketed IPv6 literal: the host text sits between '[' and ']' and must
   * be taken whole, or the first ':' inside the literal would be misread as
   * a port separator. */
  if (*start == '[') {
    const char* closing = strchr(start, ']');
    if (closing == NULL) return -1; /* unclosed '[' */
    /* The end-of-authority '/' must come after the closing ']'; a '/' inside
     * the literal (e.g. "http://[::1/]/") means the '[' was never closed. */
    if (slash != NULL && slash < closing) return -1;
    host_start = start + 1;
    host_len = (size_t)(closing - host_start);
    if (host_len == 0) return -1;
    const char* authority_end = closing + 1;
    if (*authority_end == ':') {
      port_start = authority_end + 1;
    } else if (*authority_end != '\0' && *authority_end != '/') {
      return -1;
    }
  } else if (slash != NULL) {
    const char* colon = strchr(start, ':');
    if (colon != NULL && colon < slash) {
      host_len = (size_t)(colon - start);
      port_start = colon + 1;
    } else {
      host_len = (size_t)(slash - start);
    }
  } else {
    const char* colon = strchr(start, ':');
    if (colon != NULL) {
      host_len = (size_t)(colon - start);
      port_start = colon + 1;
    } else {
      host_len = strlen(start);
    }
  }

  if (port_start != NULL) {
    const char* port_end = port_start + strlen(port_start);
    if (slash != NULL && slash > port_start) port_end = slash;
    if (_parse_port(port_start, port_end, port) != 0) return -1;
  }

  if (host_len >= host_size) return -1;
  memcpy(host, host_start, host_len);
  host[host_len] = '\0';
  if (slash != NULL) {
    strncpy(path, slash, path_size - 1);
    path[path_size - 1] = '\0';
  } else {
    strncpy(path, "/", path_size - 1);
    path[path_size - 1] = '\0';
  }
  return 0;
}

int topology_report_post(const char* url, cbor_item_t* report) {
  if (url == NULL || report == NULL) return -1;

  char host[256], path[512];
  uint16_t port = 80;
  if (_parse_url(url, host, sizeof(host), &port, path, sizeof(path)) != 0) {
    log_error("topology_report_post: failed to parse URL %s", url);
    return -1;
  }

  /* Serialize CBOR to buffer */
  size_t cbor_size = cbor_serialized_size(report);
  if (cbor_size == 0) {
    log_error("topology_report_post: CBOR serialized size is 0");
    return -1;
  }
  unsigned char* cbor_buf = malloc(cbor_size);
  if (cbor_buf == NULL) {
    log_error("topology_report_post: malloc failed for %zu bytes", cbor_size);
    return -1;
  }
  cbor_serialize(report, cbor_buf, cbor_size);

  /* Resolve hostname */
  struct addrinfo hints;
  struct addrinfo* resolution = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_flags = AI_ADDRCONFIG;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, NULL, &hints, &resolution) != 0 || resolution == NULL) {
    log_error("topology_report_post: getaddrinfo failed for %s", host);
    free(cbor_buf);
    return -1;
  }

  int sock = socket(resolution->ai_family, SOCK_STREAM, 0);
  if (sock < 0) {
    log_error("topology_report_post: socket creation failed");
    freeaddrinfo(resolution);
    free(cbor_buf);
    return -1;
  }

  if (resolution->ai_family == AF_INET6) {
    ((struct sockaddr_in6*)resolution->ai_addr)->sin6_port = htons(port);
  } else {
    ((struct sockaddr_in*)resolution->ai_addr)->sin_port = htons(port);
  }

  if (connect(sock, resolution->ai_addr, (socklen_t)resolution->ai_addrlen) < 0) {
    log_error("topology_report_post: connect to %s:%u failed", host, (unsigned)port);
    CLOSE_SOCKET(sock);
    freeaddrinfo(resolution);
    free(cbor_buf);
    return -1;
  }
  freeaddrinfo(resolution);

  /* Build HTTP/1.1 POST request */
  char host_header[300];
  if (endpoint_host_header(host, port, host_header, sizeof(host_header)) != 0) {
    log_error("topology_report_post: failed to build Host header for %s", host);
    return -1;
  }
  char request[2048];
  int req_len = snprintf(request, sizeof(request),
    "POST %s HTTP/1.1\r\n"
    "Host: %s\r\n"
    "Content-Type: application/cbor\r\n"
    "Content-Length: %zu\r\n"
    "Connection: close\r\n"
    "\r\n",
    path, host_header, cbor_size);

  if (send(sock, request, (size_t)req_len, 0) != req_len) {
    log_error("topology_report_post: send headers failed");
    CLOSE_SOCKET(sock);
    free(cbor_buf);
    return -1;
  }

  /* Send body */
  size_t sent = 0;
  while (sent < cbor_size) {
    ssize_t n = send(sock, (const char*)cbor_buf + sent, cbor_size - sent, 0);
    if (n <= 0) {
      log_error("topology_report_post: send body failed at %zu/%zu", sent, cbor_size);
      CLOSE_SOCKET(sock);
      free(cbor_buf);
      return -1;
    }
    sent += (size_t)n;
  }

  /* Read response status line */
  char response_buf[256];
  ssize_t received = recv(sock, response_buf, sizeof(response_buf) - 1, 0);
  CLOSE_SOCKET(sock);
  free(cbor_buf);

  if (received <= 0) {
    log_error("topology_report_post: no response from %s:%u", host, port);
    return -1;
  }
  response_buf[received] = '\0';

  /* Check for HTTP 200 */
  if (strncmp(response_buf, "HTTP/1.1 200", 11) == 0 ||
      strncmp(response_buf, "HTTP/1.0 200", 11) == 0) {
    log_info("topology_report_post: report accepted by %s:%u", host, port);
    return 0;
  }

  log_error("topology_report_post: unexpected response from %s:%u: %s",
            host, port, response_buf);
  return -1;
}
