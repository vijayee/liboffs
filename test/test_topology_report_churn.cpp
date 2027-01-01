//
// Created by victor on 12/31/25.
//

#include <gtest/gtest.h>
#include <string.h>
#include <stdlib.h>
extern "C" {
#include "../src/Network/topology_report.h"
}

namespace {

/* The decoder takes a caller-zeroed metrics struct and hands back
   ownership of its decoded peer snapshots (same contract the offs-metrics
   server uses; ring entries are never decoded), so each test frees what
   was decoded after asserting. */
void discard_decoded_arrays(topology_metrics_t* metrics) {
  free(metrics->peer_snapshots);
}

TEST(TopologyReport, ChurnCountersRoundTrip) {
  topology_metrics_t* source = topology_metrics_create(NULL);
  ASSERT_NE(source, nullptr);
  source->churn.stats.find_requested = 7;
  source->churn.stats.find_hops_forwarded = 19;
  source->churn.stats.duplicate_query_arrivals = 3;
  source->churn.stats.not_found_notifies = 4;
  source->churn.stats.ttl_expiries = 5;
  source->churn.stats.block_reply_events = 6;
  source->churn.stats.block_reply_bytes = 600;
  source->churn.stats.store_requests = 8;
  source->churn.stats.store_acks = 9;
  source->churn.stats.store_ops_started = 21;
  source->churn.stats.store_ops_zero_acks = 6;
  /* Phase 0 slice 3: route-choice + ring-lifecycle counters. */
  source->churn.stats.route_sel_ring = 7;
  source->churn.stats.route_rej_weight = 13;
  source->churn.stats.ring_admissions_unmeasured = 29;
  source->churn.stats.ring_insert_dropped_full = 4;
  source->churn.stats.closest_cache_short_circuit = 17;
  source->churn.stats.found_dup_relays_dropped = 6;
  source->churn.stats.find_cancels_sent = 2;
  source->churn.stats.find_cancels_relayed = 5;
  source->churn.stats.ring_rebins = 12;
  source->churn.stats.seeks_sent = 10;
  source->churn.stats.seek_offers_rx = 12;
  source->churn.stats.rank_sends = 14;
  source->churn.stats.ping_block_rx = 16;
  source->churn.stats.closest_nodes_rx = 18;
  source->churn.stats.bg_rx_bytes = 88881;
  source->churn.stats.bg_tx_bytes = 4222;
  source->churn.stats.dup_lru_count = 11;

  node_id_t reporter;
  memset(&reporter, 0, sizeof(reporter));
  cbor_item_t* report = topology_report_encode(&reporter, 1234567, source);
  ASSERT_NE(report, nullptr);

  topology_metrics_t decoded;
  memset(&decoded, 0, sizeof(decoded));
  node_id_t decoded_reporter;
  memset(&decoded_reporter, 0, sizeof(decoded_reporter));
  uint64_t decoded_timestamp = 0;
  ASSERT_EQ(
    topology_report_decode(report, &decoded_reporter, &decoded_timestamp,
                           &decoded),
    0);
  EXPECT_EQ(decoded_timestamp, 1234567u);
  EXPECT_EQ(decoded.churn.stats.find_requested, 7u);
  EXPECT_EQ(decoded.churn.stats.find_hops_forwarded, 19u);
  EXPECT_EQ(decoded.churn.stats.duplicate_query_arrivals, 3u);
  EXPECT_EQ(decoded.churn.stats.not_found_notifies, 4u);
  EXPECT_EQ(decoded.churn.stats.ttl_expiries, 5u);
  EXPECT_EQ(decoded.churn.stats.block_reply_events, 6u);
  EXPECT_EQ(decoded.churn.stats.block_reply_bytes, 600u);
  EXPECT_EQ(decoded.churn.stats.store_requests, 8u);
  EXPECT_EQ(decoded.churn.stats.store_acks, 9u);
  EXPECT_EQ(decoded.churn.stats.store_ops_started, 21u);
  EXPECT_EQ(decoded.churn.stats.store_ops_zero_acks, 6u);
  EXPECT_EQ(decoded.churn.stats.route_sel_ring, 7u);
  EXPECT_EQ(decoded.churn.stats.route_rej_weight, 13u);
  EXPECT_EQ(decoded.churn.stats.ring_admissions_unmeasured, 29u);
  EXPECT_EQ(decoded.churn.stats.ring_insert_dropped_full, 4u);
  EXPECT_EQ(decoded.churn.stats.closest_cache_short_circuit, 17u);
  EXPECT_EQ(decoded.churn.stats.found_dup_relays_dropped, 6u);
  EXPECT_EQ(decoded.churn.stats.find_cancels_sent, 2u);
  EXPECT_EQ(decoded.churn.stats.find_cancels_relayed, 5u);
  EXPECT_EQ(decoded.churn.stats.ring_rebins, 12u);
  EXPECT_EQ(decoded.churn.stats.seeks_sent, 10u);
  EXPECT_EQ(decoded.churn.stats.seek_offers_rx, 12u);
  EXPECT_EQ(decoded.churn.stats.rank_sends, 14u);
  EXPECT_EQ(decoded.churn.stats.ping_block_rx, 16u);
  EXPECT_EQ(decoded.churn.stats.closest_nodes_rx, 18u);
  EXPECT_EQ(decoded.churn.stats.bg_rx_bytes, 88881u);
  EXPECT_EQ(decoded.churn.stats.bg_tx_bytes, 4222u);
  EXPECT_EQ(decoded.churn.stats.dup_lru_count, 11u);
  discard_decoded_arrays(&decoded);

  cbor_decref(&report);
  topology_metrics_destroy(source);
}

TEST(TopologyReport, ChurnMapIsLastRootPair) {
  topology_metrics_t* source = topology_metrics_create(NULL);
  ASSERT_NE(source, nullptr);
  source->churn.stats.rank_sends = 5;

  node_id_t reporter;
  memset(&reporter, 0, sizeof(reporter));
  cbor_item_t* report = topology_report_encode(&reporter, 9, source);
  ASSERT_NE(report, nullptr);

  /* Append-only wire contract: the "churn" pair must come last in the
     root map so older consumers that read positionally stay intact. */
  size_t root_size = cbor_map_size(report);
  struct cbor_pair* pairs = cbor_map_handle(report);
  const char* last_key = (const char*)cbor_string_handle(pairs[root_size - 1].key);
  EXPECT_EQ(root_size, 12u);
  EXPECT_EQ(cbor_string_length(pairs[root_size - 1].key), 5u);
  EXPECT_TRUE(last_key != nullptr && strncmp(last_key, "churn", 5) == 0);

  cbor_decref(&report);
  topology_metrics_destroy(source);
}

TEST(TopologyReport, ChurnReportKeepsPeerArrayRoundTrip) {
  topology_metrics_t* source = topology_metrics_create(NULL);
  ASSERT_NE(source, nullptr);
  source->churn.stats.store_acks = 2;
  peer_metrics_snapshot_t peer;
  memset(&peer, 0, sizeof(peer));
  peer.connected = true;
  peer.hebbian_weight = 0.5f;
  topology_metrics_update_peers(source, &peer, 1);

  node_id_t reporter;
  memset(&reporter, 0, sizeof(reporter));
  cbor_item_t* report = topology_report_encode(&reporter, 77, source);
  ASSERT_NE(report, nullptr);

  topology_metrics_t decoded;
  memset(&decoded, 0, sizeof(decoded));
  node_id_t decoded_reporter;
  memset(&decoded_reporter, 0, sizeof(decoded_reporter));
  uint64_t decoded_timestamp = 0;
  ASSERT_EQ(
    topology_report_decode(report, &decoded_reporter, &decoded_timestamp,
                           &decoded),
    0);
  EXPECT_EQ(decoded_timestamp, 77u);
  EXPECT_EQ(decoded.churn.stats.store_acks, 2u);
  ASSERT_EQ(decoded.peer_snapshot_count, 1u);
  EXPECT_TRUE(decoded.peer_snapshots != nullptr);
  EXPECT_EQ(decoded.peer_snapshots[0].connected, true);
  EXPECT_FLOAT_EQ(decoded.peer_snapshots[0].hebbian_weight, 0.5f);
  discard_decoded_arrays(&decoded);

  cbor_decref(&report);
  topology_metrics_destroy(source);
}

TEST(TopologyReport, ChurnDecodeSkipsUnknownSubkeysAndNonuint) {
  cbor_item_t* root = cbor_new_definite_map(1);
  cbor_item_t* churn_map = cbor_new_definite_map(3);
  cbor_map_add(churn_map, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("mystery_future_counter")),
    .value = cbor_move(cbor_build_uint64(55))});
  cbor_map_add(churn_map, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("store_acks")),
    .value = cbor_move(cbor_build_float8(1.5))});
  cbor_map_add(churn_map, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("seeks_sent")),
    .value = cbor_move(cbor_build_uint64(3))});
  cbor_map_add(root, (struct cbor_pair){
    .key = cbor_move(cbor_build_string("churn")),
    .value = cbor_move(churn_map)});

  node_id_t reporter;
  memset(&reporter, 0, sizeof(reporter));
  topology_metrics_t decoded;
  memset(&decoded, 0, sizeof(decoded));
  uint64_t decoded_timestamp = 0;
  ASSERT_EQ(topology_report_decode(root, &reporter, &decoded_timestamp,
                                   &decoded),
            0);
  /* Unknown future subkey is skipped (no crash, no writes); non-unsigned
     value reads as 0; well-formed counter still lands. */
  EXPECT_EQ(decoded.churn.stats.store_acks, 0u);
  EXPECT_EQ(decoded.churn.stats.seeks_sent, 3u);
  discard_decoded_arrays(&decoded);

  cbor_decref(&root);
}

}  // namespace
