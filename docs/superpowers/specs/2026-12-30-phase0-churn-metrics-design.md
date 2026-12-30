# Phase 0 churn metrics (SELF_INFLICTED_CHURN.md section 8)

Date: 2026-12-30 · Status: approved (user, 2026-12-30) · Revision basis: a5a3a8d + 2026-11-29 relay fixes

## Purpose

Fleet-scrapeable Phase 0 instrumentation: quantify find-store amplification,
duplicate work, and background traffic BEFORE changing any routing knob
(audit Phase 0; the repair order in SELF_INFLICTED_CHURN.md §8 forbids
knob changes before measurement). Purely observational — no routing or
storage behavior may change by landing this.

## Scope

Phase 0 slice 1 = FindBlock lifecycle + background-protocol traffic
(user-selected 2026-12-30). StoreBlock verified-holder counts, ring
lifecycle, route-choice reasons, and foreground-latency instruments are
later slices of the same module.

Surface: extend `topology_metrics` (user decision 2026-12-30) — no new
module. Render live in `/health`, full detail under `?churn=1`.

## Data model

`topology_metrics_t` gains:

1. **Churn counters** — relaxed atomics, single writer = the network actor
   (reads: health renderer, metrics snapshot tick):
   - find: `find_requested`, `find_hops_forwarded`, `duplicate_query_arrivals`,
     `not_found_notifies`, `ttl_expiries`, `block_reply_events`,
     `block_reply_bytes`
   - store: `store_requests`, `store_acks`
   - background (sent + received per wire class): `seeks_sent`,
     `seek_offers_rx`, `rank_sends`, `ping_block_rx`, `closest_nodes_rx`,
     `bg_rx_bytes`, `bg_tx_bytes`
2. **Recent-lookups ring** — 64 records, network-actor-owned: origin id
   (16-hex), block hash prefix (8-hex), start time, hops forwarded, dup
   arrivals seen on this node, reply bytes, termination reason enum
   (FOUND / NOT_FOUND / TTL / DEADLINE / CANCELLED-SUPERSEDED).

No new locks. No queue growth. Ring overwrite is silent (oldest record).

## Hook sites

- Increment counters in the network dispatch switch where wire types
  decode/encode (same files the rate limiter and message_log sit in).
- A small observation-only LRU of (origin_id, message_id) on the network
  actor: repeat arrival → `duplicate_query_arrivals++` only. Must NOT
  alter routing, caching, or forwarding — Phase 0 changes no behavior.
- Per-lookup lifecycle: the origin-side find flow (network_local_find_
  resume / find_block state) opens a ring record; termination sites
  (FOUND response to requester, wanted-list not-found notify, TTL expiry,
  30s deadline) close it with the reason.

## Surfaces

- `/health` renders the full counter block live (direct atomic reads);
  `?churn=1` adds the recent-lookups ring dump.
- The metrics snapshot tick keeps pushing the counters for trend history
  (renders unchanged otherwise).
- `measure_cold2.sh` (ops) polls `/health?churn=1` per node before/after
  each load; results gain a `dups=` column (duplicate ratio per load).

## Tests / validation

1. Unit: ring overwrite; counter increments; (origin, message_id) LRU
   (insert, repeat, capacity evict).
2. Integration: RPC fixture (GossipDiscoveryDiamond / RecallRoundtrip)
   asserts counters move and the ring records one completed lookup.
3. Fleet (Hetzner): one 10MB load with before/after `?churn=1` polls on
   node1-3 + relay; expected evidence: hops forwarded, dup ratio, bytes by
   protocol — numbers go into the campaign memos (compare with the 22.4s/
   774-rxresp vs 6.8s/401-rxresp observations of 2026-11-30).

## Non-goals

- No behavior changes (no dedup enforcement, no cancellation).
- No StoreBlock verified-holder counts (slice 2).
- No ring membership / route-choice instruments (slice 3).
- Not a substitute for §8 Phase 1+ correctness fixes.
