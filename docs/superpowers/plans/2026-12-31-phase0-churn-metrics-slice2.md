# Phase 0 churn metrics slice 2 — StoreBlock verified-holder instruments

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax.

**Goal:** Instrument the StoreBlock false-commitment P0 (audit §2/SELF_INFLICTED_CHURN.md): per-store lifecycle records on the origin showing replicas needed, hops sent, acks/declines received, and WHY the store finalized (ack-complete / timeout / no-hops / aborted) — observational only.

**Architecture:** Mirror slice 1's pattern exactly: a second flat ring (`churn_store_record_t`, 32 entries) + two new counters inside `topology_metrics_t.churn`, keyed by `message_id`; hooks at the store_carry origin fan-out, the ack-aggregation block, and `network_store_pending_finalize` (single funnel for all three finalize exits, extended with a reason). Snapshot/`/health`/CTRL_CHURN/`topology_report` surfaces extend the slice-1 shapes.

**Tech stack / build/test commands:** same as slice 1 (`cmake --build build-gdwarf4 -j$(nproc)`; gtest single-process; valgrind `--leak-check=full --error-exitcode=42`).

**Behavioral invariant:** NO behavior change. The only signature change is `network_store_pending_finalize` gaining a trailing `churn_store_reason_e` parameter (3 call sites, all in network.c).

**Counter semantics (locked):**
- `store_ops_started` — one per origin store fan-out whose pending is tracked (reply_to != NULL), plus one per unreadable-carry abort (record finalized immediately as ABORTED).
- `store_ops_zero_acks` — finalized stores (`COMPLETED`/`TIMEOUT`/`NO_HOPS` reasons only) whose accepted_count == 0. THIS is the false-commitment metric: finalize reports `accepted = accepted_count > 0`, so zero-ack non-aborted stores that reach the sweep with accepted_count == 0 are stores that the finalizer still reports as accepted==0 (kept local) — while accepted_count>0-after-false-ack cases are visible via the per-record accepted_count.
- Record fields: `replicas_needed`, `hops_sent`, `accepted_count`, `decline_count`, `replicas_remaining` (at close), `start_time_ms`, `finalize_time_ms`, `reason`, `has_pending`.

---

### Task 1: store-lifecycle data model + API + unit tests

**Files:**
- Modify: `src/Network/topology_metrics.h` (churn block, after the lookup ring)
- Modify: `src/Network/topology_metrics.c`
- Test: `test/test_churn_metrics.cpp`
- Modify: `test/CMakeLists.txt` — none (test file already registered)

**Step 1: header additions** (after `churn_metrics_t` declaration, before `topology_metrics_t`):

```c
#define CHURN_STORE_RING_CAPACITY 32

typedef enum churn_store_reason_t_e {
  CHURN_STORE_OPEN = 0,        /* in-flight */
  CHURN_STORE_COMPLETED = 1,   /* every forward slot answered (replicas_remaining 0) */
  CHURN_STORE_TIMEOUT = 2,     /* deadline sweep finalized the pending */
  CHURN_STORE_NO_HOPS = 3,     /* next_hop_count == 0 at fan-out; immediate finalize */
  CHURN_STORE_ABORTED_NO_DATA = 4, /* carried bytes unreadable; store never went out */
} churn_store_reason_e;

typedef struct churn_store_record_t {
  uint64_t message_id;
  uint8_t hash_prefix[8];
  uint16_t replicas_needed;
  uint16_t hops_sent;
  uint16_t accepted_count;
  uint16_t decline_count;
  uint16_t replicas_remaining;
  uint64_t start_time_ms;
  uint64_t finalize_time_ms;
  uint8_t reason;              /* churn_store_reason_e; OPEN = in-flight */
} churn_store_record_t;
```

Add to `churn_metrics_t` (after the lookup ring members):

```c
  /* Recent store origins ring: records written at store_ring_count %
     capacity; overwrite is silent. Only pending-tracked (reply_to set)
     origins and unreadable-carry aborts are recorded. */
  churn_store_record_t store_ring[CHURN_STORE_RING_CAPACITY];
  size_t store_ring_count;
```

Add to `churn_metrics_stats_t` (after `store_acks`):

```c
  uint64_t store_ops_started;
  uint64_t store_ops_zero_acks;
```

Add declarations after the lookup-lifecycle declarations:

```c
/* Store lifecycle (origin-side; all on the network actor). */
void topology_metrics_churn_store_open(topology_metrics_t* metrics,
                                       uint64_t message_id,
                                       const uint8_t* block_hash,
                                       uint16_t replicas_needed,
                                       uint16_t hops_sent,
                                       uint64_t now_ms);
void topology_metrics_churn_store_ack(topology_metrics_t* metrics,
                                      uint64_t message_id, uint8_t accepted);
void topology_metrics_churn_store_close(topology_metrics_t* metrics,
                                        uint64_t message_id,
                                        churn_store_reason_e reason);
```

**Step 2: implementation** (append to topology_metrics.c):

