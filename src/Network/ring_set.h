//
// Created by victor on 5/14/25.
//

#ifndef OFFS_RING_SET_H
#define OFFS_RING_SET_H

#include "ring.h"
#include "net_node.h"
#include "topology_metrics.h"
#include <stdint.h>
#include <stddef.h>

// Meridian ring constants (from Network Design spec)
#define RING_ALPHA 2       // log base for latency bucketing
#define RING_BETA_MS 5     // innermost ring radius in ms
#define RING_K 8           // primary members per ring
#define RING_M 4           // secondary members per ring

typedef struct ring_set_t {
  ring_t rings[RING_MAX_RINGS];
  size_t ring_count;
  size_t primary_ring_size;
  size_t secondary_ring_size;
  int32_t exponent_base;
} ring_set_t;

ring_set_t* ring_set_create(size_t primary_size, size_t secondary_size, int32_t exponent_base);
void ring_set_destroy(ring_set_t* set);

int ring_set_get_ring_index(const ring_set_t* set, uint32_t latency_us);
ring_t* ring_set_get_ring(ring_set_t* set, uint32_t latency_us);

/* Insert node into the ring matching latency_us (0 = unmeasured -> the
   OUTERMOST ring, Phase 3 §3.1). Tries the ring's primary, then its
   secondary; when both are full the Meridian replacement path activates
   while eligible_for_replacement holds (secondary[0] is promoted into
   primary and the insert is retried). Returns 0 on success — the ring
   owns the node afterwards; on a nonzero return the caller owns it and
   must destroy it. */
int ring_set_insert(ring_set_t* set, net_node_t* node, uint32_t latency_us);
net_node_t* ring_set_find_by_id(ring_set_t* set, const node_id_t* id);
net_node_t* ring_set_find_closest(ring_set_t* set);
bool ring_set_erase(ring_set_t* set, const node_id_t* id);

/* Phase 3 §3.3: re-bin an already-ringed node onto a fresh latency
   measurement. Finds the node across rings; absent -> -1 (the caller
   decides whether to insert). Present -> the measurement is EWMA-mixed
   into the node via net_node_update_latency (guarded: latency_ms <= 0 is
   an invalid measurement and is a no-op returning the current ring
   index). When the updated latency lands in a different ring the node is
   erased from its current ring and pushed into the new one (primary,
   else secondary); if the new ring is full the node is re-pushed into
   its ORIGINAL list in the old ring — re-binning refreshes placement
   only and never loses membership. Returns the node's ring index after
   the call. */
int ring_set_rebin(ring_set_t* set, const node_id_t* id, float latency_ms);

bool ring_set_eligible_for_replacement(const ring_set_t* set, int ring_index);
net_node_t* ring_set_promote_secondary(ring_set_t* set, int ring_index);

size_t ring_set_total_nodes(const ring_set_t* set);
void ring_set_clear_nodes(ring_set_t* set);

// Select one random node from each non-empty primary ring, excluding exclude_id if non-NULL.
// Returns the number of nodes selected (up to max_nodes).
size_t ring_set_get_random_nodes(const ring_set_t* set,
                                  net_node_t* nodes,
                                  size_t max_nodes,
                                  const node_id_t* exclude_id);

// Collect ring topology entries for metrics reporting.
// Fills `entries` with up to `max_entries` ring_topology_entry_t structs.
// Returns the number of entries collected.
size_t ring_set_collect_topology(const ring_set_t* set,
                                  ring_topology_entry_t* entries,
                                  size_t max_entries);

#endif // OFFS_RING_SET_H