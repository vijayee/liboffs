#include <gtest/gtest.h>
#include <cstring>
#include <cstdlib>
#include <string>
extern "C" {
#include "../src/ClientAPI/health_handler.h"
#include "../src/BlockCache/block_cache.h"
#include "../src/Scheduler/scheduler.h"
#include "../src/Configuration/config.h"
#include "../src/Timer/timer_actor.h"
#include "../src/Network/topology_metrics.h"
#include "../src/Network/authority.h"
#include "../src/Network/network.h"
#include "../src/Platform/platform_time.h"
}

TEST(HealthHandler, CollectNullContext) {
  health_data_t data = health_data_collect(NULL);
  EXPECT_STREQ(data.status, "unknown");
  EXPECT_EQ(data.uptime_seconds, 0u);
  EXPECT_EQ(data.node_id_str[0], '\0');
  EXPECT_EQ(data.peer_count, 0u);
  EXPECT_EQ(data.total_connections, 0u);
  EXPECT_EQ(data.avg_hebbian_weight, 0.0f);
}

TEST(HealthHandler, CollectNullFields) {
  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  health_data_t data = health_data_collect(&ctx);
  EXPECT_STREQ(data.status, "unknown");
}

TEST(HealthHandler, CollectRunningStatus) {
  uint8_t running = 1;
  uint8_t draining = 0;
  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.running = &running;
  ctx.draining = &draining;

  health_data_t data = health_data_collect(&ctx);
  EXPECT_STREQ(data.status, "running");
}

TEST(HealthHandler, CollectDrainingStatus) {
  uint8_t running = 0;
  uint8_t draining = 1;
  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.running = &running;
  ctx.draining = &draining;

  health_data_t data = health_data_collect(&ctx);
  EXPECT_STREQ(data.status, "draining");
}

TEST(HealthHandler, CollectStoppedStatus) {
  uint8_t running = 0;
  uint8_t draining = 0;
  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.running = &running;
  ctx.draining = &draining;

  health_data_t data = health_data_collect(&ctx);
  EXPECT_STREQ(data.status, "stopped");
}

TEST(HealthHandler, CollectUptime) {
  uint64_t now_ns = platform_monotonic_ns();
  uint64_t past_ms = (uint64_t)(now_ns / 1000000ULL) - 5000;

  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.start_time_ms = &past_ms;

  health_data_t data = health_data_collect(&ctx);
  EXPECT_GE(data.uptime_seconds, 5u);
  EXPECT_LE(data.uptime_seconds, 6u);
}

TEST(HealthHandler, CollectNodeId) {
  node_id_t node;
  memset(&node, 0, sizeof(node));
  strncpy(node.str, "test-node-123", sizeof(node.str) - 1);

  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.node_id = &node;

  health_data_t data = health_data_collect(&ctx);
  EXPECT_STREQ(data.node_id_str, "test-node-123");
}

