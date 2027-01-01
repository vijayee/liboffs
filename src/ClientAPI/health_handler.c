//
// Created by victor on 5/26/25.
//

#include "health_handler.h"
#include "../Network/network.h"
#include "../Platform/platform_time.h"
#include <cJSON.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#if defined(__linux__)
#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#elif defined(__APPLE__)
#include <sys/resource.h>
#endif

/* Rate limit type names (RPC_TYPE_COUNT = 5) */
static const char* rate_limit_names[] = {
  "find_block",
  "store_block",
  "seeking_blocks",
  "ping_capacity",
  "ping"
};

/* RPC type names (PEER_RPC_TYPE_COUNT = 20, entry[i] maps to wire type i+1) */
static const char* rpc_names[] = {
  "ping",                    /* WIRE_PING=1 */
  "ping_response",           /* WIRE_PING_RESPONSE=2 */
  "ping_capacity",           /* WIRE_PING_CAPACITY=3 */
  "ping_capacity_response",  /* WIRE_PING_CAPACITY_RESPONSE=4 */
  "ping_block",              /* WIRE_PING_BLOCK=5 */
  "ping_block_response",     /* WIRE_PING_BLOCK_RESPONSE=6 */
  "find_block",              /* WIRE_FIND_BLOCK=7 */
  "find_block_response",     /* WIRE_FIND_BLOCK_RESPONSE=8 */
  "find_node",               /* WIRE_FIND_NODE=9 */
  "find_node_response",      /* WIRE_FIND_NODE_RESPONSE=10 */
  "store_block",             /* WIRE_STORE_BLOCK=11 */
  "store_block_response",    /* WIRE_STORE_BLOCK_RESPONSE=12 */
  "seeking_blocks",          /* WIRE_SEEKING_BLOCKS=13 */
  "seeking_blocks_response", /* WIRE_SEEKING_BLOCKS_RESPONSE=14 */
  "rank_block",              /* WIRE_RANK_BLOCK=15 */
  "recall_block",            /* WIRE_RECALL_BLOCK=16 */
  "recall_accept",           /* WIRE_RECALL_ACCEPT=17 */
  "recall_decline",          /* WIRE_RECALL_DECLINE=18 */
  "rate_limited",            /* WIRE_RATE_LIMITED=19 */
  "salutation"               /* WIRE_SALUTATION=20 */
};


/* --- self-monitoring counters (VM RSS / open descriptors) --- */

#if defined(__linux__)
static size_t health_proc_rss_bytes(void) {
  FILE* file = fopen("/proc/self/status", "r");
  if (file == NULL) return 0;
  char line[128];
  size_t rss_kb = 0;
  while (fgets(line, sizeof(line), file) != NULL) {
    if (strncmp(line, "VmRSS:", 6) == 0) {
      rss_kb = (size_t)strtoul(line + 6, NULL, 10);
      break;
    }
  }
  fclose(file);
  return rss_kb * 1024;
}

static size_t health_proc_open_handle_count(void) {
  DIR* dir = opendir("/proc/self/fd");
  if (dir == NULL) return 0;
  size_t count = 0;
  struct dirent* entry = NULL;
  while ((entry = readdir(dir)) != NULL) {
    if (entry->d_name[0] != '.') count++;
  }
  closedir(dir);
  return count;
}
#elif defined(__APPLE__)
static size_t health_proc_rss_bytes(void) {
  struct rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return (size_t)usage.ru_maxrss * 1024;  /* ru_maxrss is in KB on macOS */
}
static size_t health_proc_open_handle_count(void) { return 0; }
#else
static size_t health_proc_rss_bytes(void) { return 0; }
static size_t health_proc_open_handle_count(void) { return 0; }
#endif

