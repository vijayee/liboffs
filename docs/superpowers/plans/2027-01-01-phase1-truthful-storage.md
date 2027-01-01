# Phase 1 — truthful storage (SELF_INFLICTED_CHURN.md §8, OFFS-283)

> **For agentic workers:** REQUIRED SUB-SKILL: superpowers:subagent-driven-development or superpowers:executing-plans. Checkbox tracking.

**Goal:** Make StoreBlock commitments truthful: the acceptance reply is emitted only after verified local commitment (verified bytes + completed cache write), the origin always attempts its declared remote replicas independently of local acceptance, and the finalized store result counts DISTINCT verified REMOTE holders — so a local copy is never shed on an unverified or zero-remote claim.

**Architecture:** three coordinated changes, all in the store path:
1. `store_block_execute` gains a trailing `replication_only` flag: the origin's carry-result flow always selects hops instead of returningACCEPTED-early (§1.1/§1.2).
2. The incoming accepted store defers its accept reply to `CACHE_PUT_RESULT` via a small `store_ack_pending` table on `network_t` (keyed by message_id — sub-forwards repeat the parent's id, so dedup on append). Verify failure / absent bytes → immediate DECLINE (reputation path existing); put timeout → silence (origin's deadline sweep then reports actual acks). §1.3.
3. `store_pending_t` records the responding `holder` node ids (dedup via the existing response field) and finalize reports `accepted = distinct_holders > 0`, `replicas = distinct_holders` (the local origin copy is NOT counted — respiration sheds only on verified remote commitments). §1.2/§1.4.

**No wire format change** (accepted=1 now implies verified, strictly safer for old peers; distinct-holder identity rides the existing `holder` field).

**Locked names:** `store_ack_pending` (network_t field), ack table helpers `network_store_ack_pending_append/find/remove/sweep`, `churn_store_record_t.hops_sent` stays.

---

### Task A: origin decoupling + distinct verified holders

**Files:** `src/Network/store_block.{h,c}`, `src/Network/network.{h,c}`, `test/test_network.cpp` (callers), test fixtures.

