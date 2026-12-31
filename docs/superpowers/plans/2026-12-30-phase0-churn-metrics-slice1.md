# Phase 0 churn metrics slice 1 — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Observational churn instrumentation per the approved spec `docs/superpowers/specs/2026-12-30-phase0-churn-metrics-design.md` (OFFS-278): find/store/background counters, a duplicate-arrival observation LRU, and a 64-record recent-lookups ring on `topology_metrics_t`, rendered live in `/health` (`?churn=1` adds the ring dump) and pushed by the metrics snapshot tick.

**Architecture:** All new state lives in `topology_metrics_t` (owned by the network actor — single writer, plain `uint64_t` counters, no locks, no allocs: flat LRU + flat ring arrays). Counters are observed at three chokepoints: `conn_state_send` (all tx, classification by wire type), the two inbound wire-decode switches in `network.c` (`NETWORK_QUIC_DATA` + `NETWORK_RELAY_RECEIVED`, both have raw byte length), and the origin-side find lifecycle in `network_local_find_resume` / `network_handle_find_block*` / wanted-list termination sites (ring open/close). `/health` reads everything through the existing `network_metrics_snapshot_request` round-trip.

**Tech Stack:** C11, libcbor, GTest (`testliboffs` aggregate), GTest-driven RPC fixtures (`test_rpc_integration.cpp` + control-socket harness), valgrind (build-gdwarf4, `-gdwarf-4`).

**Behavioral invariant:** NO routing/storage change. Dup LRU and ring are observation-only. Counters must be incremented (never consumed) by routing code.

**Counter semantics (locked):**
- `find_requested` — origin-side local find starts (`churn_lookup_open` on a NEW wanted entry, not the dedup branch).
- `find_hops_forwarded` — successful outgoing `WIRE_FIND_BLOCK` transmissions (both forward loops; the tx chokepoint classifies them).
- `duplicate_query_arrivals` — repeat (origin_id, message_id) `WIRE_FIND_BLOCK` arrivals (dup LRU), including per-record `dup_arrivals` bumps.
- `not_found_notifies` — per requester notified with found=0 by wanted-list termination (4 sites).
- `ttl_expiries` — `find_block_execute` returning `FIND_BLOCK_TTL_EXPIRED` (2 sites).
- `block_reply_events` / `block_reply_bytes` — inbound `WIRE_FIND_BLOCK_RESPONSE` with `found == 1 && block_data != NULL` (2 sites).
- `store_requests` / `store_acks` — inbound `WIRE_STORE_BLOCK` / `WIRE_STORE_BLOCK_RESPONSE` (rx chokepoint).
- `seeks_sent` (tx `WIRE_SEEKING_BLOCKS`), `seek_offers_rx` (rx `WIRE_SEEKING_BLOCKS_RESPONSE`), `rank_sends` (tx `WIRE_RANK_BLOCK`), `ping_block_rx` (rx `WIRE_PING_BLOCK`), `closest_nodes_rx` (rx `WIRE_CLOSEST_NODES`/`_RESPONSE`/`_PROGRESS`).
- `bg_rx_bytes` / `bg_tx_bytes` — byte totals for the background class set: `WIRE_SEEKING_BLOCKS{,_RESPONSE}, WIRE_RANK_BLOCK, WIRE_PING_BLOCK{,_RESPONSE}, WIRE_GOSSIP, WIRE_GOSSIP_PULL, WIRE_ANTI_ENTROPY{,_OFFER,_RESPONSE}, WIRE_CLOSEST_NODES{,_RESPONSE,_PROGRESS}, WIRE_MEASURE_NODES{,_RESPONSE}`.

**Build/test commands (used throughout):**
- Build: `cmake --build build-gdwarf4 -j$(nproc)` (single-process build is fine; NOT parallel test runs)
- Unit tests: `./build-gdwarf4/test/testliboffs --gtest_filter=<Filter>`
- Valgrind: `cd build-gdwarf4 && valgrind --leak-check=full --error-exitcode=42 ./test/testliboffs --gtest_filter=<Filter>` (one process at a time)
- Never run two test/valgrind processes concurrently.

---

### Task 1: churn data model in `topology_metrics.h`

**Files:**
- Modify: `src/Network/topology_metrics.h`
- Test: `test/test_churn_metrics.cpp` (new; registered in `test/CMakeLists.txt`)

- [ ] **Step 1: Add the churn types to `src/Network/topology_metrics.h`**

Insert after the `network_t` forward declaration block (topology_metrics.h:29), before `topology_metrics_t`:

```c
/* ---- Phase 0 churn metrics (SELF_INFLICTED_CHURN.md §8, slice 1) ----
   Observation-only counters, duplicate-arrival LRU and 64-record lookup
   ring. Single writer: the network actor. Plain uint64_t — no locks. */

#define CHURN_LOOKUP_RING_CAPACITY 64
#define CHURN_DUP_LRU_CAPACITY 256

typedef enum churn_lookup_reason_t {
  CHURN_LOOKUP_OPEN = 0,      /* in-flight */
  CHURN_LOOKUP_FOUND = 1,
  CHURN_LOOKUP_NOT_FOUND = 2,
  CHURN_LOOKUP_TTL = 3,
  CHURN_LOOKUP_DEADLINE = 4,  /* 30s wanted-list deadline sweep */
  CHURN_LOOKUP_CANCELLED = 5, /* requester stream died, entry pruned */
} churn_lookup_reason_t;

/* Counter-only view (also the snapshot/render struct — the dup LRU array
   and the ring array are deliberately excluded from snapshots; the LRU
   occupancy rides in stats as dup_lru_count). */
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

typedef struct churn_lookup_record_t {
  node_id_t origin_id;
  uint64_t message_id;
  uint8_t hash_prefix[8];   /* first 8 bytes of the block hash */
  uint64_t start_time_ms;
  uint32_t hops_forwarded;
  uint32_t dup_arrivals;
  uint64_t reply_bytes;
  uint8_t reason;           /* churn_lookup_reason_t */
} churn_lookup_record_t;

typedef struct churn_metrics_t {
  churn_metrics_stats_t stats;
  /* Observation-only LRU of (origin_id, message_id): repeat arrival ->
     stats.duplicate_query_arrivals++ only. NEVER consulted by routing.
     Occupancy is stats.dup_lru_count. */
  churn_dup_entry_t dup_lru[CHURN_DUP_LRU_CAPACITY];
  /* Recent lookups ring: records written at index ring_count % capacity;
     overwrite is silent (oldest record). ring_count is monotonic. */
  churn_lookup_record_t ring[CHURN_LOOKUP_RING_CAPACITY];
  size_t ring_count;
} churn_metrics_t;
```

Add to `topology_metrics_t` (after `uint64_t collect_interval_ms;`):

```c
  churn_metrics_t churn;
```

Add after the existing function declarations:

```c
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
                                         churn_lookup_reason_t reason,
                                         uint64_t reply_bytes);
```

