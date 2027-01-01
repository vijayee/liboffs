//
// Created by victor on 5/14/25.
//

#include "store_block.h"
#include "eabf.h"
#include "ring_set.h"
#include "net_node.h"
#include "find_block.h"
#include "connection_manager.h"
#include "peer_connection.h"
#include "../Util/log.h"
#include "../Platform/platform_random.h"
#include <string.h>
#include <stdlib.h>
#include <limits.h>

// --- SHOULD-ACCEPT logic ---
// Accept with probability = 1.0 - capacity/0.80 when capacity < 0.80
// Reject if already stored, no room, or in exhale phase (capacity >= 0.80)

// FIB (Fibonacci block-popularity) accept-probability boost. A block's FIB
// counter is how often the network has seen it; higher-FIB blocks are more
// popular and get a higher accept probability so the network preferentially
// retains hot blocks. The boost is linear per FIB level up to FIB_BOOST_CAP, so
// a maximally popular block (fib >= FIB_BOOST_CAP) gets at most +50% accept
// probability (0.05 * 10) added before the [0, 1] clamp below.
#define FIB_BOOST_PER_LEVEL 0.05f
#define FIB_BOOST_CAP 10u

bool store_block_should_accept(float local_capacity, node_phase_e local_phase,
                                const uint8_t* block_hash, uint32_t block_size,
                                uint32_t block_fib) {
  // In exhale phase (capacity >= 0.80), decline
  if (local_phase == NODE_PHASE_EXHALE) return false;

  // At or above threshold, decline
  if (local_capacity >= STORE_BLOCK_EXHALE_CAPACITY_THRESHOLD) return false;

  // Accept probability = 1.0 - capacity/0.80
  // At capacity=0: probability=1.0 (always accept)
  // At capacity=0.40: probability=0.5
  // At capacity=0.80: probability=0.0 (never accept)
  float accept_probability = 1.0f - (local_capacity / STORE_BLOCK_EXHALE_CAPACITY_THRESHOLD);

  // Larger blocks are slightly less likely to be accepted to preserve space
  // Scale down by factor of 1.0 / (1.0 + block_size / 1MB)
  if (block_size > 0) {
    float size_factor = 1.0f / (1.0f + (float)block_size / 1048576.0f);
    accept_probability *= size_factor;
  }

  if (block_hash != NULL && block_fib > 0) {
    // Higher-FIB (more popular) blocks get a slight accept-probability boost.
    // The boost is linear in FIB level up to FIB_BOOST_CAP and applied before
    // the clamp below, so a popular block is more likely to be retained while
    // a cold block (fib == 0) is unaffected.
    uint32_t fib_level = block_fib < FIB_BOOST_CAP ? block_fib : FIB_BOOST_CAP;
    accept_probability *= (1.0f + FIB_BOOST_PER_LEVEL * (float)fib_level);
  }

  if (accept_probability < 0.0f) accept_probability = 0.0f;
  if (accept_probability > 1.0f) accept_probability = 1.0f;

  float roll = platform_random_uniform_float();
  return roll < accept_probability;
}

// --- Compute composite storage score ---
// S(j) = w_{self→j} × (1 - capacity_j) × 1/(1 + latency/β) × availability_j

static float compute_storage_score(const net_node_t* node, uint32_t latency_beta_us) {
  if (node == NULL) return 0.0f;

  float weight = node->weight;
  if (weight < FIND_BLOCK_MIN_WEIGHT) weight = FIND_BLOCK_MIN_WEIGHT;

  float capacity_factor = 1.0f - node->capacity;
  if (capacity_factor < 0.0f) capacity_factor = 0.0f;

  float latency_factor = 1.0f / (1.0f + (float)node->latency_ms * 1000.0f / (float)latency_beta_us);

  float availability = node->availability;

  return weight * capacity_factor * latency_factor * availability;
}

// --- StoreBlock execute ---

