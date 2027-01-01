//
// Created by victor on 12/30/25.
//

#include <gtest/gtest.h>
#include <cstring>
#include <cstdint>
extern "C" {
#include "../src/Network/topology_metrics.h"
}

namespace {

void fill_node_id(node_id_t* id, const char* hex16) {
  memset(id, 0, sizeof(*id));
  for (int nibble_index = 0; hex16[nibble_index] != '\0' && nibble_index < 64;
       nibble_index++) {
    char nibble = hex16[nibble_index];
    uint8_t value = (nibble >= '0' && nibble <= '9') ? static_cast<uint8_t>(nibble - '0')
                                                     : static_cast<uint8_t>(nibble - 'a' + 10);
    id->hash[nibble_index / 2] |=
        (nibble_index % 2 == 0) ? static_cast<uint8_t>(value << 4) : value;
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

TEST_F(ChurnMetrics, ChurnLookupOpenAndClose) {
  node_id_t origin;
  fill_node_id(&origin, "0123456789abcdef0123456789abcdef");
  topology_metrics_churn_lookup_open(metrics_, 7, &origin, block_hash, 1000);
  ASSERT_EQ(metrics_->churn.stats.find_requested, 1u);
  ASSERT_EQ(metrics_->churn.ring_count, 1u);
  size_t record_slot = (metrics_->churn.ring_count - 1) % CHURN_LOOKUP_RING_CAPACITY;
  const churn_lookup_record_t& record = metrics_->churn.ring[record_slot];
  EXPECT_EQ(record.message_id, 7u);
  EXPECT_EQ(record.reason, CHURN_LOOKUP_OPEN);
  EXPECT_EQ(record.hops_forwarded, 0u);
  EXPECT_EQ(record.start_time_ms, 1000u);
  EXPECT_EQ(memcmp(record.hash_prefix, block_hash, sizeof(record.hash_prefix)),
            0);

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

TEST_F(ChurnMetrics, ChurnLookupOpenDedupsOnStillOpenRecord) {
  node_id_t origin;
  fill_node_id(&origin, "ded0000000000000000000000000001a");
  topology_metrics_churn_lookup_open(metrics_, 5, &origin, block_hash, 100);
  size_t record_count = metrics_->churn.ring_count;
  /* Re-open with the same (origin, message_id) is a no-op: the OPEN record
     stays, find_requested does not double-count. */
  topology_metrics_churn_lookup_open(metrics_, 5, &origin, block_hash, 200);
  EXPECT_EQ(metrics_->churn.ring_count, record_count);
  EXPECT_EQ(metrics_->churn.stats.find_requested, 1u);
  size_t record_slot = (record_count - 1) % CHURN_LOOKUP_RING_CAPACITY;
  EXPECT_EQ(metrics_->churn.ring[record_slot].start_time_ms, 100u);
}

TEST_F(ChurnMetrics, ChurnLookupRingOverwritesOldest) {
  node_id_t origin;
  fill_node_id(&origin, "feed0000000000000000000000000001");
  for (uint64_t lookup_index = 1;
       lookup_index <= CHURN_LOOKUP_RING_CAPACITY + 4; lookup_index++) {
    topology_metrics_churn_lookup_open(metrics_, lookup_index, &origin,
                                       block_hash, lookup_index);
    topology_metrics_churn_lookup_close(metrics_, lookup_index, &origin,
                                        CHURN_LOOKUP_NOT_FOUND, 0);
  }
  EXPECT_EQ(metrics_->churn.ring_count, CHURN_LOOKUP_RING_CAPACITY + 4);
  EXPECT_EQ(metrics_->churn.stats.find_requested, CHURN_LOOKUP_RING_CAPACITY + 4);
  /* The newest record (id 68) sits at index 67 % 64 = 3. */
  const churn_lookup_record_t& newest =
      metrics_->churn.ring[(CHURN_LOOKUP_RING_CAPACITY + 4 - 1) %
                           CHURN_LOOKUP_RING_CAPACITY];
  EXPECT_EQ(newest.message_id, CHURN_LOOKUP_RING_CAPACITY + 4);
  EXPECT_EQ(newest.reason, CHURN_LOOKUP_NOT_FOUND);
}

/* Phase 2 §2.2: claim/enforcement semantics. The first claimant processes
   the query (true); repeats are dropped (false) — but duplicate_query_arrivals
   and the matching OPEN record's dup_arrivals bump identically on both
   outcomes, so the churn report stays a faithful observation record. */
TEST_F(ChurnMetrics, ChurnDupClaimTrueFalseAndBumpsRecord) {
  node_id_t origin;
  fill_node_id(&origin, "cafe0000000000000000000000000002");
  uint64_t message_id = 42;
  EXPECT_TRUE(topology_metrics_churn_query_claim(metrics_, &origin, message_id,
                                                 1000));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);
  topology_metrics_churn_lookup_open(metrics_, message_id, &origin,
                                     block_hash, 1000);
  EXPECT_FALSE(topology_metrics_churn_query_claim(metrics_, &origin,
                                                  message_id, 1001));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 1u);
  size_t record_slot = (metrics_->churn.ring_count - 1) % CHURN_LOOKUP_RING_CAPACITY;
  EXPECT_EQ(metrics_->churn.ring[record_slot].dup_arrivals, 1u);
  EXPECT_FALSE(topology_metrics_churn_query_claim(metrics_, &origin,
                                                  message_id, 1002));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
  EXPECT_EQ(metrics_->churn.ring[record_slot].dup_arrivals, 2u);
  /* Different message id is NOT a duplicate — it claims true. */
  EXPECT_TRUE(topology_metrics_churn_query_claim(metrics_, &origin,
                                                 message_id + 1, 1003));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
  /* A different origin with the same message id is NOT a duplicate either. */
  node_id_t other_origin;
  fill_node_id(&other_origin, "cafe0000000000000000000000000003");
  EXPECT_TRUE(topology_metrics_churn_query_claim(metrics_, &other_origin,
                                                 message_id, 1004));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
}

TEST_F(ChurnMetrics, ChurnDupClaimRefreshesLastSeenAndRecord) {
  node_id_t origin;
  fill_node_id(&origin, "cafe0000000000000000000000000004");
  /* Fill the LRU with distinct (origin, ids 1..CAPACITY): id at fill
     position lookup_index has last_seen 1000+lookup_index. */
  for (uint64_t lookup_index = 0; lookup_index < CHURN_DUP_LRU_CAPACITY;
       lookup_index++) {
    EXPECT_TRUE(topology_metrics_churn_query_claim(
        metrics_, &origin, lookup_index + 1, 1000 + lookup_index));
  }
  /* A repeat arrival refreshes last_seen instead of inserting. */
  EXPECT_FALSE(topology_metrics_churn_query_claim(metrics_, &origin, 1, 2000));
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, CHURN_DUP_LRU_CAPACITY);
  /* The next fresh arrival evicts the true oldest victim (last_seen 1001,
     id 2), NOT the just-refreshed id 1 (last_seen 2000). */
  EXPECT_TRUE(
      topology_metrics_churn_query_claim(metrics_, &origin, 900000, 3000));
  bool id_1_live = false;
  bool id_2_live = false;
  for (size_t entry_index = 0; entry_index < CHURN_DUP_LRU_CAPACITY;
       entry_index++) {
    if (metrics_->churn.dup_lru[entry_index].message_id == 1) id_1_live = true;
    if (metrics_->churn.dup_lru[entry_index].message_id == 2) id_2_live = true;
  }
  EXPECT_TRUE(id_1_live);
  EXPECT_FALSE(id_2_live);
  /* The refreshed key is still a repeat claim while resident. */
  EXPECT_FALSE(topology_metrics_churn_query_claim(metrics_, &origin, 1, 2001));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
}

/* Phase 2 §2.3: found-response relay claim. The first claimant relays (true);
   repeats of the same (origin, message_id) are dropped duplicates (false) and
   each repeat bumps found_dup_relays_dropped. The LRU is capacity-evict
   without recency: a first-seen key overwrites slot 0 when full. */
TEST_F(ChurnMetrics, ChurnResponseClaimFirstRelayOnly) {
  node_id_t origin;
  fill_node_id(&origin, "cafe0000000000000000000000000006");
  EXPECT_TRUE(topology_metrics_churn_response_claim(metrics_, &origin, 42));
  EXPECT_EQ(metrics_->churn.stats.found_dup_relays_dropped, 0u);
  EXPECT_FALSE(topology_metrics_churn_response_claim(metrics_, &origin, 42));
  EXPECT_FALSE(topology_metrics_churn_response_claim(metrics_, &origin, 42));
  EXPECT_EQ(metrics_->churn.stats.found_dup_relays_dropped, 2u);
  EXPECT_EQ(metrics_->churn.response_lru_count, 1u);

  /* A different message id is a different lookup — it claims true. */
  EXPECT_TRUE(topology_metrics_churn_response_claim(metrics_, &origin, 43));
  /* A different origin with the same message id is NOT a duplicate. */
  node_id_t other_origin;
  fill_node_id(&other_origin, "cafe0000000000000000000000000007");
  EXPECT_TRUE(topology_metrics_churn_response_claim(metrics_, &other_origin, 42));
  EXPECT_EQ(metrics_->churn.stats.found_dup_relays_dropped, 2u);
  EXPECT_EQ(metrics_->churn.response_lru_count, 3u);
}

/* Phase 2 §2.3 (find cancel): the peek is PURE — it reads the dup LRU
   without claiming, counting, or refreshing, so a cancel arrival leaves
   duplicate_query_arrivals and the OPEN record's dup_arrivals untouched. */
TEST_F(ChurnMetrics, ChurnQueryClaimedPurePeek) {
  node_id_t origin;
  fill_node_id(&origin, "cafe0000000000000000000000000008");
  /* Absent key peeks false and writes nothing. */
  EXPECT_FALSE(topology_metrics_churn_query_claimed(metrics_, &origin, 77));
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, 0u);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);

  EXPECT_TRUE(topology_metrics_churn_query_claim(metrics_, &origin, 77, 1000));
  topology_metrics_churn_lookup_open(metrics_, 77, &origin, block_hash, 1000);
  /* Resident key peeks true — without mutating anything. */
  EXPECT_TRUE(topology_metrics_churn_query_claimed(metrics_, &origin, 77));
  EXPECT_TRUE(topology_metrics_churn_query_claimed(metrics_, &origin, 77));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);
  size_t record_slot = (metrics_->churn.ring_count - 1) % CHURN_LOOKUP_RING_CAPACITY;
  EXPECT_EQ(metrics_->churn.ring[record_slot].dup_arrivals, 0u);
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, 1u);

  /* A different origin with the same message id peeks false. */
  node_id_t other_origin;
  fill_node_id(&other_origin, "cafe0000000000000000000000000009");
  EXPECT_FALSE(topology_metrics_churn_query_claimed(metrics_, &other_origin, 77));
  /* NULL metrics is false (no footprint). */
  EXPECT_FALSE(topology_metrics_churn_query_claimed(NULL, &origin, 77));
}