The header needs `#include "wire.h"` after `#include "rate_limit.h"` (the functions take `uint8_t wire_type` only — no include is strictly required; add it anyway so task 3's use sites in topology_metrics.c stay self-consistent).

- [ ] **Step 2: Add the test file registration to `test/CMakeLists.txt`**

Next to `test/CMakeLists.txt:110-113` (the health test sources), add:

```cmake
    src/../../test/test_churn_metrics.cpp
```

Match the exact style of neighboring entries — read lines 100-120 first and add `test/test_churn_metrics.cpp` in the same list (these are absolute-path `add_executable(testliboffs ...)` sources).

- [ ] **Step 3: Write the failing scaffolding test**

Create `test/test_churn_metrics.cpp`:

```cpp
// Phase 0 churn metrics: ring, dup LRU, counter classification.
#include <gtest/gtest.h>
#include "../../src/Network/topology_metrics.h"
#include "../../src/Network/wire.h"

namespace {

void fill_node_id(node_id_t* id, const char* hex16) {
  memset(id, 0, sizeof(*id));
  for (int i = 0; i < 16; i++) {
    char nibble = hex16[i];
    uint8_t value = (nibble >= '0' && nibble <= '9') ? nibble - '0'
                                                     : nibble - 'a' + 10;
    id->hash[i / 2] |= (i % 2 == 0) ? (value << 4) : value;
  }
}

uint8_t block_hash[32];

class ChurnMetrics : public ::testing::Test {
 protected:
  void SetUp() override {
    memset(block_hash, 0xAB, sizeof(block_hash));
    metrics_ = topology_metrics_create(NULL);
    ASSERT_NE(metrics_, nullptr);
  }
  void TearDown() override { topology_metrics_destroy(metrics_); }
  topology_metrics_t* metrics_ = nullptr;
};

}  // namespace
```

Note: this test needs `node_id_t` and topology_metrics_create(NULL). Add to the namespace:

```cpp
TEST_F(ChurnMetrics, ChurnLookupOpenAndClose) {
  node_id_t origin;
  fill_node_id(&origin, "0123456789abcdef0123456789abcdef");
  topology_metrics_churn_lookup_open(metrics_, 7, &origin, block_hash, 1000);
  ASSERT_EQ(metrics_->churn.stats.find_requested, 1u);
  ASSERT_EQ(metrics_->churn.ring_count, 1u);
  const churn_lookup_record_t& record =
      metrics_->churn.ring[metrics_->churn.ring_count % CHURN_LOOKUP_RING_CAPACITY - 1];
  EXPECT_EQ(record.message_id, 7u);
  EXPECT_EQ(record.reason, CHURN_LOOKUP_OPEN);
  EXPECT_EQ(record.hops_forwarded, 0u);
  EXPECT_EQ(record.start_time_ms, 1000u);
  EXPECT_EQ(memcmp(record.hash_prefix, block_hash, 8), 0);

  topology_metrics_churn_record_hop(metrics_, &origin, 7);
  EXPECT_EQ(record.hops_forwarded, 1u);

  topology_metrics_churn_lookup_close(metrics_, 7, &origin,
                                      CHURN_LOOKUP_FOUND, 1234);
  EXPECT_EQ(record.reason, CHURN_LOOKUP_FOUND);
  EXPECT_EQ(record.reply_bytes, 1234u);

  /* Close on an already-closed or missing record is a no-op. */
  topology_metrics_churn_lookup_close(metrics_, 7, &origin,
                                      CHURN_LOOKUP_DEADLINE, 0);
  EXPECT_EQ(record.reason, CHURN_LOOKUP_FOUND);
  topology_metrics_churn_lookup_close(metrics_, 99, &origin,
                                      CHURN_LOOKUP_FOUND, 0);
}
```

- [ ] **Step 4: Run to verify it fails**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='ChurnMetrics.*'`
Expected: FAIL — undefined references to `topology_metrics_churn_*` (or compile error for missing functions).

- [ ] **Step 5: Implement ring/LRU/classification in `src/Network/topology_metrics.c`**

Add includes (`src/Network/topology_metrics.c` currently includes its header + allocator + log — add):

```c
#include "wire.h"
#include <string.h>
```

Implementation (append at the end of the file):

```c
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
  for (size_t i = 0; i < sizeof(churn_background_classes); i++) {
    if (churn_background_classes[i] == wire_type) return true;
  }
  return false;
}

void topology_metrics_churn_tx(topology_metrics_t* metrics,
                               uint8_t wire_type, size_t wire_bytes) {
  if (metrics == NULL || wire_bytes == 0) return;
  switch (wire_type) {
    case WIRE_FIND_BLOCK:      metrics->churn.stats.find_hops_forwarded++; break;
    case WIRE_SEEKING_BLOCKS:  metrics->churn.stats.seeks_sent++; break;
    case WIRE_RANK_BLOCK:      metrics->churn.stats.rank_sends++; break;
    default: break;
  }
  if (churn_is_background_class(wire_type)) {
    metrics->churn.stats.bg_tx_bytes += wire_bytes;
  }
}

void topology_metrics_churn_rx(topology_metrics_t* metrics,
                               uint8_t wire_type, size_t wire_bytes) {
  if (metrics == NULL || wire_bytes == 0) return;
  switch (wire_type) {
    case WIRE_STORE_BLOCK:            metrics->churn.stats.store_requests++; break;
    case WIRE_STORE_BLOCK_RESPONSE:   metrics->churn.stats.store_acks++; break;
    case WIRE_SEEKING_BLOCKS_RESPONSE: metrics->churn.stats.seek_offers_rx++; break;
    case WIRE_PING_BLOCK:             metrics->churn.stats.ping_block_rx++; break;
    case WIRE_CLOSEST_NODES:
    case WIRE_CLOSEST_NODES_RESPONSE:
    case WIRE_CLOSEST_NODES_PROGRESS:
      metrics->churn.stats.closest_nodes_rx++;
      break;
    default: break;
  }
  if (churn_is_background_class(wire_type)) {
    metrics->churn.stats.bg_rx_bytes += wire_bytes;
  }
}

/* Open ring record for (origin_id, message_id), or NULL. `slot` receives
   the record index. Only reason==OPEN records match. */