- [ ] `store_block_execute` += trailing `uint8_t replication_only`; the SHOULD-ACCEPT branch becomes `if (...should_accept && !replication_only) return ACCEPTED;` (one comment: §1.1 decoupling — acceptance and replication are separate decisions; the origin asks for hops even when it accepts). Callers: origin carry-result + any origin-local execute calls = 1; peer handler + tests = 0. Update ALL call sites (grep store_block_execute; test_network.cpp's harness calls pass 0).
- [ ] `network_handle_store_carry_result`: pass replication_only=1. The next_hop_count==0 immediate-finalize branch stays (reports truthfully: no remote).
- [ ] `store_pending_t` += `node_id_t holders[8]; uint8_t holder_count;` (`network.h` + doc comment: DISTINCT verified-accepting holders, deduped by node id; cap 8 with one log_error on overflow).
- [ ] Ack aggregation block (`network_handle_store_block_response`, origin path): on accepted, append `response->holder` via a `_network_store_pending_add_holder` helper (0/new → count++). `network_store_pending_finalize`: result payload `accepted = holder_count > 0`, `replicas = holder_count` (keep accepted_count as raw ack telemetry; one comment mapping to §1.2).
- [ ] REMOVE the local-accept seed (`accepted_count = 1` + `replicas_remaining--` at append) — local copies are not remote commitments; the shed decision keys on holder_count. Verify the ONLY consumer of NETWORK_STORE_BLOCK_RESULT is respiration_actor.c.
- [ ] Regressions: `test_network.cpp` — extend the StoreBlock suite with a pending-semantics unit if the harness allows (the finalize payload assertions); otherwise rely on the e2e churn fixtures. E2E: `StoreBlockReplicationChain` origin CTRL_CHURN store record accepted_count ≥ 1 and zerostore unchanged (chain topology yields remote holders).
- [ ] Commit: `feat(store): origin replication decoupled + distinct verified holders in finalize`

### Task B: verified-commitment acks (deferred to put result)

**Files:** `src/Network/network.{h,c}`; `test/test_network.cpp`.

- [ ] `store_ack_pending_t` (network.h): `message_id`, `block_hash[32]`, `holder` (self), `path[6]/path_len`, `block_fib`, `replicas_remaining` (post-decrement at ack time), `deadline_ms`. Table on network_t (flat array + count/capacity like closest_pending; cap 32) freed in network_destroy.
- [ ] Helpers (network.c, near the store_pending helpers): `append` (dedup by message_id; drop-oldest on full with one log), `find`, `take`, `sweep(now)` — sweep expired → remove WITHOUT reply (silence) + `store_ack_timeout` log (origin deadline handles it).
- [ ] `network_handle_store_block` ACCEPTED branch rework: carried bytes + verification built a block (existing network_verify_and_penalize_bad_block + block_create path): enqueue put with reply_to=&network->actor (existing), then `store_ack_pending_append(...)` with the pre-built response context — DO NOT send the accept reply here anymore. Forwarding/EABF/interest-delivery inside the branch stay as-is (delivery carries bytes; want-fulfillment stays sync). Hebbian strengthen-on-accept moves to the put-result callback (comment: learned only after verified commitment).
- [ ] Absent bytes (announce-only) / verification failure → immediate DECLINE (existing decline builder, `replicas_remaining = 0`) + existing bad-block penalty path stays.
- [ ] `CACHE_PUT_RESULT` case: match `result->hash->data` against the ack table (by hash bytes AND reply context; on match: put NEW/EXISTS → build + send the accept response from the pending context (accepted=1), then remove; put ERROR/FULL → decline + remove). Hash-byte matching collision caveat documented (same-hash concurrent stores).
- [ ] Sweep hook in the 1s `NETWORK_REQUEST_TIMEOUT_TICK`.
- [ ] Regressions: e2e StoreBlockReplicationChain + RecallRoundtripAfterRelayReconnect + a store of corrupted bytes if a unit seam exists (test_network.cpp StoreBlock suite drives handlers with harness peers — verify the new decline path there); full unit suite; single e2e valgrind.
- [ ] Commit: `feat(store): accept replies only after verified cache commitment`

### Task C: respiration gate + §9 regressions 1-3 + close-out

- [x] `respiration_actor.c` NETWORK_STORE_BLOCK_RESULT consumer: gate the CACHE_REMOVE on `result->accepted && result->replicas >= 1` (defense in depth; comment §1.4: a local last copy is never deleted based on an unverified/zero-remote claim).
- [x] §9 test 1 (low-capacity PUT): e2e — StoreBlockReplicationChain asserts the origin's CTRL_CHURN store record accepted_count == actual remote acks (>0) and `zerostore=0`.
- [x] §9 test 2 (failed write/verification): unit — a carried corrupt-bytes store returns a decline response (never accepted) through the handler seam in test_network.cpp.
- [x] §9 test 3 (store-then-delete): assert finalize semantics — 0 distinct holders ⇒ accepted=false ⇒ respiration keeps local. e2e: a chain store whose peers all have capacity ≥ exhale threshold (SET_CAPACITY 0.9 like StoreBlockHebbianDiamond) → origin record reason TIMEOUT/NO_HOPS with acks=0 + zerostore=1, and the origin block survives (STATUS blocks ≥ 1).
- [ ] de-wonk sweep, valgrind on all touched, TODO zero, harmony close, docs commit, PUSH liboffs + bump OFFS submodule (rebuild offsd/offs/offs-metrics), update memory. *(Harmony close + push + submodule bump: controller-owned — not done here by instruction.)*

**Order:** A → B → C (strict, sequential; A and B each land with their own review).

---

## Task C self-review (2027-01-01)

**Respiration gate** (`respiration_actor.c`, NETWORK_STORE_BLOCK_RESULT): the CACHE_REMOVE is now
gated on `result->accepted && result->replicas >= 1`, with the §1.4 defense-in-depth comment. The
finalize already reports `accepted = holder_count > 0` / `replicas = holder_count` (Task A), and §1.3
made every accepted ack a verified cache commitment — so the second check is redundant by
construction but keeps a last local copy safe from any future reporter regression. The only consumer
of NETWORK_STORE_BLOCK_RESULT remains respiration_actor.c (grep re-verified).

**Stale comment** (`network.c` CACHE_PUT_RESULT): rewrote the "A NULL hash (capacity/put-group
rejections) matches nothing" note — every put result (FULL/ERROR included) carries the hash since
Task B, so FULL/ERROR put results DO match pending accepts and answer declines; NULL is only the
defensive case.