/* Phase 2 §2.3 (find cancel): relay markers. The first mark for a
   (origin, message_id) claims the single relay (true); repeats are false.
   Separate from the query namespace: marking does not touch the dup LRU or
   the counters. The table is capacity-evict without recency: when full the
   oldest marker (slot 0) shifts out, so an evicted key can be marked again. */
TEST_F(ChurnMetrics, ChurnCancelMarkerRelayOncePerQuery) {
  node_id_t origin;
  fill_node_id(&origin, "cafe000000000000000000000000000a");
  EXPECT_TRUE(topology_metrics_churn_cancel_marked(metrics_, &origin, 55));
  EXPECT_FALSE(topology_metrics_churn_cancel_marked(metrics_, &origin, 55));
  EXPECT_FALSE(topology_metrics_churn_cancel_marked(metrics_, &origin, 55));
  /* A different message id and a different origin mark independently. */
  EXPECT_TRUE(topology_metrics_churn_cancel_marked(metrics_, &origin, 56));
  node_id_t other_origin;
  fill_node_id(&other_origin, "cafe000000000000000000000000000b");
  EXPECT_TRUE(topology_metrics_churn_cancel_marked(
      metrics_, &other_origin, 55));
  EXPECT_EQ(metrics_->churn.marker_count, 3u);
  EXPECT_EQ(metrics_->churn.stats.find_cancels_relayed, 0u);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, 0u);

  /* Capacity-evict: 13 free slots + 3 more markers shift the three
     originals (55, 56, other-origin's 55) out of the front. */
  for (uint64_t marker_index = 0; marker_index < CHURN_CANCEL_MARKER_CAPACITY;
       marker_index++) {
    EXPECT_TRUE(topology_metrics_churn_cancel_marked(
        metrics_, &origin, 100 + marker_index));
  }
  EXPECT_EQ(metrics_->churn.marker_count, CHURN_CANCEL_MARKER_CAPACITY);
  EXPECT_FALSE(topology_metrics_churn_cancel_marked(metrics_, &origin, 115))
      << "the newest marker is still resident";

  /* The oldest marker (origin, 55) was evicted — marking it claims true
     (and shifts the current oldest, key 100, out of slot 0). */
  EXPECT_TRUE(topology_metrics_churn_cancel_marked(metrics_, &origin, 55));
  EXPECT_EQ(metrics_->churn.marker_count, CHURN_CANCEL_MARKER_CAPACITY);
}