static churn_lookup_record_t* churn_find_open_record(
    churn_metrics_t* churn, const node_id_t* origin_id, uint64_t message_id) {
  if (churn == NULL || origin_id == NULL) return NULL;
  size_t start = churn->ring_count > CHURN_LOOKUP_RING_CAPACITY
                     ? churn->ring_count - CHURN_LOOKUP_RING_CAPACITY
                     : 0;
  for (size_t i = start; i < churn->ring_count; i++) {
    churn_lookup_record_t* record = &churn->ring[i % CHURN_LOOKUP_RING_CAPACITY];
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
  for (size_t i = 0; i < churn->stats.dup_lru_count; i++) {
    if (churn->dup_lru[i].message_id == message_id &&
        node_id_equals(&churn->dup_lru[i].origin_id, origin_id)) {
      return &churn->dup_lru[i];
    }
  }
  return NULL;
}

void topology_metrics_churn_query_rx(topology_metrics_t* metrics,
                                     const node_id_t* origin_id,
                                     uint64_t message_id, uint64_t now_ms) {
  if (metrics == NULL || origin_id == NULL) return;
  churn_metrics_t* churn = &metrics->churn;
  churn_dup_entry_t* entry = churn_dup_find(churn, origin_id, message_id);
  if (entry != NULL) {
    churn->stats.duplicate_query_arrivals++;
    entry->last_seen_ms = now_ms;
    churn_lookup_record_t* record =
        churn_find_open_record(churn, origin_id, message_id);
    if (record != NULL) record->dup_arrivals++;
    return;
  }
  if (churn->stats.dup_lru_count < CHURN_DUP_LRU_CAPACITY) {
    entry = &churn->dup_lru[churn->stats.dup_lru_count++];
    entry->origin_id = *origin_id;
    entry->message_id = message_id;
    entry->last_seen_ms = now_ms;
  } else {
    /* LRU evict: overwrite the least recently seen entry. */
    size_t oldest = 0;
    for (size_t i = 1; i < churn->stats.dup_lru_count; i++) {
      if (churn->dup_lru[i].last_seen_ms < churn->dup_lru[oldest].last_seen_ms) {
        oldest = i;
      }
    }
    entry = &churn->dup_lru[oldest];
    entry->origin_id = *origin_id;
    entry->message_id = message_id;
    entry->last_seen_ms = now_ms;
  }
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
                                         churn_lookup_reason_t reason,
                                         uint64_t reply_bytes) {
  if (metrics == NULL) return;
  churn_lookup_record_t* record =
      churn_find_open_record(&metrics->churn, origin_id, message_id);
  if (record == NULL) return;
  record->reason = (uint8_t)reason;
  record->reply_bytes = reply_bytes;
}
```

- [ ] **Step 6: Run the tests to verify they pass**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='ChurnMetrics.*'`
Expected: PASS (the single test above).

- [ ] **Step 7: Add the remaining unit tests (ring overwrite, dup LRU, counters)**

Append to `test/test_churn_metrics.cpp`:

```cpp
namespace {

TEST_F(ChurnMetrics, ChurnLookupRingOverwritesOldest) {
  node_id_t origin;
  fill_node_id(&origin, "feed0000000000000000000000000001");
  for (uint64_t i = 1; i <= CHURN_LOOKUP_RING_CAPACITY + 4; i++) {
    topology_metrics_churn_lookup_open(metrics_, i, &origin, block_hash, i);
    topology_metrics_churn_lookup_close(metrics_, i, &origin,
                                        CHURN_LOOKUP_NOT_FOUND, 0);
  }
  EXPECT_EQ(metrics_->churn.ring_count, CHURN_LOOKUP_RING_CAPACITY + 4);
  EXPECT_EQ(metrics_->churn.stats.find_requested, CHURN_LOOKUP_RING_CAPACITY + 4);
  /* The newest record (id 68) sits at index (68 - 1) % 64 = 3. */
  const churn_lookup_record_t& newest =
      metrics_->churn.ring[(CHURN_LOOKUP_RING_CAPACITY + 4 - 1) % CHURN_LOOKUP_RING_CAPACITY];
  EXPECT_EQ(newest.message_id, CHURN_LOOKUP_RING_CAPACITY + 4);
  EXPECT_EQ(newest.reason, CHURN_LOOKUP_NOT_FOUND);
}

TEST_F(ChurnMetrics, ChurnDupLruCountsRepeatArrivalsAndBumpsRecord) {
  node_id_t origin;
  fill_node_id(&origin, "cafe0000000000000000000000000002");
  uint64_t message_id = 42;
  topology_metrics_churn_query_rx(metrics_, &origin, message_id, 1000);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);
  topology_metrics_churn_lookup_open(metrics_, message_id, &origin,
                                     block_hash, 1000);
  topology_metrics_churn_query_rx(metrics_, &origin, message_id, 1001);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 1u);
  size_t slot = (metrics_->churn.ring_count - 1) % CHURN_LOOKUP_RING_CAPACITY;
  EXPECT_EQ(metrics_->churn.ring[slot].dup_arrivals, 1u);
  topology_metrics_churn_query_rx(metrics_, &origin, message_id, 1002);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
  EXPECT_EQ(metrics_->churn.ring[slot].dup_arrivals, 2u);
  /* Different message id is NOT a duplicate. */
  topology_metrics_churn_query_rx(metrics_, &origin, message_id + 1, 1003);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
}

TEST_F(ChurnMetrics, ChurnDupLruEvictsOldestOnCapacity) {
  node_id_t origin_a;
  node_id_t origin_b;
  fill_node_id(&origin_a, "a0000000000000000000000000000001");
  fill_node_id(&origin_b, "b0000000000000000000000000000001");
  /* Fill the LRU with distinct (origin_a, i). */
  for (uint64_t i = 0; i < CHURN_DUP_LRU_CAPACITY; i++) {
    topology_metrics_churn_query_rx(metrics_, &origin_a, i, 1000 + i);
  }
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, CHURN_DUP_LRU_CAPACITY);
  /* id 0 has the oldest last_seen (1000) — a fresh arrival displaces it. */
  topology_metrics_churn_query_rx(metrics_, &origin_b, 900000, 2000);
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, CHURN_DUP_LRU_CAPACITY);
  /* Re-arrival of the evicted key is treated as first-seen (no dup). */
  topology_metrics_churn_query_rx(metrics_, &origin_a, 0, 2001);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);
}

TEST_F(ChurnMetrics, ChurnTxRxClassification) {
  node_id_t origin;
  fill_node_id(&origin, "c00000000000000000000000000000001");
  topology_metrics_churn_tx(metrics_, WIRE_FIND_BLOCK, 100);
  EXPECT_EQ(metrics_->churn.stats.find_hops_forwarded, 1u);
  topology_metrics_churn_tx(metrics_, WIRE_SEEKING_BLOCKS, 50);
  topology_metrics_churn_tx(metrics_, WIRE_RANK_BLOCK, 40);
  EXPECT_EQ(metrics_->churn.stats.seeks_sent, 1u);
  EXPECT_EQ(metrics_->churn.stats.rank_sends, 1u);
  EXPECT_EQ(metrics_->churn.stats.bg_tx_bytes, 90u);
  topology_metrics_churn_tx(metrics_, WIRE_FIND_BLOCK_RESPONSE, 10);
  /* Response types are outside the background set and not classified tx. */
  EXPECT_EQ(metrics_->churn.stats.bg_tx_bytes, 90u);

  topology_metrics_churn_rx(metrics_, WIRE_STORE_BLOCK, 300);
  topology_metrics_churn_rx(metrics_, WIRE_STORE_BLOCK_RESPONSE, 20);
  EXPECT_EQ(metrics_->churn.stats.store_requests, 1u);
  EXPECT_EQ(metrics_->churn.stats.store_acks, 1u);
  topology_metrics_churn_rx(metrics_, WIRE_SEEKING_BLOCKS_RESPONSE, 60);
  topology_metrics_churn_rx(metrics_, WIRE_PING_BLOCK, 30);
  topology_metrics_churn_rx(metrics_, WIRE_CLOSEST_NODES, 70);
  topology_metrics_churn_rx(metrics_, WIRE_CLOSEST_NODES_PROGRESS, 70);
  topology_metrics_churn_rx(metrics_, WIRE_MEASURE_NODES, 70);
  EXPECT_EQ(metrics_->churn.stats.seek_offers_rx, 1u);
  EXPECT_EQ(metrics_->churn.stats.ping_block_rx, 1u);
  EXPECT_EQ(metrics_->churn.stats.closest_nodes_rx, 2u);
  EXPECT_EQ(metrics_->churn.stats.bg_rx_bytes, 300u);
}

}  // namespace
```

Bg-byte check: all five rx calls land in the background set (SEEKING_BLOCKS_RESPONSE 60, PING_BLOCK 30, CLOSEST_NODES 70, CLOSEST_NODES_PROGRESS 70, MEASURE_NODES 70) → bg_rx_bytes = 300.

- [ ] **Step 8: Build + run full churn + health suites**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='ChurnMetrics.*:HealthHandler.*'`
Expected: PASS.

- [ ] **Step 9: Commit**

```bash
git add src/Network/topology_metrics.h src/Network/topology_metrics.c \
        test/test_churn_metrics.cpp test/CMakeLists.txt
git commit -m "feat(churn): Phase 0 churn_metrics_t — counters, dup LRU, lookup ring"
```

---

### Task 2: network rx hooks — chokepoints + dup query + record hops

**Files:**
- Modify: `src/Network/network.c`

- [ ] **Step 1: Hook the QUIC decode chokepoint**

In `network_dispatch`, `case NETWORK_QUIC_DATA:`, immediately after:
`uint8_t type = wire_get_type(wire_msg);` (network.c:7022) — i.e. BEFORE the salutation gate and rate limiter, so rate-limited and spoofed arrivals are counted as arrivals (this is the observation we want):

```c
      uint8_t type = wire_get_type(wire_msg);
      /* Phase 0 churn: observe every decoded wire arrival (bytes = raw
         payload length) before auth/rate-limit filtering. */
      topology_metrics_churn_rx(network->topology_metrics, type,
                                quic_data->length);
```

- [ ] **Step 2: Hook the relay decode chokepoint**

In `case NETWORK_RELAY_RECEIVED:`, immediately after `uint8_t type = wire_get_type(wire_msg);` (network.c:~7807):

```c
        uint8_t type = wire_get_type(wire_msg);
        /* Phase 0 churn: observe every relayed wire arrival. */
        topology_metrics_churn_rx(network->topology_metrics, type,
                                  relay_payload->payload_len);
```

- [ ] **Step 3: Hook duplicate-arrival observation + record hop bumps in `network_handle_find_block`**

In `network_handle_find_block` (def network.c:4680), right after the existing `message_log_record` block (network.c:4684-4688) add:

```c
  /* Phase 0 churn: duplicate (origin, message_id) arrivals — observation
     only, never consulted by routing. */
  topology_metrics_churn_query_rx(network->topology_metrics,
                                  &find->original_source, find->message_id,
                                  (uint64_t)time(NULL) * 1000);
```

In the same function's `FIND_BLOCK_FORWARDING` send loop, inside the
`if (send_result == 0) { reachable_hops++; ... }` block (network.c:~4905-4911),
after `reachable_hops++;` add:

```c
          topology_metrics_churn_record_hop(network->topology_metrics,
                                            &find->original_source,
                                            state.message_id);
```

- [ ] **Step 4: Bump the origin's own record on the origin dispatch loop**

In `network_local_find_resume` (def network.c:967), inside the forwarding loop's
`if (send_result == 0) { reachable_hops++; ... }` block (network.c:1160-1168),
after `reachable_hops++;` add:

```c
          topology_metrics_churn_record_hop(network->topology_metrics,
                                            &state.original_source,
                                            state.message_id);
```

- [ ] **Step 5: Build + verify existing tests still pass**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='HealthHandler.*:ChurnMetrics.*'`
Expected: PASS (no behavior change; the new hooks only write counters).

- [ ] **Step 6: Commit**

```bash
git add src/Network/network.c
git commit -m "feat(churn): wire rx chokepoints + dup-arrival/record-hop observation"
```

---

### Task 3: origin lifecycle — find open/close sites, ttl, not-found, block replies

**Files:**
- Modify: `src/Network/network.c`
- Modify: `src/Network/wanted_list.h` (sweep cb gains `message_id`)
- Modify: `src/Network/wanted_list.c`

- [ ] **Step 1: Extend the wanted-list sweep callback contract**

In `src/Network/wanted_list.h:65-70`, change the callback typedef:

```c
typedef void (*wanted_list_sweep_cb)(buffer_t* hash,
                                     wanted_requester_t* requesters,
                                     uint64_t message_id, void* user_data);
```
(and update the doc comment: "message_id is the entry's bound request nonce (0 if unset)").

In `src/Network/wanted_list.c` (`wanted_list_sweep`, network.c-called at
wanted_list.c:102-126), change `cb(entry->hash, entry->requesters, user_data);`
to:

```c
        cb(entry->hash, entry->requesters, entry->message_id, user_data);
```

- [ ] **Step 2: Open/close the ring in `network_local_find_resume`**

In `network_local_find_resume` (network.c:967):

a) After the new-lookup state build (`state.start_time_ms = now_ts;` at
network.c:1010), add:

```c
  /* Phase 0 churn: open the recent-lookup ring record for this origin.
     The wanted-entry dedup branch above never reaches this (existing
     entry -> requester appended, no new lookup). */
  topology_metrics_churn_lookup_open(network->topology_metrics,
                                     state.message_id,
                                     &network->authority->local_id,
                                     state.block_hash, now_ts);
```

b) In `case FIND_BLOCK_FOUND:` (network.c:1068), after `wanted_requester_list_destroy(requesters);` add:

```c
      topology_metrics_churn_lookup_close(network->topology_metrics,
                                          state.message_id,
                                          &network->authority->local_id,
                                          CHURN_LOOKUP_FOUND, 0);
```

c) In `case FIND_BLOCK_NOT_FOUND:` after the notify loop's
`wanted_requester_list_destroy(requesters);` add:

```c
      topology_metrics_churn_lookup_close(network->topology_metrics,
                                          state.message_id,
                                          &network->authority->local_id,
                                          CHURN_LOOKUP_NOT_FOUND, 0);
```
For the shared `case FIND_BLOCK_NOT_FOUND: case FIND_BLOCK_TTL_EXPIRED:` block
(network.c:1091-1122) use `result == FIND_BLOCK_TTL_EXPIRED ?
CHURN_LOOKUP_TTL : CHURN_LOOKUP_NOT_FOUND` as the reason.

d) In that same shared block, add the notify counter inside the requester
loop (next to each `actor_send_priority(req->actor, &fb_msg);`):

```c
          if (network->topology_metrics != NULL) {
            network->topology_metrics->churn.stats.not_found_notifies++;
          }
```

e) In `case FIND_BLOCK_FORWARDING:`, in the `reachable_hops == 0` immediate
fail branch (network.c:1190-1212), add after
`wanted_requester_list_destroy(requesters);` (loop form: after the requester
loop and its `free(req)` loop — note this branch frees with `free(req)`
directly, not `wanted_requester_list_destroy`):

```c
        topology_metrics_churn_lookup_close(network->topology_metrics,
                                            state.message_id,
                                            &network->authority->local_id,
                                            CHURN_LOOKUP_NOT_FOUND, 0);
```
and inside its per-requester send loop also apply the same
`not_found_notifies++` write from (d).

- [ ] **Step 3: Close the ring at the remaining termination sites**

In `network.c`:

a) **Origin found delivery** — in `network_handle_find_block_response`, in the
`wanted_list_remove` + found=1 notify branch (network.c:5127-5150), after the
notify loop `wanted_requester_list_destroy(requesters);`:

```c
      topology_metrics_churn_lookup_close(network->topology_metrics,
                                          wanted_message_id,
                                          &network->authority->local_id,
                                          CHURN_LOOKUP_FOUND,
                                          resp->block_data_len);
```
Read the enclosing block first: the message id bound to the wanted entry
(`entry->message_id` or the local variable used for the nonce binding check
at network.c:5204-5207 — the found branch uses the same source). Use that
variable; do not invent a new name. Also add inside this branch's requester
loop, right before/after `actor_send_priority(req->actor, &fb_msg);`:

```c
          if (network->topology_metrics != NULL) {
            network->topology_metrics->churn.stats.block_reply_events++;
          }
```

b) **Wanted-list not-found threshold** — in the same handler's found=0 branch
where `entry->not_found_count >= entry->fanout_count` triggers
`wanted_list_remove` + notify (network.c:5155-5242), after the notify loop
free, add the NOT_FOUND ring close (same shape as (a) with
`CHURN_LOOKUP_NOT_FOUND`), and add the per-requester
`not_found_notifies++` write inside that loop.

c) **Deadline sweep** — in `network_wanted_list_timeout_cb`
(network.c:2930), with the updated callback signature carrying
`message_id`, add before `wanted_requester_list_destroy(requesters);`:

```c
  if (network != NULL && network->topology_metrics != NULL) {
    topology_metrics_churn_lookup_close(
        network->topology_metrics, message_id,
        &network->authority->local_id, CHURN_LOOKUP_DEADLINE, 0);
  }
```
(`network` is `user_data`; add `network_t* network = (network_t*)user_data;`
at the top of the callback, and inside the requester loop add the
`not_found_notifies++` write next to each `actor_send_priority`.)

d) **TTL expiries** — at BOTH `find_block_execute` result sites:
`network_local_find_resume` shared case (network.c:1091) — the
`if (result == FIND_BLOCK_TTL_EXPIRED)` EABF-subscribe blocks at
network.c:1094-1101 AND network.c:4785-4794 — add next to each:

```c
if (network->topology_metrics != NULL) {
  network->topology_metrics->churn.stats.ttl_expiries++;
}
```

e) **Block reply at the hop-relay found branch** — `network_handle_find_block_response`
intermediate-hop relay branch (network.c:5037-5061), where a found response
carrying block data is forwarded upstream: add

```c
      if (network->topology_metrics != NULL) {
        network->topology_metrics->churn.stats.block_reply_events++;
        network->topology_metrics->churn.stats.block_reply_bytes +=
            resp->block_data_len;
      }
```
Read the site first to match its decoded-struct variable name (`resp`/`response`).

f) **Origin block_reply_bytes** — in the (a) site, also add
`network->topology_metrics->churn.stats.block_reply_bytes += resp->block_data_len;`
next to the `block_reply_events++` (the origin received the block bytes).

g) **CANCELLED** — in `case NETWORK_LOCAL_FIND_CANCEL:` (network.c:7556-7568),
before `wanted_list_prune_requester(...)` add the pre-scan:

```c
      /* Phase 0 churn: entries whose ONLY requester is the dying actor
         are about to be dropped un-notified — close their ring record
         (observation-only). */
      if (network->topology_metrics != NULL && network->wanted_list != NULL) {
        for (wanted_entry_t* entry = network->wanted_list->entries;
             entry != NULL; entry = entry->next) {
          if (entry->message_id == 0 || entry->requesters == NULL ||
              entry->requesters->next != NULL ||
              entry->requesters->actor != cancel->requester) {
            continue;
          }
          topology_metrics_churn_lookup_close(
              network->topology_metrics, entry->message_id,
              &network->authority->local_id, CHURN_LOOKUP_CANCELLED, 0);
        }
      }
```

- [ ] **Step 4: Build + run the suites**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='HealthHandler.*:ChurnMetrics.*'`
Expected: PASS. (`store_requests`/`store_acks` stay counted at the rx
chokepoint from Task 1 — no handler hook, single source.)

- [ ] **Step 5: Commit**

```bash
git add src/Network/network.c src/Network/wanted_list.h src/Network/wanted_list.c
git commit -m "feat(churn): origin find lifecycle open/close + ttl/not-found counters"
```

---

### Task 4: tx chokepoint — `conn_state_send` + `quic_peer_send_data` byte out-param

**Files:**
- Modify: `src/Network/quic_peer_send.h`, `src/Network/quic_peer_send.c`
- Modify: `src/Network/conn_state.c`

- [ ] **Step 1: Add the byte out-param to `quic_peer_send_data`**

`src/Network/quic_peer_send.h:30` — change to:

```c
int quic_peer_send_data(network_t* network, peer_connection_t* peer,
                        cbor_item_t* cbor_msg, size_t* out_wire_bytes);