**De-wonk**: removed the four leftover `store:ann` hunt-diag `log_error` lines from
`store_block.c` (commit cc6ec9b said they would "go out with the other hunt diagnostics"; they were
spamming the error log on every store decision). Also removed their now-unused `../Util/log.h`
include.

**§9 test 2 (unit, real seam — better than the pragmatic fallback):** test_network.cpp gained
`StoreBlockDeclineDispatch.CorruptBytesAndAnnounceOnlyDecline`. The NetworkSyncDispatchTest pattern
( NETWORK_QUIC_DATA → decode → network_handle_store_block, on a FULL network_create fixture) drives
the real handler: corrupt carried bytes (hash mismatch) and an announce-only store both must produce
a DECLINE. Observed via the message-log SENT record (result=3, the wire-true accepted=0 answer), the
bad-block counter moving, and an empty store_ack_pending table (no deferred accept for an unverified
write). Note: `wire_store_block_destroy` frees the struct itself — stack-allocated wire structs
must free only their `block_data`.

**§9 tests 1 & 3 (e2e — adapted from the plan's premise):** PUT announces are fire-and-forget
(`network_local_store_block_payload.reply_to == NULL`), so a plain STORE_FILE/STORE_BLOCK opens NO
origin churn store record; the aggregation only exists on the respiration shed's
store-then-delete path. Both tests therefore drive a shed on the ORIGIN node:
SET_MAX_CAPACITY_BYTES below the stored content (capacity → 1.0 → exhale). Both tests peer the
origin with BOTH replica peers first so the declared FANOUT(3) slots are answerable by the hops
(responses decrement `replicas_remaining`; the sweep at 30s closes what 2-of-3 leaves open).
- `StoreBlockReplicationChain` (test 1): B's capacity is raised to 0.9 BEFORE the PUT so the
  fan-out declines and the block stays local-only → PING_BLOCK probe reports NOT-found → the block
  enters the shed's PRESERVED set (a found-elsewhere block is deleted directly as redundant, with
  no store record). B is then dropped back to 0.0, the shed stores to B and C, both verified-commit
  (acks after the cache put), the record finalizes `acks >= 1`, `zerostore == 0`, and §1.4's gate
  DELETES the local copy (blocks count drops).
- `StoreBlockZeroHoldersKeptLocal` (test 3): both peers at 0.9 → the shed store is declined
  everywhere → record finalizes `acks == 0`, `zerostore >= 1`, and the origin's block count is
  unchanged (kept). The zero-ack record finalizes on the 30s deadline sweep — the poll window is
  60s; this test pays the sweep (~45s runtime).

**Verification:** unit suites `StoreBlock* FindBlock* ChurnMetrics(s)/TopologyMetrics/TopologyReport
HealthHandler* NetworkSyncDispatch*` all pass; e2e `StoreBlockReplicationChain,
StoreBlockHebbianDiamond, StoreBlockZeroHoldersKeptLocal, RecallRoundtripAfterRelayReconnect` all
pass; valgrind --trace-children on the new zero-holders e2e.

**Concerns / follow-ups (not blocking):**
- The direct-redundant shed delete (`respiration_actor.c` `result->found` → `_add_redundant` →
  CACHE_REMOVE without a store) deletes on a PING_BLOCK presence probe, not a verified commitment.
  Out of Phase-1 §1.4 scope (that section governs the store-then-delete result), but a later
  hardening pass could route it through the same truth gate.
- `_respiration_delete_redundant` / shed result vs the 30s/30s watchdog-vs-deadline race: a shed
  store whose single reply lands at the deadline can be swallowed by the watchdog reset (state
  IDLE → the result is ignored → local kept). Safe direction (keeps local), noted for follow-up.
- CTRL churm records: a shed with one responding hop of FANOUT(3) closes via the 30s sweep, so e2e
  tests that observe shed records pay the sweep latency.