TEST(HealthHandler, CollectTopologyMetrics) {
  scheduler_pool_t* pool = scheduler_pool_create(1);
  ASSERT_NE(pool, nullptr);
  scheduler_pool_start(pool);

  timer_actor_t* timer = timer_actor_create(pool);
  ASSERT_NE(timer, nullptr);

  config_t config = config_default();
  authority_t* authority = authority_create(&config);
  ASSERT_NE(authority, nullptr);

  block_cache_t* bc = block_cache_create(config, (char*)"test_health_topo_bc",
      standard, timer, pool, NULL, 1024 * 1024);
  ASSERT_NE(bc, nullptr);

  /* The topology aggregates are read through a network-actor round-trip
     (the peer/ring update paths run on that actor thread, and the struct
     has no locks of its own), so the fixture must drive values through a
     real network's own topology_metrics back-pointer. */
  network_t* network = network_create(authority, bc, timer, pool, &config);
  if (network == nullptr || network->topology_metrics == nullptr) {
    if (network != nullptr) network_destroy(network);
    block_cache_destroy(bc);
    timer_actor_destroy(timer);
    authority_destroy(authority);
    scheduler_pool_wait_for_idle(pool);
    scheduler_pool_stop(pool);
    scheduler_pool_destroy(pool);
    GTEST_SKIP() << "network init failed";
  }

  /* Fixture setup runs before any request is queued (single test thread;
     wait_for_idle proves no dispatch is in flight), so the direct writes
     below are owner-side, not a cross-actor access. */
  scheduler_pool_wait_for_idle(pool);
  topology_metrics_t* metrics = network->topology_metrics;
  metrics->peer_snapshot_count = 3;
  metrics->total_connections = 7;
  metrics->avg_hebbian_weight = 0.75f;
  metrics->total_rate_limit_accepted[0] = 100;
  metrics->total_rate_limit_rejected[0] = 5;
  metrics->total_rpc_calls[0] = 42;
  metrics->churn.stats.find_requested = 5;
  metrics->churn.stats.bg_rx_bytes = 700;
  metrics->churn.stats.store_ops_started = 4;
  metrics->churn.stats.store_ops_zero_acks = 2;
  metrics->churn.stats.route_sel_ring = 6;
  metrics->churn.stats.ring_admissions_unmeasured = 3;
  metrics->churn.stats.found_dup_relays_dropped = 8;
  metrics->churn.stats.find_cancels_sent = 2;
  metrics->churn.stats.find_cancels_relayed = 3;
  metrics->churn.stats.ring_rebins = 4;

  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.topology_metrics = metrics;

  health_data_t data = health_data_collect(&ctx);
  EXPECT_EQ(data.peer_count, 3u);
  EXPECT_EQ(data.total_connections, 7u);
  EXPECT_FLOAT_EQ(data.avg_hebbian_weight, 0.75f);
  EXPECT_EQ(data.rate_limit_accepted[0], 100u);
  EXPECT_EQ(data.rate_limit_rejected[0], 5u);
  EXPECT_EQ(data.total_rpc_calls[0], 42u);
  ASSERT_EQ(data.churn.find_requested, 5u);
  ASSERT_EQ(data.churn.bg_rx_bytes, 700u);
  ASSERT_EQ(data.churn.store_ops_started, 4u);
  ASSERT_EQ(data.churn.store_ops_zero_acks, 2u);
  ASSERT_EQ(data.churn.route_sel_ring, 6u);
  ASSERT_EQ(data.churn.ring_admissions_unmeasured, 3u);
  ASSERT_EQ(data.churn.found_dup_relays_dropped, 8u);
  ASSERT_EQ(data.churn.find_cancels_sent, 2u);
  ASSERT_EQ(data.churn.find_cancels_relayed, 3u);
  ASSERT_EQ(data.churn.ring_rebins, 4u);
  ASSERT_EQ(data.has_churn, 1u);

  network_destroy(network);
  block_cache_destroy(bc);
  timer_actor_destroy(timer);
  authority_destroy(authority);
  scheduler_pool_wait_for_idle(pool);
  scheduler_pool_stop(pool);
  scheduler_pool_destroy(pool);
}

TEST(HealthHandler, CollectBlockCacheStats) {
  scheduler_pool_t* pool = scheduler_pool_create(1);
  ASSERT_NE(pool, nullptr);
  scheduler_pool_start(pool);

  timer_actor_t* timer = timer_actor_create(pool);
  ASSERT_NE(timer, nullptr);

  config_t config = config_default();
  block_cache_t* bc = block_cache_create(config, (char*)"test_health_bc",
      standard, timer, pool, NULL, 1024 * 1024);
  ASSERT_NE(bc, nullptr);

  health_context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.block_cache = bc;

  health_data_t data = health_data_collect(&ctx);
  EXPECT_EQ(data.block_cache_max_bytes, 1024u * 1024u);
  EXPECT_EQ(data.block_cache_current_bytes, 0u);
  EXPECT_EQ(data.block_cache_block_count, 0u);

  block_cache_destroy(bc);
  timer_actor_destroy(timer);
  scheduler_pool_wait_for_idle(pool);
  scheduler_pool_stop(pool);
  scheduler_pool_destroy(pool);
}

TEST(HealthHandler, ToJsonProducesValidOutput) {
  health_data_t data;
  memset(&data, 0, sizeof(data));
  data.status = "running";
  data.uptime_seconds = 3600;
  data.peer_count = 5;
  data.total_connections = 10;

  cJSON* json = health_data_to_json(&data);
  ASSERT_NE(json, nullptr);
  char* json_str = cJSON_PrintUnformatted(json);
  cJSON_Delete(json);
  ASSERT_NE(json_str, nullptr);

  EXPECT_NE(strstr(json_str, "\"status\":\"running\""), nullptr);
  EXPECT_NE(strstr(json_str, "\"uptime_seconds\":3600"), nullptr);
  EXPECT_NE(strstr(json_str, "\"peer_count\":5"), nullptr);
  EXPECT_NE(strstr(json_str, "\"total_connections\":10"), nullptr);
  free(json_str);
}

TEST(HealthHandler, ToJsonIncludesRpcCalls) {
  health_data_t data;
  memset(&data, 0, sizeof(data));
  data.status = "running";
  data.total_rpc_calls[0] = 99;

  cJSON* json = health_data_to_json(&data);
  ASSERT_NE(json, nullptr);
  char* json_str = cJSON_PrintUnformatted(json);
  cJSON_Delete(json);
  ASSERT_NE(json_str, nullptr);

  EXPECT_NE(strstr(json_str, "\"name\":\"ping\""), nullptr);
  EXPECT_NE(strstr(json_str, "\"count\":99"), nullptr);
  free(json_str);
}