health_data_t health_data_collect(const health_context_t* ctx) {
  health_data_t data;
  memset(&data, 0, sizeof(data));

  /* Compute uptime from start_time_ms if available */
  if (ctx != NULL && ctx->start_time_ms != NULL) {
    uint64_t now_ns = platform_monotonic_ns();
    uint64_t now_ms = now_ns / 1000000;
    uint64_t elapsed = now_ms - *ctx->start_time_ms;
    data.uptime_seconds = elapsed / 1000;
  }

  /* Determine status based on flags */
  if (ctx != NULL && ctx->draining != NULL && *ctx->draining) {
    data.status = "draining";
  } else if (ctx != NULL && ctx->running != NULL) {
    data.status = *ctx->running ? "running" : "stopped";
  } else {
    data.status = "unknown";
  }

  /* Copy node_id string if available */
  if (ctx != NULL && ctx->node_id != NULL) {
    strncpy(data.node_id_str, ctx->node_id->str, sizeof(data.node_id_str) - 1);
    data.node_id_str[sizeof(data.node_id_str) - 1] = '\0';
  }

  /* Topology metrics are pushed/stored by the network actor (peer/ring
     update paths run there; topology_metrics_t has no locks of its own):
     snapshot once through a bounded round-trip instead of reading the
     struct off-thread. On round-trip failure the fields stay zeroed. */
  if (ctx != NULL && ctx->topology_metrics != NULL &&
      ctx->topology_metrics->network != NULL) {
    network_metrics_snapshot_t snap;
    if (network_metrics_snapshot_request(ctx->topology_metrics->network,
                                         NETWORK_API_TIMEOUT_MS, &snap) == 0) {
      data.peer_count = snap.peer_count;
      data.total_connections = snap.total_connections;
      data.avg_hebbian_weight = snap.avg_hebbian_weight;
      memcpy(data.rate_limit_accepted, snap.total_rate_limit_accepted,
             sizeof(data.rate_limit_accepted));
      memcpy(data.rate_limit_rejected, snap.total_rate_limit_rejected,
             sizeof(data.rate_limit_rejected));
      memcpy(data.avg_rate_limit_tokens, snap.avg_rate_limit_tokens,
             sizeof(data.avg_rate_limit_tokens));
      memcpy(data.effective_rate, snap.effective_rate,
             sizeof(data.effective_rate));
      memcpy(data.total_rpc_calls, snap.total_rpc_calls,
             sizeof(data.total_rpc_calls));
      data.has_churn = 1;
      data.churn = snap.churn;
      data.churn_ring_count = snap.churn_ring_count;
      if (data.churn_ring_count > 0) {
        memcpy(data.churn_ring, snap.churn_ring,
               data.churn_ring_count * sizeof(data.churn_ring[0]));
      }
      data.store_ring_count = snap.store_ring_count;
      if (data.store_ring_count > 0) {
        memcpy(data.store_ring, snap.store_ring,
               data.store_ring_count * sizeof(data.store_ring[0]));
      }
    }
  }

  /* Copy block cache stats if available */
  if (ctx != NULL && ctx->block_cache != NULL) {
    block_cache_t* cache = ctx->block_cache;
    data.block_cache_current_bytes = ATOMIC_LOAD(&cache->current_bytes);
    data.block_cache_max_bytes = ATOMIC_LOAD(&cache->max_capacity_bytes);
    data.block_cache_block_count = block_cache_count(cache);
  }

  data.proc_rss_bytes = health_proc_rss_bytes();
  data.proc_open_handles = health_proc_open_handle_count();
  return data;
}

/* hex-prefix render: 2*byte_count lowcase hex chars + NUL into out
   (out must be sized 2*byte_count + 1). */
static void _health_hex_prefix(const uint8_t* bytes, int byte_count, char* out) {
  static const char hex_digits[] = "0123456789abcdef";
  for (int byte_index = 0; byte_index < byte_count; byte_index++) {
    out[2 * byte_index] = hex_digits[bytes[byte_index] >> 4];
    out[2 * byte_index + 1] = hex_digits[bytes[byte_index] & 0x0F];
  }
  out[2 * byte_count] = '\0';
}

