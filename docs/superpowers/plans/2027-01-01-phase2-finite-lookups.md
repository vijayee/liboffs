# Phase 2 — finite lookups (SELF_INFLICTED_CHURN.md §8, OFFS-284)

> **For agentic workers:** REQUIRED SUB-SKILL: superpowers:subagent-driven-development or executing-plans. Checkbox tracking.

**Goal:** Make lookup trees finite and correctly aggregated: each node processes a given (origin, message_id) at most once within a bounded window (enforcement), not-found aggregation models per-immediate-child branches instead of a flat counter, duplicate found responses are suppressed, and verified success cancels outstanding branches on the wire.

**Deliberately staged** (each task lands independently, behavior change is the point now):
- **Task A — query-ID dedup enforcement** (wireless; drops convergent duplicate arrivals before cache/forward; collapses the 126-forward bound at convergent nodes).
- **Task B — per-branch not-found aggregation** (per-immediate-child terminals on wanted entries; fixes premature failure vs live siblings).
- **Task C — origin found-early-return + wire WIRE_FIND_CANCEL(39)** (duplicate-payload suppression at origin/intermediate relays; success cancels outstanding branches). C is its own follow-up task after A+B soak.

**Locked names:** `topology_metrics_churn_query_claim`, `wanted_child_t`, `WIRE_FIND_CANCEL 39` (task C).

---

### Task A: dup-LRU enforcement

- [x] `topology_metrics_churn_query_claim(metrics, const node_id_t* origin_id, uint64_t message_id, uint64_t now_ms) -> bool` — CLAIM semantics: if present → refresh last_seen + duplicate_query_arrivals++ + record dup_arrivals++ + return false; if first-seen → insert (LRU as today) + return true. The OLD `churn_query_rx` becomes a wrapper (claim + ignore result) so existing hooks stay. Unit tests: claim true→false; counter/record behavior identical to today (test_churn_metrics.cpp).
- [x] `network_handle_find_block` (network.c ~5093-5107): switch the churn hook to the claim form; on duplicate → keep the counter/record bump (claim already did it) + comment (§2.2 enforcement) + `return;` BEFORE the cache-serve check and before forwarding. Self-originated keeps its skip (respiration finds unchanged).
- [x] Verify NOT enforcement-affected flows: origin local finds (no wire arrival), verify_only shed finds at carriers (they ARE remote arrivals — they get deduped like everything else; the FIRST arrival serves, later dups drop — same origin+id re-arrivals only), recall flow (distinct message ids).
- [x] Surfaces: `duplicate_query_arrivals` + record dup_arrivals unchanged (report/CTRL/health untouched).
- [x] Tests: unit claim semantics (test_churn_metrics.cpp); e2e — `FindBlockVisitedBloomDiamond` (bounded forward events) + `FindBlockFullMeshVisitedBloomBound` + `GossipDiscoveryDiamond` + `FindBlockChain` must still pass (dup enforcement may alter exact counts — read the assertions; loosen a count if it asserted exact-dup-forwards that enforcement legitimately removes, with a comment); new e2e? `FindBlockDupArrivalBound`: diamond with the block at D, assert B receives at most ONE find per (origin,id) via CTRL events (dup deliveries suppressed). Keep it simple: bounded assertions only.
- [x] valgrind on touched; commit `feat(find): per-node (origin,message_id) dedup enforcement`

### Task B: per-branch not-found aggregation

- [x] `wanted_entry_t` gains `node_id_t children[4]; uint8_t child_count; uint8_t children_live;` (live bitmap or count; children recorded at fan-out); helpers in wanted_list (add_children(entry, ids, n), mark_child_terminal(entry, response_path_tail...) — see below).
- [x] Origin records children: `network_local_find_resume` forwarding case, when fanout_count=reachable_hops set (network.c ~1295-1303): record the REACHED next_hop ids into the entry (max 4; overflow → fall back to flat counting: children_count==0 keeps the legacy path).
- [x] Aggregation at origin: a not-found arrival — identify the immediate child: `response->path_len >= 2 ? path[1] : FLAT`. If children recorded → mark that child terminal (once); threshold = ALL children terminal; pathless/unknown-sender arrivals → count as flat fallback (preserve semantics: unknown immediate child of which only dedup-less duplicates… treat: if path[1] not in our children (relay-reshaped path), ALSO mark terminal on the arrival's own child id if we can, else flat-count — must not deadlock: fallback rule = if arrival cannot be attributed to a recorded child, apply legacy flat not_found_count against fanout_count). Update the stale comment (§2.4).
- [x] Extend test_wanted_list.cpp accounting tests: per-branch mark + threshold (all-children-terminal) + fallback flat. Keep old tests passing (legacy path still exists).
- [x] E2E FindBlockTTLExpiry + chain must pass (deadlines unchanged). Commit: `feat(find): per-branch not-found aggregation (per-child terminals)`

### Task C (follow-up, own soak): found-early-return + WIRE_FIND_CANCEL

- [x] Origin found=1: `wanted_list_get == NULL` → early return before hebbian/EABF/cache/relay (§2.3 duplicate-payload suppression, origin half).
- [x] Intermediate dup-relay suppression: claim-on-response (second claim namespace: responses (origin,message_id) — relay only the first found response per (origin,id); cache puts still allowed).
- [ ] `WIRE_FIND_CANCEL 39`: wire_find_cancel_t {message_id, block_hash, origin, ttl} + encode/decode + dispatch arms + handler: on (origin,id) match → stop serving/forwarding (same early-return position as Task A's dup drop) + propagate one further hop (relay along path prefix). Origin cancels at verified-success (first found).
- [ ] Tests: cancellation e2e (diamond: cancel reached siblings), origin dup-found early-return unit.

**Order:** A → B → C (A landed independently; C re-planned after A+B soak on the fleet).
