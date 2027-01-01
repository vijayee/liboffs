//
// Created by victor on 5/14/25.
//

#ifndef OFFS_STORE_BLOCK_H
#define OFFS_STORE_BLOCK_H

#include "eabf.h"
#include "ring_set.h"
#include "authority.h"
#include "connection_manager.h"
#include "route_tally.h"
#include <stdint.h>
#include <stdbool.h>

// StoreBlock constants from Network Design spec
#define STORE_BLOCK_FORWARD_FANOUT 3
#define STORE_BLOCK_MAX_HOPS 6
#define STORE_BLOCK_MAX_VISITED_BLOOM 256  // bytes = 2048 bits
#define STORE_BLOCK_MAX_FAILS 3
#define STORE_BLOCK_EXHALE_CAPACITY_THRESHOLD 0.80f
#define STORE_BLOCK_INHALE_CAPACITY_THRESHOLD 0.50f

// StoreBlock result codes
typedef enum store_block_result_e {
  STORE_BLOCK_ACCEPTED,
  STORE_BLOCK_DECLINED,
  STORE_BLOCK_FORWARDING,
  STORE_BLOCK_MAX_HOPS_REACHED
} store_block_result_e;

// StoreBlock state — used internally by the handler
typedef struct store_block_state_t {
  uint64_t message_id;
  uint8_t block_hash[32];
  uint32_t block_size;
  uint32_t block_fib;
  uint8_t replicas_needed;
  uint8_t max_hops;
  uint8_t visited_bloom[STORE_BLOCK_MAX_VISITED_BLOOM];
  uint16_t visited_count;
  node_id_t path[STORE_BLOCK_MAX_HOPS];
  uint8_t path_len;
  uint64_t start_time_ms;
  bool carry_data;
} store_block_state_t;

// Compute SHOULD-ACCEPT for a StoreBlock request
// Returns true if we should accept the block. block_fib is the block's
// popularity counter; higher-FIB blocks get a bounded accept-probability boost.
bool store_block_should_accept(float local_capacity, node_phase_e local_phase,
                                const uint8_t* block_hash, uint32_t block_size,
                                uint32_t block_fib);

// Execute StoreBlock handler logic
// Returns result code and populates next_hops for FORWARDING result
// If replication_only is set, the SHOULD-ACCEPT early return is suppressed:
// Phase 1 (§1.1): acceptance and replication are separate decisions — a
// replication_only caller asks for hops even when it would accept locally
// (the origin's carry-result flow always fans out its declared replicas),
// while peer handlers and tests pass 0 for the legacy accept-or-forward
// behavior.
store_block_result_e store_block_execute(
    eabf_table_t* eabf_table,
    connection_manager_t* conn_mgr,
    ring_set_t* rings,
    const node_id_t* local_id,
    float local_capacity,
    node_phase_e local_phase,
    const store_block_state_t* state,
    /* Output: selected next-hop nodes (up to FORWARD_FANOUT) */
    net_node_t** next_hops,
    size_t* next_hop_count,
    /* Observation-only: NULL-tolerant route-choice tally (rejected/selected) */
    churn_route_tally_t* route_out,
    uint8_t replication_only);

#endif // OFFS_STORE_BLOCK_H