TEST(HealthHandler, ToJsonIncludesChurnBlock) {
  health_data_t data;
  memset(&data, 0, sizeof(data));
  data.has_churn = 1;
  data.churn.find_requested = 3;
  data.churn.duplicate_query_arrivals = 2;
  data.churn.bg_rx_bytes = 1234;
  data.churn.store_ops_started = 4;
  data.churn.store_ops_zero_acks = 2;
  data.churn.found_dup_relays_dropped = 5;
  data.churn.find_cancels_sent = 1;
  data.churn.find_cancels_relayed = 4;
  data.churn.ring_rebins = 9;
  data.churn_ring_count = 1;
  data.store_ring_count = 1;
  data.store_ring[0].message_id = 0x22;
  memset(data.store_ring[0].hash_prefix, 0xCC, 8);
  data.store_ring[0].replicas_needed = 3;
  data.store_ring[0].hops_sent = 2;
  data.store_ring[0].accepted_count = 2;
  data.store_ring[0].decline_count = 1;
  data.store_ring[0].replicas_remaining = 0;
  data.store_ring[0].start_time_ms = 1111;
  data.store_ring[0].finalize_time_ms = 2222;
  data.store_ring[0].reason = CHURN_STORE_COMPLETED;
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
  char* printed = cJSON_PrintUnformatted(json);
  std::string text = (printed != nullptr) ? printed : "";
  free(printed);
  cJSON_Delete(json);

  EXPECT_NE(text.find("\"find_requested\":3"), std::string::npos);
  /* lookups must be nested INSIDE the churn object (not at the root). */
  EXPECT_NE(text.find("\"lookups\""), std::string::npos);
  EXPECT_GT(text.find("\"lookups\""), text.find("\"churn\":{"));
  EXPECT_NE(text.find("\"origin\":\"a0a0a0a0a0a0a0a0\""), std::string::npos);
  EXPECT_NE(text.find("\"hash\":\"bbbbbbbb\""), std::string::npos);
  EXPECT_NE(text.find("\"reason\":\"FOUND\""), std::string::npos);
  EXPECT_NE(text.find("\"hops_forwarded\":2"), std::string::npos);
  EXPECT_NE(text.find("\"start_time_ms\":5678"), std::string::npos);

  /* Store lifecycle: counter keys plus the store record render. */
  EXPECT_NE(text.find("\"store_ops_started\":4"), std::string::npos);
  EXPECT_NE(text.find("\"store_ops_zero_acks\":2"), std::string::npos);
  EXPECT_NE(text.find("\"found_dup_relays_dropped\":5"), std::string::npos);
  EXPECT_NE(text.find("\"find_cancels_sent\":1"), std::string::npos);
  EXPECT_NE(text.find("\"find_cancels_relayed\":4"), std::string::npos);
  EXPECT_NE(text.find("\"ring_rebins\":9"), std::string::npos);
  EXPECT_NE(text.find("\"store_ops\""), std::string::npos);
  EXPECT_GT(text.find("\"store_ops\""), text.find("\"lookups\""));
  EXPECT_NE(text.find("\"message_id\":\"00000022\""), std::string::npos);
  EXPECT_NE(text.find("\"hash\":\"cccccccc\""), std::string::npos);
  EXPECT_NE(text.find("\"replicas_needed\":3"), std::string::npos);
  EXPECT_NE(text.find("\"hops_sent\":2"), std::string::npos);
  EXPECT_NE(text.find("\"accepted_count\":2"), std::string::npos);
  EXPECT_NE(text.find("\"decline_count\":1"), std::string::npos);
  EXPECT_NE(text.find("\"replicas_remaining\":0"), std::string::npos);
  EXPECT_NE(text.find("\"finalize_time_ms\":2222"), std::string::npos);
  EXPECT_NE(text.find("\"reason\":\"COMPLETED\""), std::string::npos);

  /* Without the flag the record arrays are absent, counters present. */
  cJSON* no_ring = health_data_to_json_ex(&data, 0);
  ASSERT_NE(no_ring, nullptr);
  printed = cJSON_PrintUnformatted(no_ring);
  std::string no_ring_text = (printed != nullptr) ? printed : "";
  free(printed);
  cJSON_Delete(no_ring);
  EXPECT_NE(no_ring_text.find("\"find_requested\":3"), std::string::npos);
  EXPECT_NE(no_ring_text.find("\"store_ops_started\":4"), std::string::npos);
  EXPECT_EQ(no_ring_text.find("\"lookups\""), std::string::npos);
  EXPECT_EQ(no_ring_text.find("\"store_ops\""), std::string::npos);
}

TEST(HealthHandler, ToJsonSkipsZeroRpcCalls) {
  health_data_t data;
  memset(&data, 0, sizeof(data));
  data.status = "running";

  cJSON* json = health_data_to_json(&data);
  ASSERT_NE(json, nullptr);
  char* json_str = cJSON_PrintUnformatted(json);
  cJSON_Delete(json);
  ASSERT_NE(json_str, nullptr);

  EXPECT_NE(strstr(json_str, "\"rpc_calls\":[]"), nullptr);
  free(json_str);
}