/* The observation hook stays intact: it ignores the claim verdict, so the
   counter bumps for first arrivals too (same as before enforcement). */
TEST_F(ChurnMetrics, ChurnQueryRxCountsFirstAndRepeatArrivals) {
  node_id_t origin;
  fill_node_id(&origin, "cafe0000000000000000000000000005");
  uint64_t message_id = 42;
  topology_metrics_churn_query_rx(metrics_, &origin, message_id, 1000);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);
  topology_metrics_churn_lookup_open(metrics_, message_id, &origin,
                                     block_hash, 1000);
  topology_metrics_churn_query_rx(metrics_, &origin, message_id, 1001);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 1u);
  size_t record_slot = (metrics_->churn.ring_count - 1) % CHURN_LOOKUP_RING_CAPACITY;
  EXPECT_EQ(metrics_->churn.ring[record_slot].dup_arrivals, 1u);
  topology_metrics_churn_query_rx(metrics_, &origin, message_id, 1002);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
  EXPECT_EQ(metrics_->churn.ring[record_slot].dup_arrivals, 2u);
  /* Different message id is NOT a duplicate. */
  topology_metrics_churn_query_rx(metrics_, &origin, message_id + 1, 1003);
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 2u);
}

TEST_F(ChurnMetrics, ChurnDupLruEvictsOldestOnCapacity) {
  node_id_t origin_a;
  node_id_t origin_b;
  fill_node_id(&origin_a, "a0000000000000000000000000000001");
  fill_node_id(&origin_b, "b0000000000000000000000000000001");
  /* Fill the LRU with distinct (origin_a, lookup_index). */
  for (uint64_t lookup_index = 0; lookup_index < CHURN_DUP_LRU_CAPACITY;
       lookup_index++) {
    EXPECT_TRUE(topology_metrics_churn_query_claim(
        metrics_, &origin_a, lookup_index, 1000 + lookup_index));
  }
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, CHURN_DUP_LRU_CAPACITY);
  /* Lookup 0 has the oldest last_seen (1000) — a fresh arrival displaces it. */
  EXPECT_TRUE(topology_metrics_churn_query_claim(metrics_, &origin_b, 900000,
                                                 2000));
  EXPECT_EQ(metrics_->churn.stats.dup_lru_count, CHURN_DUP_LRU_CAPACITY);
  /* Re-claim of an LRU-evicted key looks first-seen again (true), matching
     today's re-arrival behavior once the window has expired. It also claims
     by evicting the current oldest resident (key 1 at 1001) as usual. */
  EXPECT_TRUE(topology_metrics_churn_query_claim(metrics_, &origin_a, 0, 2001));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 0u);
  /* A still-resident key keeps claiming false (repeat). Key 0 was inserted
     at 2001, and origin_b's 900000 sits at 2000 — both survive. */
  EXPECT_FALSE(topology_metrics_churn_query_claim(metrics_, &origin_b, 900000,
                                                  2002));
  EXPECT_EQ(metrics_->churn.stats.duplicate_query_arrivals, 1u);
}