```c
/* ---- Phase 0 churn: store lifecycle (observation-only) ---- */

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
                                      uint64_t message_id, uint8_t accepted) {
  if (metrics == NULL) return;
  churn_store_record_t* record = churn_store_find_open_record(
      &metrics->churn, message_id);
  if (record == NULL) return;
  if (accepted) {
    record->accepted_count++;
  } else {
    record->decline_count++;
  }
}

void topology_metrics_churn_store_close(topology_metrics_t* metrics,
                                        uint64_t message_id,
                                        churn_store_reason_e reason) {
  if (metrics == NULL) return;
  /* OPEN is never a valid close. */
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
```

(Record replicas_remaining: set it in the store_ack hook when `replicas_remaining--` happens in the caller — no: the record mirrors the pending's `replicas_remaining`; update it in `..._store_ack` AFTER the caller adjusted the pending? NO — the record does not know the pending's value. Simplest truthful mirror: the ack hook takes the pending's post-decrement value. Change `..._store_ack` signature to add `uint16_t replicas_remaining` — the caller passes `pending->replicas_remaining` after its decrement; record->replicas_remaining = value. Finalize (NO_HOPS/TIMEOUT) doesn't change it. **Adopt: `topology_metrics_churn_store_ack(metrics, message_id, accepted, replicas_remaining_at_origin)`.**)

**Step 3: failing tests first** (TDD): add to test/test_churn_metrics.cpp (inside the namespace, extern "C" include already present):

```cpp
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
  EXPECT_EQ(metrics_->churn.stats.store_ops_started, CHURN_STORE_RING_CAPACITY + 3);
  const churn_store_record_t& newest = metrics_->churn.store_ring[(CHURN_STORE_RING_CAPACITY + 3 - 1) % CHURN_STORE_RING_CAPACITY];
  EXPECT_EQ(newest.message_id, CHURN_STORE_RING_CAPACITY + 3);
  EXPECT_EQ(newest.reason, CHURN_STORE_COMPLETED);
}
```

**Step 4: build + run**
`cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='ChurnMetrics.*'` → all pass.

**Step 5: commit**
```
feat(churn): store lifecycle ring + ack/close API (Phase 0 slice 2)
```

---

### Task 2: network hooks — open at origin fan-out, acks at aggregation, reason at finalize