```

`src/Network/quic_peer_send.c:291` — wrap the body:

```c
int quic_peer_send_data(network_t* network, peer_connection_t* peer,
                        cbor_item_t* cbor_msg, size_t* out_wire_bytes) {
  if (out_wire_bytes != NULL) *out_wire_bytes = 0;
  return quic_peer_send_data_attempt(network, peer, NULL, cbor_msg,
                                     out_wire_bytes);
}
```

`quic_peer_send_data_attempt` (quic_peer_send.c:184) gains `size_t* out_wire_bytes`
as its 4th parameter; after successful serialization
(`cbor_data == NULL || serialized == 0` guard passes), set
`if (out_wire_bytes != NULL) *out_wire_bytes = cbor_len;`.
(Only one caller of `quic_peer_send_data` exists — `conn_state.c:69`; there
are no test callers, verified by grep.)

- [ ] **Step 2: Observe tx in `conn_state_send`**

In `src/Network/conn_state.c`, in `conn_state_send` after the
`message_log_record` block (conn_state.c:16-23), capture the wire type once:

```c
  uint8_t wire_type = (network->log != NULL)
                          ? wire_get_type(cbor_msg)
                          : wire_get_type(cbor_msg);
```

In `case CONN_STATE_DIRECT:` replace the two `return quic_peer_send*` lines
(conn_state.c:62-77) with:

```c
      size_t wire_bytes = 0;
      int send_result;
      if (conn_wire_type != WIRE_SALUTATION) {
        send_result = quic_peer_send_data(network, peer, cbor_msg, &wire_bytes);
      } else {
        send_result = quic_peer_send(network, peer, cbor_msg);
      }
      if (network->topology_metrics != NULL) {
        topology_metrics_churn_tx(network->topology_metrics, conn_wire_type,
                                  wire_bytes);
      }
      return send_result;
```
(`conn_wire_type` is the existing variable at conn_state.c:45 — hoist it to
function scope so both switch branches share it; the message_log call and the
churn call both reuse it.)

In the relay branch, after `size_t serialized = cbor_serialize_alloc(...)` and
before the `wire_relay_send_t` allocation:

```c
      if (network->topology_metrics != NULL) {
        topology_metrics_churn_tx(network->topology_metrics, conn_wire_type,
                                  cbor_len);
      }
```

- [ ] **Step 3: Build + run**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='HealthHandler.*:ChurnMetrics.*'`
Expected: PASS.

- [ ] **Step 4: Commit**

```bash
git add src/Network/quic_peer_send.h src/Network/quic_peer_send.c \
        src/Network/conn_state.c
git commit -m "feat(churn): tx classification at conn_state_send with wire byte sizes"
```

---

### Task 5: snapshot extension — `network_metrics_snapshot_t` carries the churn block

**Files:**
- Modify: `src/Network/network.h` (snapshot struct + handler declaration area, network.h:382-391)
- Modify: `src/Network/network.c` (`_network_handle_metrics_snapshot`, network.c:363-407)

- [ ] **Step 1: Extend `network_metrics_snapshot_t`**

In `src/Network/network.h`, after `float effective_rate[RPC_TYPE_COUNT];`:

```c
  /* Phase 0 churn — counters + recent-lookups ring (ring entries are
     already in chronological order: index 0 = oldest, count-1 = newest). */
  churn_metrics_stats_t churn;
  churn_lookup_record_t churn_ring[CHURN_LOOKUP_RING_CAPACITY];
  size_t churn_ring_count;
```

`network.h` already includes `topology_metrics.h`; verify (if not, add
`#include "topology_metrics.h"`).

- [ ] **Step 2: Copy the churn state in `_network_handle_metrics_snapshot`**

In `src/Network/network.c:363-407`, after the last `memcpy(snap.effective_rate, ...)`, add:

```c
    snap.churn = metrics->churn.stats;
    size_t ring_first =
        metrics->churn.ring_count > CHURN_LOOKUP_RING_CAPACITY
            ? metrics->churn.ring_count - CHURN_LOOKUP_RING_CAPACITY
            : 0;
    size_t ring_copy = 0;
    for (size_t i = ring_first; i < metrics->churn.ring_count; i++) {
      if (ring_copy >= CHURN_LOOKUP_RING_CAPACITY) break;
      snap.churn_ring[ring_copy] =
          metrics->churn.ring[i % CHURN_LOOKUP_RING_CAPACITY];
      ring_copy++;
    }
    snap.churn_ring_count = ring_copy;
```

- [ ] **Step 3: Assert snapshot flow in the existing unit test**

Extend `TEST(HealthHandler, CollectTopologyMetrics)`
(`test/test_health_handler.cpp:95-157`): after the existing direct owner-side
writes (`network->topology_metrics` field writes, still inside the idle
window), add:

```cpp
  network->topology_metrics->churn.stats.find_requested = 5;
  network->topology_metrics->churn.stats.bg_rx_bytes = 700;
```

and after the `health_data_collect(&ctx)` assertions add:

```cpp
  ASSERT_EQ(data.churn.find_requested, 5u);
  ASSERT_EQ(data.churn.bg_rx_bytes, 700u);
```

(`health_data_t` gains these fields in Task 6 — if you run this task first,
the two ASSERT lines will fail to compile; land both Task 5 and Task 6
together or temporarily assert on the snapshot struct via
`network_metrics_snapshot_request` inside the same test file. Simplest: write
this test step as part of Task 6 step 5 and skip here.)

- [ ] **Step 4: Build**

Run: `cmake --build build-gdwarf4 -j$(nproc)`
Expected: clean build.

- [ ] **Step 5: Commit**

```bash
git add src/Network/network.h src/Network/network.c
git commit -m "feat(churn): metrics snapshot round-trip carries churn counters + ring"
```

---

### Task 6: `/health` render — churn counters live + `?churn=1` ring dump

**Files:**
- Modify: `src/ClientAPI/health_handler.h`, `src/ClientAPI/health_handler.c`
- Modify: `src/ClientAPI/HTTP/health_routes.c`
- Test: `test/test_health_handler.cpp`

- [ ] **Step 1: Extend `health_data_t` and the render API**

`src/ClientAPI/health_handler.h` — inside `health_data_t`, after
`uint64_t total_rpc_calls[PEER_RPC_TYPE_COUNT];`:

```c
  /* Phase 0 churn (populated on round-trip success) */
  uint8_t has_churn;
  churn_metrics_stats_t churn;
  size_t churn_ring_count;
  churn_lookup_record_t churn_ring[CHURN_LOOKUP_RING_CAPACITY];
```

and add the declaration:

```c
cJSON* health_data_to_json_ex(const health_data_t* data, uint8_t include_churn_ring);
```

- [ ] **Step 2: Copy in `health_data_collect`**

In `src/ClientAPI/health_handler.c:95-158`, after the
`memcpy(data.total_rpc_calls, snap.total_rpc_calls, ...)` line:

```c
      data.has_churn = 1;
      data.churn = snap.churn;
      data.churn_ring_count = snap.churn_ring_count;
      memcpy(data.churn_ring, snap.churn_ring, sizeof(data.churn_ring));
```

- [ ] **Step 3: Render in `health_data_to_json_ex`**

Rename the existing `health_data_to_json` body into:

```c
cJSON* health_data_to_json_ex(const health_data_t* data, uint8_t include_churn_ring) {
```
and the old name becomes:

```c
cJSON* health_data_to_json(const health_data_t* data) {
  return health_data_to_json_ex(data, 0);
}
```

At the end of `health_data_to_json_ex`, before `return root;` add:

```c
  /* Phase 0 churn counters — rendered live whenever the round-trip
     succeeded; the ring dump requires ?churn=1. */
  if (data->has_churn) {
    const churn_metrics_stats_t* churn_stats = &data->churn;
    cJSON* churn = cJSON_CreateObject();
    cJSON_AddNumberToObject(churn, "find_requested", (double)churn_stats->find_requested);
    cJSON_AddNumberToObject(churn, "find_hops_forwarded", (double)churn_stats->find_hops_forwarded);
    cJSON_AddNumberToObject(churn, "duplicate_query_arrivals", (double)churn_stats->duplicate_query_arrivals);
    cJSON_AddNumberToObject(churn, "not_found_notifies", (double)churn_stats->not_found_notifies);
    cJSON_AddNumberToObject(churn, "ttl_expiries", (double)churn_stats->ttl_expiries);
    cJSON_AddNumberToObject(churn, "block_reply_events", (double)churn_stats->block_reply_events);
    cJSON_AddNumberToObject(churn, "block_reply_bytes", (double)churn_stats->block_reply_bytes);
    cJSON_AddNumberToObject(churn, "store_requests", (double)churn_stats->store_requests);
    cJSON_AddNumberToObject(churn, "store_acks", (double)churn_stats->store_acks);
    cJSON_AddNumberToObject(churn, "seeks_sent", (double)churn_stats->seeks_sent);
    cJSON_AddNumberToObject(churn, "seek_offers_rx", (double)churn_stats->seek_offers_rx);
    cJSON_AddNumberToObject(churn, "rank_sends", (double)churn_stats->rank_sends);
    cJSON_AddNumberToObject(churn, "ping_block_rx", (double)churn_stats->ping_block_rx);
    cJSON_AddNumberToObject(churn, "closest_nodes_rx", (double)churn_stats->closest_nodes_rx);
    cJSON_AddNumberToObject(churn, "bg_rx_bytes", (double)churn_stats->bg_rx_bytes);
    cJSON_AddNumberToObject(churn, "bg_tx_bytes", (double)churn_stats->bg_tx_bytes);
    cJSON_AddNumberToObject(churn, "dup_lru_count", (double)churn_stats->dup_lru_count);
    cJSON_AddItemToObject(root, "churn", churn);

    if (include_churn_ring) {
      static const char churn_reason_labels[][16] = {
          "OPEN", "FOUND", "NOT_FOUND", "TTL", "DEADLINE", "CANCELLED"};
      cJSON* lookups = cJSON_CreateArray();
      for (size_t record_index = 0; record_index < data->churn_ring_count;
           record_index++) {
        const churn_lookup_record_t* record = &data->churn_ring[record_index];
        cJSON* entry = cJSON_CreateObject();
        char hex[17];
        static const char hex_digits[] = "0123456789abcdef";
        /* origin id prefix (16 hex of the first 8 bytes) */
        for (int i = 0; i < 16; i++) {
          uint8_t byte = record->origin_id.hash[i / 2];
          hex[i] = hex_digits[(i % 2 == 0) ? (byte >> 4) & 0xF : byte & 0xF];
        }
        hex[16] = '\0';
        cJSON_AddStringToObject(entry, "origin", hex);
        /* block hash prefix (8 hex of the first 4 bytes) — spec */
        for (int i = 0; i < 8; i++) {
          uint8_t byte = record->hash_prefix[i / 2];
          hex[i] = hex_digits[(i % 2 == 0) ? (byte >> 4) & 0xF : byte & 0xF];
        }
        hex[8] = '\0';
        cJSON_AddStringToObject(entry, "hash", hex);
        cJSON_AddNumberToObject(entry, "start_time_ms", (double)record->start_time_ms);
        cJSON_AddNumberToObject(entry, "hops_forwarded", (double)record->hops_forwarded);
        cJSON_AddNumberToObject(entry, "dup_arrivals", (double)record->dup_arrivals);
        cJSON_AddNumberToObject(entry, "reply_bytes", (double)record->reply_bytes);
        cJSON_AddStringToObject(entry, "reason",
                                churn_reason_labels[record->reason <= CHURN_LOOKUP_CANCELLED
                                                        ? record->reason
                                                        : 0]);
        cJSON_AddItemToArray(lookups, entry);
      }
      cJSON_AddItemToObject(churn, "lookups", lookups);
    }
  }
```

(`dup_lru_count` comes along in `churn_metrics_stats_t` — Task 5's
`snap.churn = metrics->churn.stats` struct copy already carries it, so
`data->churn.dup_lru_count` needs no extra plumbing.)

- [ ] **Step 4: `?churn=1` in the route middleware**

In `src/ClientAPI/HTTP/health_routes.c`, add the param helper (mirrors
`block_routes.c:29-59`) above `_health_middleware`:

```c
static int _query_has_param(const char* query_string, const char* name) {
  if (query_string == NULL) return 0;
  size_t name_len = strlen(name);
  const char* cursor = query_string;
  while (*cursor != '\0') {
    const char* separator = strchr(cursor, '&');
    size_t token_len = separator != NULL ? (size_t)(separator - cursor) : strlen(cursor);
    if (token_len == name_len && strncmp(cursor, name, name_len) == 0) {
      return 1;
    }
    if (token_len > name_len && strncmp(cursor, name, name_len) == 0 &&
        cursor[name_len] == '=') {
      return token_len == name_len + 2 && cursor[name_len + 1] == '1';
    }
    if (separator == NULL) break;
    cursor = separator + 1;
  }
  return 0;
}
```

In `_health_middleware`, replace
`cJSON* json = health_data_to_json(&data);` with:

```c
  uint8_t include_churn_ring = _query_has_param(request->query_string, "churn") ? 1 : 0;
  cJSON* json = health_data_to_json_ex(&data, include_churn_ring);
```

- [ ] **Step 5: Unit-test the render + collect flow**

In `test/test_health_handler.cpp`, extend `CollectTopologyMetrics`
(test_health_handler.cpp:95-157) per Task 5 step 3 (owner-side writes + collect
assertions) and add to the `ToJsonProducesValidOutput`/`ToJsonIncludesRpcCalls`
family a new test:

```cpp
TEST(HealthHandler, ToJsonIncludesChurnBlock) {
  health_data_t data;
  memset(&data, 0, sizeof(data));
  data.has_churn = 1;
  data.churn.find_requested = 3;
  data.churn.duplicate_query_arrivals = 2;
  data.churn.bg_rx_bytes = 1234;
  data.churn_ring_count = 1;
  node_id_t origin;
  memset(&origin, 0xA0, sizeof(origin));
  data.churn_ring[0].origin_id = origin;
  memset(data.churn_ring[0].hash_prefix, 0xBB, 8);
  data.churn_ring[0].message_id = 11;
  data.churn_ring[0].start_time_ms = 5678;
  data.churn_ring[0].hops_forwarded = 2;
  data.churn_ring[0].dup_arrivals = 1;
  data.churn_ring[0].reply_bytes = 4321;
  data.churn_ring[0].reason = CHURN_LOOKUP_FOUND;

  cJSON* json = health_data_to_json_ex(&data, 1);
  ASSERT_NE(json, nullptr);
  char* printed = cJSON_Print(json);
  std::string text = printed != nullptr ? printed : "";
  free(printed);
  cJSON_Delete(json);

  EXPECT_NE(text.find("\"find_requested\": 3"), std::string::npos);
  EXPECT_NE(text.find("\"lookups\""), std::string::npos);
  EXPECT_NE(text.find("\"reason\": \"FOUND\""), std::string::npos);
  EXPECT_NE(text.find("\"hops_forwarded\": 2"), std::string::npos);

  /* Without the flag the lookups array is absent, counters present. */
  cJSON* no_ring = health_data_to_json_ex(&data, 0);
  ASSERT_NE(no_ring, nullptr);
  printed = cJSON_Print(no_ring);
  std::string no_ring_text = printed != nullptr ? printed : "";
  free(printed);
  cJSON_Delete(no_ring);
  EXPECT_NE(no_ring_text.find("\"find_requested\": 3"), std::string::npos);
  EXPECT_EQ(no_ring_text.find("\"lookups\""), std::string::npos);
}
```

- [ ] **Step 6: Run + valgrind**

Run:
`cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='HealthHandler.*:ChurnMetrics.*'`
then
`cd build-gdwarf4 && valgrind --leak-check=full --error-exitcode=42 ./test/testliboffs --gtest_filter='HealthHandler.*:ChurnMetrics.*'`
Expected: tests PASS, valgrind reports 0 leaks / no new errors.

- [ ] **Step 7: Commit**

```bash
git add src/ClientAPI/health_handler.h src/ClientAPI/health_handler.c \
        src/ClientAPI/HTTP/health_routes.c src/Network/network.h \
        src/Network/network.c test/test_health_handler.cpp
git commit -m "feat(health): live churn counter block + ?churn=1 recent-lookups dump"
```

---

### Task 7: metrics-server push — churn map in `topology_report`

**Files:**
- Modify: `src/Network/topology_report.c`

- [ ] **Step 1: Encode a nested `churn` map**

In `topology_report_encode` (topology_report.c:50+), just before the root
map's final additions, add a helper + call:

```c
static cbor_item_t* churn_report_encode(const churn_metrics_stats_t* churn) {
  if (churn == NULL) return NULL;
  static const char* keys[] = {
      "find_requested", "find_hops_forwarded", "duplicate_query_arrivals",
      "not_found_notifies", "ttl_expiries", "block_reply_events",
      "block_reply_bytes", "store_requests", "store_acks", "seeks_sent",
      "seek_offers_rx", "rank_sends", "ping_block_rx", "closest_nodes_rx",
      "bg_rx_bytes", "bg_tx_bytes"};
  const uint64_t* values[] = {
      &churn->find_requested, &churn->find_hops_forwarded,
      &churn->duplicate_query_arrivals, &churn->not_found_notifies,
      &churn->ttl_expiries, &churn->block_reply_events,
      &churn->block_reply_bytes, &churn->store_requests, &churn->store_acks,
      &churn->seeks_sent, &churn->seek_offers_rx, &churn->rank_sends,
      &churn->ping_block_rx, &churn->closest_nodes_rx, &churn->bg_rx_bytes,
      &churn->bg_tx_bytes};
  cbor_item_t* map = cbor_new_definite_map(sizeof(keys) / sizeof(keys[0]));
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
    cbor_item_t* key = cbor_build_string(keys[i]);
    cbor_item_t* value = cbor_build_uint64(*values[i]);
    struct cbor_pair pair = {.key = key, .value = value};
    bool added = cbor_map_add(map, pair);
    cbor_decref(&key);
    cbor_decref(&value);
    if (!added) {
      cbor_decref(&map);
      return NULL;
    }
  }
  return map;
}
```

In the root map construction add (the `churn_map` only when non-NULL):

```c
  cbor_item_t* churn_map =
      churn_report_encode(&metrics->churn.stats);
  if (churn_map == NULL) {
    cbor_decref(&root);
    return NULL;
  }
  cbor_map_add(root, (struct cbor_pair){
                         .key = cbor_move(cbor_build_string("churn")),
                         .value = cbor_move(churn_map)});
```
Build the root map's declared size accordingly: read the
`cbor_new_definite_map(N)` call at the top of `topology_report_encode` and
increment its declared pair count by 1 so the added pair fits.

- [ ] **Step 2: Decode the `churn` map tolerantly**

In `topology_report_decode` (topology_report.c:189+): the decoder iterates
the root map's pairs — extend it so the "churn" key is parsed (and unknown
keys are skipped). Inside the pair loop:

```c
    } else if (cbor_isa_string(pair->key) &&
               cbor_string_length(pair->key) == strlen("churn") &&
               memcmp(cbor_string_handle(pair->key), "churn", strlen("churn")) == 0) {
      if (cbor_isa_map(pair->value)) {
        size_t churn_pairs = cbor_map_size(pair->value);
        struct cbor_pair* churn = cbor_map_handle(pair->value);
        for (size_t ci = 0; ci < churn_pairs; ci++) {
          if (!cbor_isa_string(churn[ci].key)) continue;
          const char* key = (const char*)cbor_string_handle(churn[ci].key);
          size_t key_len = cbor_string_length(churn[ci].key);
          uint64_t value = cbor_get_int(churn[ci].value);
          /* width-safe read: cbor_get_int (NOT *_get_uint64) — untrusted
             wire values may be narrower. Reference:
             memory note "libcbor getter width trap". */
          #define CHURN_SET_IF(name, field) \
            if (key_len == strlen(name) && memcmp(key, name, strlen(name)) == 0) { \
              metrics_out->churn.stats.field = value; \
              continue; \
            }
          CHURN_SET_IF("find_requested", find_requested)
          CHURN_SET_IF("find_hops_forwarded", find_hops_forwarded)
          CHURN_SET_IF("duplicate_query_arrivals", duplicate_query_arrivals)
          CHURN_SET_IF("not_found_notifies", not_found_notifies)
          CHURN_SET_IF("ttl_expiries", ttl_expiries)
          CHURN_SET_IF("block_reply_events", block_reply_events)
          CHURN_SET_IF("block_reply_bytes", block_reply_bytes)
          CHURN_SET_IF("store_requests", store_requests)
          CHURN_SET_IF("store_acks", store_acks)
          CHURN_SET_IF("seeks_sent", seeks_sent)
          CHURN_SET_IF("seek_offers_rx", seek_offers_rx)
          CHURN_SET_IF("rank_sends", rank_sends)
          CHURN_SET_IF("ping_block_rx", ping_block_rx)
          CHURN_SET_IF("closest_nodes_rx", closest_nodes_rx)
          CHURN_SET_IF("bg_rx_bytes", bg_rx_bytes)
          CHURN_SET_IF("bg_tx_bytes", bg_tx_bytes)
          #undef CHURN_SET_IF
        }
      }
      continue;
    }
```
Match the surrounding decode style (the file already iterates `cbor_map_handle`)
and make sure `continue` skips the key from the "unknown key" error handling
if the decoder validates strictly — read topology_report.c:189-280 and adapt.

NOTE: the metrics server (offs-metrics in ../OFFS) decodes reports through ITS
liboffs submodule — it tolerates the extra key only after a submodule bump;
until then its decode may treat unknown keys per its current copy of the
decoder. Landing encode+decode here is safe either way (the OLD decoder
ignores unknown keys — verify in the sibling copy
`../OFFS/deps/liboffs/src/Network/topology_report.c` that unknown keys are
skipped, not rejected; if the old decoder rejects unknown keys, coordinate the
metrics-server submodule bump BEFORE landing the encode change).

Verify now during implementation:
`grep -n "unknown\|return" ../OFFS/deps/liboffs/src/Network/topology_report.c | head`

If the sibling decoder rejects unknown keys: still land (metrics server will
just keep decoding old reports until its submodule bump), but add a comment
in the plan's final commit message noting the dependency.

- [ ] **Step 3: Build + report test**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='TopologyReport.*:ChurnMetrics.*'`
Expected: PASS (if a `TopologyReport` suite exists — check
`grep -rn "TopologyReport" test/ src/test/ 2>/dev/null`; add a round-trip
test there if the suite is missing:

```cpp
TEST(TopologyReport, EncodeCarriesChurnCounters) {
  /* build a minimal topology_metrics_t (topology_metrics_create(NULL)),
     set churn.stats.bg_rx_bytes = 8181, encode, decode back with
     topology_report_decode into a fresh topology_metrics_t, assert
     churn.stats.bg_rx_bytes == 8181. */
}
```
Write the full test body (read topology_report's existing test or the encode
call sites for the minimal arg set: reporter_id + timestamp_ms + metrics)).

- [ ] **Step 4: Commit**

```bash
git add src/Network/topology_report.c
git commit -m "feat(churn): top-level churn map in topology_report push"
```

---

### Task 8: control harness `CTRL_CHURN` + RPC fixture assertions

**Files:**
- Modify: `test/test_control_protocol.h`, `test/test_node_main.c`
- Test: `test/test_rpc_integration.cpp`

- [ ] **Step 1: Add the control command**

`test/test_control_protocol.h:50` area:

```c
#define CTRL_CHURN           "CHURN"
#define CTRL_RESP_CHURN      "CHURN_RESP"
```

`test/test_node_main.c` — new handler mirroring `handle_ring_cmd`
(test_node_main.c:798-825):

```c
/* CTRL_CHURN: dump Phase 0 churn counters + completed ring records as
   CHURN_RESP <find_requested>|<find_hops_forwarded>|<duplicate_query_arrivals>|
   <store_requests>|<store_acks>|<ttl_expiries>|<not_found_notifies>|
   <block_reply_events>|<msg_id>:<reason>:<hops>:<dups>;...
   (completed ring records only, newest last; reason chars O/F/N/T/D/C). */
static void handle_churn_cmd(int client_fd) {
  if (g_node.network == NULL || g_node.network->topology_metrics == NULL) {
    send_response(client_fd, CTRL_RESP_ERROR " no network");
    return;
  }
  churn_metrics_t* churn = &g_node.network->topology_metrics->churn;
  char response[8192];
  int offset = snprintf(response, sizeof(response),
                        "%s %llu|%llu|%llu|%llu|%llu|%llu|%llu|%llu|",
                        CTRL_RESP_CHURN,
                        (unsigned long long)churn->stats.find_requested,
                        (unsigned long long)churn->stats.find_hops_forwarded,
                        (unsigned long long)churn->stats.duplicate_query_arrivals,
                        (unsigned long long)churn->stats.store_requests,
                        (unsigned long long)churn->stats.store_acks,
                        (unsigned long long)churn->stats.ttl_expiries,
                        (unsigned long long)churn->stats.not_found_notifies,
                        (unsigned long long)churn->stats.block_reply_events);
  static const char churn_reason_chars[] = {'O', 'F', 'N', 'T', 'D', 'C'};
  size_t first = churn->ring_count > CHURN_LOOKUP_RING_CAPACITY
                     ? churn->ring_count - CHURN_LOOKUP_RING_CAPACITY
                     : 0;
  for (size_t i = first; i < churn->ring_count && offset > 0 &&
                         offset < (int)sizeof(response) - 64;
       i++) {
    const churn_lookup_record_t* record =
        &churn->ring[i % CHURN_LOOKUP_RING_CAPACITY];
    if (record->reason == CHURN_LOOKUP_OPEN) continue;
    offset += snprintf(response + offset, sizeof(response) - offset,
                       "%llX:%c:%u:%u;",
                       (unsigned long long)record->message_id,
                       churn_reason_chars[record->reason <= CHURN_LOOKUP_CANCELLED
                                              ? record->reason
                                              : 0],
                       record->hops_forwarded, record->dup_arrivals);
  }
  send_response(client_fd, response);
}
```

Wire into `handle_command` next to the `CTRL_RING` dispatch
(test_node_main.c:1589-1593), same `#ifdef OFFS_TEST` guard shape.