TEST_F(ChurnMetrics, ChurnTxRxClassification) {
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
  /* SEEKING_BLOCKS_RESPONSE 60 + PING_BLOCK 30 + CLOSEST_NODES 70 +
     CLOSEST_NODES_PROGRESS 70 + MEASURE_NODES 70 = 300. */
  EXPECT_EQ(metrics_->churn.stats.bg_rx_bytes, 300u);
}

TEST_F(ChurnMetrics, ChurnStoreLifecycleCompleted) {
  topology_metrics_churn_store_open(metrics_, 55, block_hash, 3, 2, 100);
  ASSERT_EQ(metrics_->churn.stats.store_ops_started, 1u);
  ASSERT_EQ(metrics_->churn.store_ring_count, 1u);
  size_t record_slot =
      (metrics_->churn.store_ring_count - 1) % CHURN_STORE_RING_CAPACITY;
  const churn_store_record_t& record =
      metrics_->churn.store_ring[record_slot];
  EXPECT_EQ(record.reason, CHURN_STORE_OPEN);
  EXPECT_EQ(record.replicas_needed, 3u);
  EXPECT_EQ(record.hops_sent, 2u);
  EXPECT_EQ(memcmp(record.hash_prefix, block_hash, 8), 0);

  topology_metrics_churn_store_ack(metrics_, 55, 1, 2);
  EXPECT_EQ(record.accepted_count, 1u);
  EXPECT_EQ(record.replicas_remaining, 2u);
  topology_metrics_churn_store_ack(metrics_, 55, 0, 1);
  EXPECT_EQ(record.decline_count, 1u);
  EXPECT_EQ(record.replicas_remaining, 1u);
  topology_metrics_churn_store_ack(metrics_, 55, 1, 0);
  EXPECT_EQ(record.accepted_count, 2u);
  EXPECT_EQ(record.replicas_remaining, 0u);

  /* Re-open with the same message id while open is a no-op. */
  size_t record_count_before = metrics_->churn.store_ring_count;
  topology_metrics_churn_store_open(metrics_, 55, block_hash, 3, 2, 200);
  EXPECT_EQ(metrics_->churn.store_ring_count, record_count_before);

  topology_metrics_churn_store_close(metrics_, 55, CHURN_STORE_COMPLETED);
  EXPECT_EQ(record.reason, CHURN_STORE_COMPLETED);
  EXPECT_EQ(metrics_->churn.stats.store_ops_zero_acks, 0u);

  /* Close on a closed/unknown record is a no-op. */
  topology_metrics_churn_store_close(metrics_, 55, CHURN_STORE_TIMEOUT);
  EXPECT_EQ(record.reason, CHURN_STORE_COMPLETED);
  topology_metrics_churn_store_close(metrics_, 999, CHURN_STORE_TIMEOUT);
}

