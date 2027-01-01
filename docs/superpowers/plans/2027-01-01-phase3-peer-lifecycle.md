# Phase 3 — peer-state lifecycle (SELF_INFLICTED_CHURN.md §8, OFFS-285)

> **For agentic workers:** REQUIRED SUB-SKILL: superpowers:subagent-driven-development or executing-plans. Checkbox tracking.

**Goal:** Fresh, truthful ring membership: unknown latency never maps to ring 0 (outermost instead), measured peers re-bin on fresh measurements, disconnected peers leave the rings (dormant `ring_set_erase` wired), failure/success recording goes live (dormant `net_node_record_fail` wired; `store_block`'s consecutive_fails gate becomes real), full-ring replacement activates via the dormant Meridian helpers, and the ring-full `net_node_t` leaks close (OFFS-262).

**Unit rule:** ring sets bin on **microseconds** (`ring_set_get_ring_index(latency_us)`); `net_node_t.latency_ms` is ms — every re-bin converts `ms*1000`. Ping RTT is ms.

**Locked APIs:** `ring_set_rebin(set, const node_id_t*, float latency_ms)`, `network_cache_pending_prune_query` (from Phase 2), no renames of existing helpers.

---

### Task A: truthful placement + replacement + leak fixes

**Files:** `src/Network/ring_set.{h,c}`, `src/Network/network.c`, `src/Network/authority.c` (leak only), test fixtures; closes OFFS-262.

- [x] `ring_set_get_ring_index`: `latency_us <= 0` → `ring_count - 1` (OUTERMOST; comment §3.1 — unknown measurement is worst-case, never best). Verify clamping keeps other indices unchanged.
- [x] `ring_set_insert` replacement fallback: after primary+secondary fail → `if (ring_set_eligible_for_replacement(set, index))` → `ring_set_promote_secondary(set, index)` → retry `ring_insert_secondary` (the promote freed a secondary slot). One comment (§3.2 replacement live; bounded by the eligibility predicate).
- [x] Salutation site (`network_handle_salutation` ~2693-2723): add existing-entry guard (`ring_set_find_by_id` first → update + return, mirroring network_add_node_to_ring); on insert failure `net_node_destroy` the created node. Same for find-node (~5093-5123) and relay-admitted (~8522-8547). authority.c:998/1189: destroy-on-failure too (component has no churn counters — destroy only).
- [x] Update the slice-3 "full-ring insert leak" comments (now fixed) + `ring_insert_dropped_full` counter stays.
- [x] Tests: test_network.cpp ring bins update (latency 0 → outermost index), replacement-fallback test (primary full + non-rendezvous secondary → eligible → promotes). E2E suite pass.
- [x] Commit: `feat(ring): unmeasured peers bin outermost + live full-ring replacement (Phase 3 §3.1/§3.2)` ← **6b06c4a**

### Task B: re-bin on measurement + disconnect erase + failure recording

**Files:** `src/Network/ring_set.{h,c}`, `src/Network/network.c`, `src/Network/net_node.{h,c}` (if needed).

- [x] `ring_set_rebin(ring_set_t*, const node_id_t* id, float latency_ms)`: find across rings; missing → no-op (caller decides insertion); present → EWMA update via `net_node_update_latency` (net_node.c:199) then new index = get_ring_index(latency_after*1000); if the index differs → current-ring `ring_erase` + push into the new ring (primary else secondary; on full → secondary; on full → leave in old ring + no-op, logged once). Returns the new ring index (or current on no-op) for logging.
- [x] Hook the three measurement sites: ping-response (~2788-2798, ms: rebin id+rtt_ms), closest-nodes response samples (~4679-4692, per id), measure-nodes response (~4796-4803, per id). All network-actor single-threaded.
- [x] Disconnect: `NETWORK_QUIC_DISCONNECTED` teardown (:8167-8172) — after conn_mgr removal: `net_node_t* leaving = ring_set_find_by_id(...); ring_set_erase(network->rings, &peer->remote_node_id); if (leaving) net_node_destroy(leaving);` (erase does not destroy). Same in `_network_handle_peer_remove` (:270-274). CAREFUL: ring membership may outlive a flaky connection — the design intent (§3.3 "Remove or demote") is REMOVE for now (re-discovery re-inserts via gossip/salutation); comment the demote alternative.
- [x] record_fail wiring: `network_verify_and_penalize_bad_block` fail branch (:4145-4149 region → net_node_record_fail on the found ring node, next to bad_blocks_received++); store-block replicate-forward + exhale-forward unchecked send failures (:6243-6247, :6370-6374 → on send_result != 0 → net_node_record_fail(next_hops[hop])). record_success already fires on the success paths (2710/3033/3045/3091/4991/5039) — leave.
- [x] Latency-cache expiry: call `latency_cache_evict_expired(&network->latency_cache, now_ms)` in the 1s `NETWORK_REQUEST_TIMEOUT_TICK` (read latency_cache.h for the interval semantics; guard exists).
- [x] Tests: re-bin unit (insert at 0-latency → outermost; rebin 1ms → index 0; erase on disconnect semantic), fail-record affects the store filter (insert node, record_fail x3 → store_block_execute skips it). E2E suite pass.
- [x] Commit: `feat(ring): measurement re-binning, disconnect erasure, failure recording live (Phase 3 §3.3/§3.4)` ← **376ef3c**

### Task C: §9 test 7 + close-out

- [x] §9 test 7 regression: unit — "unknown/stale peer: not classified innermost, re-binned on measurement, removed/replaced after failure" as one test in test_peer_state.cpp (or test_network.cpp): insert unmeasured → find in outermost; re-bin with 1000us → ring 0; record_fail(3) → store_block_execute rejects; ring_set_erase → absent. E2E (optional): CTRL_RING membership drops after peer remove. ← `StoreBlockTest.UnknownStalePeerLifecycle` (test/test_network.cpp); the optional e2e CTRL_RING leg was dropped — the disconnect teardown is actor-driven and too heavy for the unit harness, and the erase call sites are already exercised by `RingSetTest.Erase` + this lifecycle test.
- [x] de-wonk sweep on touched files (TODO zero), valgrind on ring suites + one e2e, full unit suite.
- [x] docs commit (`docs: phase 3 peer-lifecycle implementation plan`) ← see below; harmony close/push/submodule bump stay with the controller.

**Self-review (Task C close-out, 2027-01-01)**

- Touched-file sweep (`git diff 6b06c4a^..HEAD --name-only`): TODO/FIXME/HACK/XXX grep = 0 across all 13 files; no debugging logs added in A+B+C (every added line that emits is a churn-counter increment, a record_fail/record_success, or an erase/destroy call). The only untracked dir (`store_block_decline_dispatch_bc/`) is build debris, not committed.
- Counter surfaces consistent after Task B's `ring_rebins`: CTRL wire = 28 `%llu` placeholders ↔ 28 emitter args ↔ test_rpc_integration parser cases 0..27 (`ring_rebins` = 27, same order); topology report = 34 keys ↔ 34 value pointers ↔ 34 `_decode_churn_map` strncmp arms; health JSON adds `ring_rebins`. Round-trip coverage in test_topology_report_churn/test_health_handler.
- §9 test 7 shape: one lifecycle test through public helpers only — unmeasured insert → outermost (not ring 0), pre-gate forwardability, 1 ms re-bin → ring 0, 3x record_fail → store_block forward scan yields 0 hops, erase → `find_by_id == NULL`, re-insert of a replacement id → outermost with fresh counters and restored forwardability.
- No demote path added (deliberate: §3.3 comment records REMOVE as the current design and the demote alternative).

**Order:** A → B → C, each with its own review.