`test_node_main.c` already includes `topology_metrics.h` transitively via
network.h — verify, else add the include.

- [ ] **Step 2: Fixture assertions in `test_rpc_integration.cpp`**

In `TEST_F(RpcIntegrationTest, GossipDiscoveryDiamond)` (test_rpc_integration.cpp:1210),
after the existing discovery assertions, poll each diamond node's control
socket with `send_command(node_fd, CTRL_CHURN)` and parse with
`get_events`. Add helper near the parse helpers (read the file's
`parse_hash_from_store_response` for the style):

```cpp
namespace {
struct ChurnCounters {
  uint64_t find_requested = 0;
  uint64_t find_hops_forwarded = 0;
  uint64_t duplicate_query_arrivals = 0;
  uint64_t store_requests = 0;
  uint64_t store_acks = 0;
  uint64_t ttl_expiries = 0;
  uint64_t not_found_notifies = 0;
  uint64_t block_reply_events = 0;
  std::vector<std::string> records;
};

ChurnCounters parse_churn_response(const std::string& response_line) {
  ChurnCounters counters;
  std::istringstream stream(response_line);
  std::string tag;
  std::string payload;
  std::getline(stream, tag, ' ');
  std::getline(stream, payload);
  std::istringstream fields(payload);
  std::string field;
  for (int field_index = 0; field_index < 8 && std::getline(fields, field, '|');
       field_index++) {
    uint64_t value = strtoull(field.c_str(), nullptr, 10);
    switch (field_index) {
      case 0: counters.find_requested = value; break;
      case 1: counters.find_hops_forwarded = value; break;
      case 2: counters.duplicate_query_arrivals = value; break;
      case 3: counters.store_requests = value; break;
      case 4: counters.store_acks = value; break;
      case 5: counters.ttl_expiries = value; break;
      case 6: counters.not_found_notifies = value; break;
      case 7: counters.block_reply_events = value; break;
      default: break;
    }
  }
  std::getline(fields, field);       /* remaining records pipe-separated */
  std::istringstream record_stream(field);
  std::string record;
  while (std::getline(record_stream, record, ';')) {
    if (!record.empty()) counters.records.push_back(record);
  }
  return counters;
}
}  // namespace
```
(The member-pointer arithmetic above is intentionally simple; if the compiler
dislikes `counters.*(&ChurnCounters::find_requested + field_index)`, expand to
an explicit `switch (field_index)`.)

Assertions in the diamond test:

```cpp
  /* Phase 0 churn: the origin recorded a completed lookup, and at least
     one peer forwarded a find. */
  ASSERT_FALSE(churn_origin_text.empty());
  ASSERT_GT(churn_origin.find_requested, 0u);
  bool saw_completed_record = false;
  for (const std::string& record : churn_origin.records) {
    if (record.find(":F:") != std::string::npos ||
        record.find(":N:") != std::string::npos) {
      saw_completed_record = true;
    }
  }
  EXPECT_TRUE(saw_completed_record);
  bool saw_hop_on_peer = false;
  for (auto& peer_churn : churn_peers) {
    if (peer_churn.find_hops_forwarded > 0) saw_hop_on_peer = true;
  }
  EXPECT_TRUE(saw_hop_on_peer);
```

Also extend `TEST_F(RpcIntegrationTest, FindBlockTTLExpiry)` (line 915):
after its failure assertions, poll the ORIGIN node and expect a `:T:` record;

```cpp
  ASSERT_GT(churn_origin.ttl_expiries, 0u);
```

Note: `GossipDiscoveryDiamond` + these tests `GTEST_SKIP()` without msquic —
keep the churn assertions inside the msquic-guarded region (they run only
when `HAS_MSQUIC` is defined at build time, like the rest of the test body).

- [ ] **Step 3: Build + run with msquic**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/test_rpc_integration --gtest_filter='RpcIntegrationTest.GossipDiscoveryDiamond:RpcIntegrationTest.FindBlockTTLExpiry'`
Expected: PASS (these fixtures spin real QUIC nodes; single run at a time).

- [ ] **Step 4: Commit**

```bash
git add test/test_control_protocol.h test/test_node_main.c \
        test/test_rpc_integration.cpp
git commit -m "test(churn): CTRL_CHURN harness + RPC fixture churn assertions"
```

---

### Task 9: close-out — full suites, valgrind, de-wonk, ticket close

- [ ] **Step 1: Full unit build + suite**

Run: `cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs`
Expected: all suites PASS (single process, no parallel runs).

- [ ] **Step 2: Valgrind on the churn-affected suites**

`cd build-gdwarf4 && valgrind --leak-check=full --error-exitcode=42 ./test/testliboffs --gtest_filter='ChurnMetrics.*:HealthHandler.*:TopologyReport.*'`
Expected: 0 leaks, no invalid accesses. (Flat arrays — no new allocations;
any leak here is a regression from earlier work.)

- [ ] **Step 3: Integration + valgrind**

`./build-gdwarf4/test/test_rpc_integration --gtest_filter='RpcIntegrationTest.GossipDiscoveryDiamond:RpcIntegrationTest.FindBlockTTLExpiry:RpcIntegrationTest.RecallRoundtripAfterRelayReconnect'`
then the same filter under valgrind (one run at a time).
Expected: PASS; valgrind reports 0 new leaks vs the known-clean baseline.

- [ ] **Step 4: de-wonk audit**

Run the de-wonk skill checklist against the diff (`git diff master --stat`
vs landing): every hook site is observation-only, no TODO/FIXME/HACK/XXX in
touched files (`grep -n 'TODO\|FIXME\|HACK\|XXX' src/Network/topology_metrics.* src/Network/network.c src/Network/conn_state.c src/ClientAPI/health_handler.* test/test_churn_metrics.cpp test/test_node_main.c`),
counter names match the spec's data-model list exactly.

- [ ] **Step 5: Update the fleet runbook note + close the ticket**

Add one line to the spec doc's Surfaces section pointing at the landed
implementation (doc-only touch or comment in the ticket is enough), then:

```bash
H=/home/victor/.claude/skills/harmony/harmony
$H comment add OFFS-278 "Phase 0 slice 1 landed: <commit-list>; /health churn block live, ?churn=1 ring dump, CTRL_CHURN harness. StoreBlock verified-holder counts + ring/route-choice = slices 2/3."
$H ticket close OFFS-278 "Slice 1 implemented per spec; unit+RPC fixtures green; valgrind clean. Fleet verification (measure_cold2.sh ?churn=1 polls) deferred to the Hetzner runbook session."
```
(Fleet scrape additions to `measure_cold2.sh` live in the ../OFFS ops repo —
file an OFFS-side follow-up ticket rather than expanding this scope.)

---

## Self-review notes

- **Spec coverage:** counters (Data model 1) → Tasks 1-4 + Task 6; dup LRU → Tasks 1-2; recent-lookups ring → Tasks 1, 3; hook sites → Tasks 2-4; /health live + ?churn=1 → Task 6; snapshot tick push → Tasks 5 + 7 (report map; the trend-history CBOR ingest renders unchanged); unit tests → Task 1; integration (GossipDiscoveryDiamond asserts + ring completed record) → Task 8; fleet + measure_cold2.sh `dups=` → deferred follow-up (ops repo, non-goals boundary). 
- **Deliberate deviations from spec wording:** (a) store requests/acks counted at their wire handlers (not the rx chokepoint) so the count is adjacent to the block handling; (b) `find_hops_forwarded` counts every successful FIND_BLOCK send (origin fanout + hop forwards) — the P0 amplification measure; per-record hops cover the origin loop AND incoming loop via `record_hop`.
- **Type consistency:** `churn_metrics_stats_t` is the single counter struct reused by snapshot + health + report; `churn_lookup_record_t` reused end-to-end; reason enum shared.