TEST_F(ChurnMetrics, ChurnStoreZeroAckCounter) {
  topology_metrics_churn_store_open(metrics_, 71, block_hash, 2, 1, 100);
  topology_metrics_churn_store_close(metrics_, 71, CHURN_STORE_TIMEOUT);
  EXPECT_EQ(metrics_->churn.stats.store_ops_zero_acks, 1u);

  topology_metrics_churn_store_open(metrics_, 72, block_hash, 2, 1, 100);
  topology_metrics_churn_store_ack(metrics_, 72, 1, 1);
  topology_metrics_churn_store_close(metrics_, 72, CHURN_STORE_COMPLETED);
  EXPECT_EQ(metrics_->churn.stats.store_ops_zero_acks, 1u);

  /* Aborted stores never count toward zero-acks. */
  topology_metrics_churn_store_open(metrics_, 73, block_hash, 2, 0, 100);
  topology_metrics_churn_store_close(metrics_, 73, CHURN_STORE_ABORTED_NO_DATA);
  EXPECT_EQ(metrics_->churn.stats.store_ops_zero_acks, 1u);
}

TEST_F(ChurnMetrics, ChurnStoreRingOverwritesOldest) {
  for (uint64_t lookup_index = 1;
       lookup_index <= CHURN_STORE_RING_CAPACITY + 3; lookup_index++) {
    topology_metrics_churn_store_open(metrics_, lookup_index, block_hash, 1, 0,
                                      lookup_index);
    topology_metrics_churn_store_close(metrics_, lookup_index,
                                       CHURN_STORE_COMPLETED);
  }
  EXPECT_EQ(metrics_->churn.store_ring_count, CHURN_STORE_RING_CAPACITY + 3);
  EXPECT_EQ(metrics_->churn.stats.store_ops_started,
            CHURN_STORE_RING_CAPACITY + 3);
  const churn_store_record_t& newest =
      metrics_->churn
          .store_ring[(CHURN_STORE_RING_CAPACITY + 3 - 1) %
                      CHURN_STORE_RING_CAPACITY];
  EXPECT_EQ(newest.message_id, CHURN_STORE_RING_CAPACITY + 3);
  EXPECT_EQ(newest.reason, CHURN_STORE_COMPLETED);
}

}  // namespace