/* Phase 0 churn reason labels (index clamps out-of-range values to OPEN). */
static const char* churn_reason_names[] = {
  "OPEN",
  "FOUND",
  "NOT_FOUND",
  "TTL",
  "DEADLINE",
  "CANCELLED"
};

/* Phase 0 store-lifecycle reason labels (index clamps out-of-range
   values to OPEN). */
static const char* churn_store_reason_names[] = {
  "OPEN",
  "COMPLETED",
  "TIMEOUT",
  "NO_HOPS",
  "ABORTED"
};

cJSON* health_data_to_json_ex(const health_data_t* data,
                              uint8_t include_churn_ring) {
  cJSON* root = cJSON_CreateObject();

  cJSON_AddStringToObject(root, "status", data->status);
  cJSON_AddNumberToObject(root, "uptime_seconds", (double)data->uptime_seconds);

  if (data->node_id_str[0] != '\0') {
    cJSON_AddStringToObject(root, "node_id", data->node_id_str);
  }

  cJSON_AddNumberToObject(root, "peer_count", (double)data->peer_count);
  cJSON_AddNumberToObject(root, "total_connections", (double)data->total_connections);
  cJSON_AddNumberToObject(root, "rss_bytes", (double)data->proc_rss_bytes);
  cJSON_AddNumberToObject(root, "open_handles", (double)data->proc_open_handles);
  cJSON_AddNumberToObject(root, "avg_hebbian_weight", (double)data->avg_hebbian_weight);

  /* Block cache stats */
  cJSON* block_cache = cJSON_CreateObject();
  cJSON_AddNumberToObject(block_cache, "current_bytes", (double)data->block_cache_current_bytes);
  cJSON_AddNumberToObject(block_cache, "max_bytes", (double)data->block_cache_max_bytes);
  cJSON_AddNumberToObject(block_cache, "block_count", (double)data->block_cache_block_count);
  cJSON_AddItemToObject(root, "block_cache", block_cache);

  /* Rate limit stats */
  cJSON* rate_limits = cJSON_CreateArray();
  for (size_t i = 0; i < RPC_TYPE_COUNT; i++) {
    cJSON* entry = cJSON_CreateObject();
    cJSON_AddStringToObject(entry, "type", rate_limit_names[i]);
    cJSON_AddNumberToObject(entry, "accepted", (double)data->rate_limit_accepted[i]);
    cJSON_AddNumberToObject(entry, "rejected", (double)data->rate_limit_rejected[i]);
    cJSON_AddNumberToObject(entry, "avg_tokens", (double)data->avg_rate_limit_tokens[i]);
    cJSON_AddNumberToObject(entry, "effective_rate", (double)data->effective_rate[i]);
    cJSON_AddItemToArray(rate_limits, entry);
  }
  cJSON_AddItemToObject(root, "rate_limits", rate_limits);

  /* RPC call stats (non-zero entries only) */
  cJSON* rpc_calls = cJSON_CreateArray();
  for (size_t i = 0; i < PEER_RPC_TYPE_COUNT; i++) {
    if (data->total_rpc_calls[i] > 0) {
      cJSON* entry = cJSON_CreateObject();
      cJSON_AddStringToObject(entry, "name", rpc_names[i]);
      cJSON_AddNumberToObject(entry, "count", (double)data->total_rpc_calls[i]);
      cJSON_AddItemToArray(rpc_calls, entry);
    }
  }
  cJSON_AddItemToObject(root, "rpc_calls", rpc_calls);

  /* Phase 0 churn counters (always, when the round-trip delivered them) */
  if (data->has_churn) {
    const churn_metrics_stats_t* churn = &data->churn;
    cJSON* churn_json = cJSON_CreateObject();
    cJSON_AddNumberToObject(churn_json, "find_requested",
                            (double)churn->find_requested);
    cJSON_AddNumberToObject(churn_json, "find_hops_forwarded",
                            (double)churn->find_hops_forwarded);
    cJSON_AddNumberToObject(churn_json, "duplicate_query_arrivals",
                            (double)churn->duplicate_query_arrivals);
    cJSON_AddNumberToObject(churn_json, "not_found_notifies",
                            (double)churn->not_found_notifies);
    cJSON_AddNumberToObject(churn_json, "ttl_expiries",
                            (double)churn->ttl_expiries);
    cJSON_AddNumberToObject(churn_json, "block_reply_events",
                            (double)churn->block_reply_events);
    cJSON_AddNumberToObject(churn_json, "block_reply_bytes",
                            (double)churn->block_reply_bytes);
    cJSON_AddNumberToObject(churn_json, "store_requests",
                            (double)churn->store_requests);
    cJSON_AddNumberToObject(churn_json, "store_acks", (double)churn->store_acks);
    cJSON_AddNumberToObject(churn_json, "store_ops_started",
                            (double)churn->store_ops_started);
    cJSON_AddNumberToObject(churn_json, "store_ops_zero_acks",
                            (double)churn->store_ops_zero_acks);
    /* Phase 0 churn slice 3: route-choice + ring-lifecycle counters. */
    cJSON_AddNumberToObject(churn_json, "route_sel_connmgr",
                            (double)churn->route_sel_connmgr);
    cJSON_AddNumberToObject(churn_json, "route_sel_eabf",
                            (double)churn->route_sel_eabf);
    cJSON_AddNumberToObject(churn_json, "route_sel_ring",
                            (double)churn->route_sel_ring);
    cJSON_AddNumberToObject(churn_json, "route_sel_flood",
                            (double)churn->route_sel_flood);
    cJSON_AddNumberToObject(churn_json, "route_rej_dedup",
                            (double)churn->route_rej_dedup);
    cJSON_AddNumberToObject(churn_json, "route_rej_weight",
                            (double)churn->route_rej_weight);
    cJSON_AddNumberToObject(churn_json, "route_rej_relay",
                            (double)churn->route_rej_relay);
    cJSON_AddNumberToObject(churn_json, "route_rej_liveness",
                            (double)churn->route_rej_liveness);
    cJSON_AddNumberToObject(churn_json, "route_rej_other",
                            (double)churn->route_rej_other);
    cJSON_AddNumberToObject(churn_json, "ring_admissions_unmeasured",
                            (double)churn->ring_admissions_unmeasured);
    cJSON_AddNumberToObject(churn_json, "ring_insert_dropped_full",
                            (double)churn->ring_insert_dropped_full);
    /* Phase 3 §3.3: measurement re-bins that moved a node between rings. */
    cJSON_AddNumberToObject(churn_json, "ring_rebins",
                            (double)churn->ring_rebins);
    cJSON_AddNumberToObject(churn_json, "closest_cache_short_circuit",
                            (double)churn->closest_cache_short_circuit);
    cJSON_AddNumberToObject(churn_json, "found_dup_relays_dropped",
                            (double)churn->found_dup_relays_dropped);
    cJSON_AddNumberToObject(churn_json, "find_cancels_sent",
                            (double)churn->find_cancels_sent);
    cJSON_AddNumberToObject(churn_json, "find_cancels_relayed",
                            (double)churn->find_cancels_relayed);
    cJSON_AddNumberToObject(churn_json, "seeks_sent", (double)churn->seeks_sent);
    cJSON_AddNumberToObject(churn_json, "seek_offers_rx",
                            (double)churn->seek_offers_rx);
    cJSON_AddNumberToObject(churn_json, "rank_sends", (double)churn->rank_sends);
    cJSON_AddNumberToObject(churn_json, "ping_block_rx",
                            (double)churn->ping_block_rx);
    cJSON_AddNumberToObject(churn_json, "closest_nodes_rx",
                            (double)churn->closest_nodes_rx);
    cJSON_AddNumberToObject(churn_json, "bg_rx_bytes", (double)churn->bg_rx_bytes);
    cJSON_AddNumberToObject(churn_json, "bg_tx_bytes", (double)churn->bg_tx_bytes);
    cJSON_AddNumberToObject(churn_json, "dup_lru_count",
                            (double)churn->dup_lru_count);
    cJSON_AddItemToObject(root, "churn", churn_json);

    if (include_churn_ring) {
      cJSON* lookups = cJSON_CreateArray();
      for (size_t record_index = 0; record_index < data->churn_ring_count;
           record_index++) {
        const churn_lookup_record_t* record = &data->churn_ring[record_index];
        cJSON* entry = cJSON_CreateObject();
        char origin_hex[2 * 8 + 1];
        char hash_hex[2 * 4 + 1];
        _health_hex_prefix(record->origin_id.hash, 8, origin_hex);
        /* Spec: 8-hex block-hash prefix (4 bytes) — keeps dump lines short;
           the record still stores 8 bytes. */
        _health_hex_prefix(record->hash_prefix, 4, hash_hex);
        cJSON_AddStringToObject(entry, "origin", origin_hex);
        cJSON_AddStringToObject(entry, "hash", hash_hex);
        cJSON_AddNumberToObject(entry, "start_time_ms",
                                (double)record->start_time_ms);
        cJSON_AddNumberToObject(entry, "hops_forwarded",
                                (double)record->hops_forwarded);
        cJSON_AddNumberToObject(entry, "dup_arrivals",
                                (double)record->dup_arrivals);
        cJSON_AddNumberToObject(entry, "reply_bytes",
                                (double)record->reply_bytes);
        size_t reason_index = record->reason <= CHURN_LOOKUP_CANCELLED
                                  ? (size_t)record->reason : 0;
        cJSON_AddStringToObject(entry, "reason",
                                churn_reason_names[reason_index]);
        cJSON_AddItemToArray(lookups, entry);
      }
      cJSON_AddItemToObject(churn_json, "lookups", lookups);
    }

    if (include_churn_ring) {
      cJSON* stores = cJSON_CreateArray();
      for (size_t record_index = 0; record_index < data->store_ring_count;
           record_index++) {
        const churn_store_record_t* record = &data->store_ring[record_index];
        cJSON* entry = cJSON_CreateObject();
        /* message_id as hex in %llX nibble order — the same form the
           CTRL_CHURN dump prints — zero-padded to 8 chars; ids above
           2^32-1 render wider instead of truncating. */
        char message_id_hex[17];
        snprintf(message_id_hex, sizeof(message_id_hex), "%08llX",
                 (unsigned long long)record->message_id);
        char hash_hex[2 * 4 + 1];
        /* Spec: 8-hex block-hash prefix (4 bytes), same as the lookup
           records. */
        _health_hex_prefix(record->hash_prefix, 4, hash_hex);
        cJSON_AddStringToObject(entry, "message_id", message_id_hex);
        cJSON_AddStringToObject(entry, "hash", hash_hex);
        cJSON_AddNumberToObject(entry, "start_time_ms",
                                (double)record->start_time_ms);
        cJSON_AddNumberToObject(entry, "finalize_time_ms",
                                (double)record->finalize_time_ms);
        cJSON_AddNumberToObject(entry, "replicas_needed",
                                (double)record->replicas_needed);
        cJSON_AddNumberToObject(entry, "hops_sent", (double)record->hops_sent);
        cJSON_AddNumberToObject(entry, "accepted_count",
                                (double)record->accepted_count);
        cJSON_AddNumberToObject(entry, "decline_count",
                                (double)record->decline_count);
        cJSON_AddNumberToObject(entry, "replicas_remaining",
                                (double)record->replicas_remaining);
        size_t reason_index = record->reason <= CHURN_STORE_ABORTED_NO_DATA
                                  ? (size_t)record->reason : 0;
        cJSON_AddStringToObject(entry, "reason",
                                churn_store_reason_names[reason_index]);
        cJSON_AddItemToArray(stores, entry);
      }
      cJSON_AddItemToObject(churn_json, "store_ops", stores);
    }
  }

  return root;
}

cJSON* health_data_to_json(const health_data_t* data) {
  return health_data_to_json_ex(data, 0);
}