**Files:**
- Modify: `src/Network/network.c` (+ `network.h` if the finalize signature lives there — it's static in network.c, declared via forward decl at ~782; keep static)
- No other files.

**Hook a — origin fan-out in `network_handle_store_carry_result` (~1286-1401):**
- The unreadable-carry abort branch (~1309-1317): after the branch's own logic (and still on that early-return path), record the abort:
```c
  topology_metrics_churn_store_open(network->topology_metrics,
                                    store_state.message_id, hash->data,
                                    store_state.replicas_needed, 0, now_ts);
  topology_metrics_churn_store_close(network->topology_metrics,
                                     store_state.message_id,
                                     CHURN_STORE_ABORTED_NO_DATA);
```
(read the actual local names first: the state variable, the hash buffer, and the now timestamp; `message_id` is minted at ~1294 BEFORE the abort check — verify ordering; if the id is minted after the abort branch, move the open to just after the mint only when aborting.)
- After the send loop (following the per-hop send accounting where reachable/sent hops are known — mirror the find-forward shape: a `sent_hops` counter incremented next to the existing per-hop `conn_state_send` success accounting if present, else count `next_hop_count`):
```c
  /* Phase 0 churn: open the origin store record (ack/finalize hooks
     correlate by message_id). Only pending-tracked stores are recorded —
     reply_to == NULL stores have no aggregation to observe. */
  if (reply_to != NULL) {
    topology_metrics_churn_store_open(network->topology_metrics,
                                      store_state.message_id, hash->data,
                                      store_state.replicas_needed,
                                      (uint16_t)sent_hop_count, now_ts);
  }
```
(the variable names for the pending reply target, the state, and `now_ts` need to be read at the site; if no per-hop success count exists, use next_hop_count and note it.)

**Hook b — ack aggregation in `network_handle_store_block_response` origin block (~5984-6008):** after the existing accepted/declined accounting:
```c
      topology_metrics_churn_store_ack(network->topology_metrics,
                                       pending->message_id,
                                       response->accepted,
                                       pending->replicas_remaining);
```
(only inside the block where a pending matched; if the block is skipped when no pending, acks for fire-and-forget stores are unrecorded — accepted.)

**Hook c — finalize funnel `network_store_pending_finalize` (~3573-3594):** extend the signature with a trailing `churn_store_reason_e churn_reason` parameter; before the entry removal,:
```c
  topology_metrics_churn_store_close(network->topology_metrics,
                                     pending->message_id, churn_reason);
```
Update the three callers: immediate finalize at ~1394 (`CHURN_STORE_NO_HOPS`), ack-complete at ~6005 (`CHURN_STORE_COMPLETED`), deadline sweep at ~3720 (`CHURN_STORE_TIMEOUT`).

**Step: build + run:**
`cmake --build build-gdwarf4 -j$(nproc) && ./build-gdwarf4/test/testliboffs --gtest_filter='ChurnMetrics.*:WantedList.*:TestWantedList.*:WantedListTimeout.*'` → pass.
`timeout 250 ./build-gdwarf4/test/test_rpc_integration --gtest_filter='RpcIntegrationTest.StoreBlockReplicationChain:RpcIntegrationTest.RecallRoundtripAfterRelayReconnect' > /tmp/s2.log 2>&1` → pass (single run; file output).

**Commit:** `feat(churn): store lifecycle hooks at carry-result, ack aggregation, finalize`

---

### Task 3: surfaces — snapshot, /health, CTRL_CHURN, topology_report

**Files:** `src/Network/network.h` (snapshot struct), `src/Network/network.c` (snapshot copy), `src/ClientAPI/health_handler.{h,c}`, `src/ClientAPI/HTTP/health_routes.c` (none), `src/Network/topology_report.c`, `test/test_node_main.c`, `test/test_rpc_integration.cpp`, `test/test_health_handler.cpp`, `test/test_topology_report_churn.cpp`.

- **Snapshot:** `network_metrics_snapshot_t` gains `churn_store_record_t store_ring[CHURN_STORE_RING_CAPACITY]; size_t store_ring_count;` (the two counters ride the existing `churn.stats` copy — verify `churn_metrics_stats_t` is copied wholesale; the new counters must appear automatically). `_network_handle_metrics_snapshot` copies the ring with the slice-1 chronological-fold pattern.
- **/health:** `health_data_t` gains `size_t store_ring_count; churn_store_record_t store_ring[...];` copied in `health_data_collect`; `health_data_to_json_ex` renders two new counter keys (`store_ops_started`, `store_ops_zero_acks`) in the churn object, and when `include_churn_ring` also a `"store_ops"` array under `churn`: `{message_id_hex(8), hash(8), start_time_ms, finalize_time_ms, replicas_needed, hops_sent, accepted_count, decline_count, replicas_remaining, reason}` with reason labels `OPEN/COMPLETED/TIMEOUT/NO_HOPS/ABORTED` (clamp like the lookup reasons).
- **CTRL_CHURN** (`test_node_main.c` `handle_churn_cmd`): append two counters (fields 10 and 11: store_ops_started, store_ops_zero_acks) and after the lookup records append store records `<msg_id_hex>:<reason_char>:<acks>:<decls>:<need>:<hops>;` (reason chars `O/C/T/H/A`, newest last, OPEN skipped — mirror the lookup-record loop).
- **Parser** (`test_rpc_integration.cpp` `ChurnCounters`/`parse_churn_response` + `handle_churn_cmd` consumers): add `store_ops_started`, `store_ops_zero_acks` fields + a `store_records` vector; extend the field loop to 12.
- **topology_report:** extend `churn_report_encode` (two more keys, map 17→19 pairs, append before dup_lru_count or with it — keep `dup_lru_count` LAST) and `_decode_churn_map` (two more (len, strncmp) branches; verify lengths: `store_ops_started`=16, `store_ops_zero_acks`=18). Extend `test_topology_report_churn.cpp`: set + assert the new counters in `ChurnCountersRoundTrip`.
- **Health test** (`test_health_handler.cpp`): extend `CollectTopologyMetrics` owner-side writes with `store_ops_started = 4` + copy assertions; extend `ToJsonIncludesChurnBlock` with the two keys and a `store_ops` entry.

**Run:**
```
cmake --build build-gdwarf4 -j$(nproc)
./build-gdwarf4/test/testliboffs --gtest_filter='ChurnMetrics.*:HealthHandler.*:TopologyReport.*'
cd build-gdwarf4 && valgrind --leak-check=full --error-exitcode=42 ./test/testliboffs --gtest_filter='ChurnMetrics.*:HealthHandler.*:TopologyReport.*'
```
**Commit:** `feat(churn): store-lifecycle surfaces in snapshot /health CTRL_CHURN + report`

---

### Task 4: close-out

- TODO/TODO-marker grep on touched files (must be zero).
- Full unit suite + one rpc e2e valgrind (`FindBlockTTLExpiry` under `--trace-children`).
- Update the slice-1 plan doc's "Deliberate deviations" section with slice-2 notes:
  - Records only for pending-tracked origin stores (respiration shed-stores — the false-commitment hazard) + explicit ABORTED records; fire-and-forget origins stay covered by the global `store_requests`/`churn_tx` counters because ack aggregation requires no pending.
  - `topology_store_pending_finalize` signature extension is the only API change.
- Commit docs; `H ticket close OFFS-281 "..."`.

## Self-review notes (written into the plan)
- Spec coverage: per-store record with needed/hops/acks/declines/remaining + reason (task 1-2); surfaces (task 3); zero-ack counter = the false-commitment signal; ABORTED records make the unreadable-carry exit visible.
- The `accepted = accepted_count > 0` behavior is NOT changed (spec non-goal); the instrument EXPOSES it.