store_block_result_e store_block_execute(
    eabf_table_t* eabf_table,
    connection_manager_t* conn_mgr,
    ring_set_t* rings,
    const node_id_t* local_id,
    float local_capacity,
    node_phase_e local_phase,
    const store_block_state_t* state,
    net_node_t** next_hops,
    size_t* next_hop_count,
    churn_route_tally_t* route_out,
    uint8_t replication_only) {
  if (state == NULL || local_id == NULL || next_hops == NULL || next_hop_count == NULL) {
    return STORE_BLOCK_DECLINED;
  }

  *next_hop_count = 0;

  // Step 1: Check SHOULD-ACCEPT
  log_error("store:ann cap=%.3f phase=%d size=%u fib=%u", local_capacity, (int)local_phase, (unsigned)state->block_size, state->block_fib);
  /* Phase 1 (§1.1): acceptance and replication are separate decisions — a
     replication_only caller asks for hops even when it would accept locally. */
  if (store_block_should_accept(local_capacity, local_phase, state->block_hash,
                                state->block_size, state->block_fib) &&
      !replication_only) {
    return STORE_BLOCK_ACCEPTED;
  }

  // Step 2: If max_hops == 0, decline
  if (state->max_hops == 0) {
    return STORE_BLOCK_MAX_HOPS_REACHED;
  }

  // Step 2a: Check connection manager gravity wells first (connected peers)
  if (conn_mgr != NULL) {
    size_t match_count = 0;
    peer_connection_t** matches = connection_manager_get_peers_for_topic(
        conn_mgr, state->block_hash, 32, &match_count);
    if (matches != NULL && match_count > 0) {
      for (size_t match_index = 0; match_index < match_count; match_index++) {
        peer_connection_t* peer = matches[match_index];
        bool in_path = false;
        for (uint8_t path_index = 0; path_index < state->path_len; path_index++) {
          if (node_id_equals(&state->path[path_index], &peer->remote_node_id)) {
            in_path = true;
            break;
          }
        }
        if (route_out && in_path) churn_route_reject(route_out, true, false, false, false);
        if (!in_path) {
          // Skip peers already in visited bloom
          if (find_block_is_visited(state->visited_bloom, state->visited_count,
                                    peer->remote_node_id.hash)) {
            if (route_out) churn_route_reject(route_out, true, false, false, false);
            continue;
          }
          net_node_t* peer_node = ring_set_find_by_id(rings, &peer->remote_node_id);
          if (route_out && (peer_node == NULL ||
                            (peer_node->flags & NET_NODE_FLAG_RENDEZVOUS))) {
            churn_route_reject(route_out, false, false, false, false);
          }
          if (peer_node != NULL && !(peer_node->flags & NET_NODE_FLAG_RENDEZVOUS)) {
            if (route_out) {
              route_out->source = CHURN_ROUTE_SOURCE_CONNMGR;
              route_out->selected = 1;
            }
            next_hops[0] = peer_node;
            *next_hop_count = 1;
            free(matches);
            return STORE_BLOCK_FORWARDING;
          }
        }
      }
      free(matches);
    }
  }

  // Step 2.5: Check EABF gravity wells for directed walk
  net_node_t* gravity_candidate = NULL;
  float gravity_best_weight = FIND_BLOCK_MIN_WEIGHT;
  uint32_t gravity_best_level = UINT32_MAX;

  if (eabf_table != NULL) {
  for (size_t index = 0; index < eabf_table->count; index++) {
    eabf_entry_t* entry = &eabf_table->entries[index];
    eabf_t* eabf = entry->eabf;
    if (eabf == NULL) continue;

    uint32_t hops = 0;
    bool found = eabf_check(eabf, state->block_hash, 32, &hops);
    if (route_out && !found) churn_route_reject(route_out, false, false, false, false);
    if (!found) continue;

    net_node_t* peer_node = ring_set_find_by_id(rings, &entry->peer_id);
    if (route_out && peer_node == NULL) churn_route_reject(route_out, false, false, false, false);
    if (peer_node == NULL) continue;
    if (route_out && (peer_node->flags & NET_NODE_FLAG_RENDEZVOUS))
      churn_route_reject(route_out, false, false, false, false);
    if (peer_node->flags & NET_NODE_FLAG_RENDEZVOUS) continue;
    if (route_out && peer_node->phase == NODE_PHASE_EXHALE)
      churn_route_reject(route_out, false, false, false, false);
    if (peer_node->phase == NODE_PHASE_EXHALE) continue;
    if (route_out && peer_node->consecutive_fails >= STORE_BLOCK_MAX_FAILS)
      churn_route_reject(route_out, false, false, false, true);
    if (peer_node->consecutive_fails >= STORE_BLOCK_MAX_FAILS) continue;

    // Skip peers in the path
    bool in_path = false;
    for (uint8_t path_index = 0; path_index < state->path_len; path_index++) {
      if (node_id_equals(&state->path[path_index], &peer_node->id)) {
        in_path = true;
        break;
      }
    }
    if (route_out && in_path) churn_route_reject(route_out, true, false, false, false);
    if (in_path) continue;

    if (find_block_is_visited(state->visited_bloom, state->visited_count, peer_node->id.hash)) {
      if (route_out) churn_route_reject(route_out, true, false, false, false);
      continue;
    }

    float weight = peer_node->weight;
    if (weight < FIND_BLOCK_MIN_WEIGHT) weight = FIND_BLOCK_MIN_WEIGHT;

    if (hops < gravity_best_level ||
        (hops == gravity_best_level && weight > gravity_best_weight)) {
      gravity_candidate = peer_node;
      gravity_best_weight = weight;
      gravity_best_level = hops;
    }
  }

  if (gravity_candidate != NULL) {
    if (route_out) {
      route_out->source = CHURN_ROUTE_SOURCE_EABF;
      route_out->selected = 1;
    }
    next_hops[0] = gravity_candidate;
    *next_hop_count = 1;
    return STORE_BLOCK_FORWARDING;
  }
  } // end if (eabf_table != NULL)

  // Step 3: If max_hops == 0, decline (redundant after EABF check, but kept for clarity)
  if (state->max_hops == 0) {
    return STORE_BLOCK_MAX_HOPS_REACHED;
  }

  log_error("store:ann wells-empty -> ring scan (hops=%d)", (int)state->max_hops);
  // Step 4-5: Declined — gather candidates from rings
  // Skip: exhale-phase peers, peers in visited bloom, peers with consecutive_fails >= MAX_FAILS,
  //       peers with weight < MIN_WEIGHT

  net_node_t* candidates[RING_K * RING_MAX_RINGS];
  float candidate_scores[RING_K * RING_MAX_RINGS];
  size_t candidate_count = 0;

  for (size_t ring_index = 0; ring_index < rings->ring_count; ring_index++) {
    ring_t* ring = &rings->rings[ring_index];
    for (int node_index = 0; node_index < ring->primary.length; node_index++) {
      net_node_t* node = ring->primary.data[node_index];
      if (node == NULL) continue;

      // Skip rendezvous-only nodes
      if (route_out && (node->flags & NET_NODE_FLAG_RENDEZVOUS))
        churn_route_reject(route_out, false, false, false, false);
      if (node->flags & NET_NODE_FLAG_RENDEZVOUS) continue;

      // Skip exhale-phase peers
      if (route_out && node->phase == NODE_PHASE_EXHALE)
        churn_route_reject(route_out, false, false, false, false);
      if (node->phase == NODE_PHASE_EXHALE) continue;

      // Skip peers with too many consecutive failures
      if (route_out && node->consecutive_fails >= STORE_BLOCK_MAX_FAILS)
        churn_route_reject(route_out, false, false, false, true);
      if (node->consecutive_fails >= STORE_BLOCK_MAX_FAILS) continue;

      // Skip peers in the path
      bool in_path = false;
      for (uint8_t path_index = 0; path_index < state->path_len; path_index++) {
        if (node_id_equals(&state->path[path_index], &node->id)) {
          in_path = true;
          break;
        }
      }
      if (route_out && in_path) churn_route_reject(route_out, true, false, false, false);
      if (in_path) continue;

      // Skip peers already in visited bloom
      if (find_block_is_visited(state->visited_bloom, state->visited_count, node->id.hash)) {
        if (route_out) churn_route_reject(route_out, true, false, false, false);
        continue;
      }

      // Compute composite storage score
      float score = compute_storage_score(node, RING_BETA_MS * 1000);
      if (route_out && score < FIND_BLOCK_MIN_WEIGHT)
        churn_route_reject(route_out, false, true, false, false);
      if (score < FIND_BLOCK_MIN_WEIGHT) continue;

      if (candidate_count < RING_K * RING_MAX_RINGS) {
        candidates[candidate_count] = node;
        candidate_scores[candidate_count] = score;
        candidate_count++;
      }
    log_error("store:ann ring cand=%zu score=%.4f", candidate_count, score);
    }
  }

  // Also check secondary ring members
  for (size_t ring_index = 0; ring_index < rings->ring_count; ring_index++) {
    ring_t* ring = &rings->rings[ring_index];
    for (int node_index = 0; node_index < ring->secondary.length; node_index++) {
      net_node_t* node = ring->secondary.data[node_index];
      if (node == NULL) continue;

      if (route_out && (node->flags & NET_NODE_FLAG_RENDEZVOUS))
        churn_route_reject(route_out, false, false, false, false);
      if (node->flags & NET_NODE_FLAG_RENDEZVOUS) continue;
      if (route_out && node->phase == NODE_PHASE_EXHALE)
        churn_route_reject(route_out, false, false, false, false);
      if (node->phase == NODE_PHASE_EXHALE) continue;
      if (route_out && node->consecutive_fails >= STORE_BLOCK_MAX_FAILS)
        churn_route_reject(route_out, false, false, false, true);
      if (node->consecutive_fails >= STORE_BLOCK_MAX_FAILS) continue;

      bool in_path = false;
      for (uint8_t path_index = 0; path_index < state->path_len; path_index++) {
        if (node_id_equals(&state->path[path_index], &node->id)) {
          in_path = true;
          break;
        }
      }
      if (route_out && in_path) churn_route_reject(route_out, true, false, false, false);
      if (in_path) continue;

      if (find_block_is_visited(state->visited_bloom, state->visited_count, node->id.hash)) {
        if (route_out) churn_route_reject(route_out, true, false, false, false);
        continue;
      }

      float score = compute_storage_score(node, RING_BETA_MS * 1000);
      if (route_out && score < FIND_BLOCK_MIN_WEIGHT)
        churn_route_reject(route_out, false, true, false, false);
      if (score < FIND_BLOCK_MIN_WEIGHT) continue;

      if (candidate_count < RING_K * RING_MAX_RINGS) {
        candidates[candidate_count] = node;
        candidate_scores[candidate_count] = score;
        candidate_count++;
      }
    log_error("store:ann ring cand=%zu score=%.4f", candidate_count, score);
    }
  }

  // Step 6: Roulette-wheel select FORWARD_FANOUT candidates
  if (candidate_count > 0) {
    *next_hop_count = find_block_roulette_wheel_select(
        candidates, candidate_scores, candidate_count,
        STORE_BLOCK_FORWARD_FANOUT, next_hops);
    if (route_out) {
      route_out->source = CHURN_ROUTE_SOURCE_RING;
      route_out->selected = (uint16_t)*next_hop_count;
    }
    if (*next_hop_count > 0) {
      return STORE_BLOCK_FORWARDING;
    }
  }

  return STORE_BLOCK_DECLINED;
}