# Phase 0 churn metrics slice 3 — route-choice + ring-lifecycle instruments

> **For agentic workers:** REQUIRED SUB-SKILL: superpowers:subagent-driven-development or superpowers:executing-plans. Checkbox tracking.

**Goal:** Answer the audit's route-choice questions observably: WHERE do find/store hops come from (conn-mgr gravity / EABF walk / ring roulette / flood), WHY are candidates rejected, how many ring admissions are unmeasured (latency-0 → ring 0), how often ring inserts drop (full), and how often ClosestNodes short-circuits on the cached-vs-itself comparison. Purely observational.

**Architecture:** A shared NULL-tolerant tally out-param (`churn_route_tally_t`, new tiny header `src/Network/route_tally.h`) flows out of `find_block_execute` / `store_block_execute` (and a flag out of `closest_nodes_execute`); network.c callers funnel tallies + ring-insert outcomes into ~11 new `churn_metrics_stats_t` counters. No new rings, no wire changes; counters ride the existing stats copy/snapshot/report/CTRL surfaces.

**Locked counter names** (add to `churn_metrics_stats_t`, after `store_ops_zero_acks`):
`route_sel_connmgr`, `route_sel_eabf`, `route_sel_ring`, `route_sel_flood`,
`route_rej_dedup` (visited + in-path), `route_rej_weight`, `route_rej_relay`,
`route_rej_liveness` (conn-mgr liveness + consecutive-fails), `route_rej_other`
(rendezvous, EABF miss / ring-NULL, store score-gate),
`ring_admissions_unmeasured` (insert with latency == 0), `ring_insert_dropped_full` (ring_set_insert `-1`),
`closest_cache_short_circuit`.

**Invariant:** NO behavior change; existing signatures gain only NULL-tolerant trailing params.

---

### Task 1: tally model + find_block/store_block plumbing

**Files:** Create `src/Network/route_tally.h`; Modify `src/Network/find_block.{h,c}`, `src/Network/store_block.{h,c}`.

`route_tally.h`:

```c
#ifndef OFFS_ROUTE_TALLY_H
#define OFFS_ROUTE_TALLY_H
#include <stdint.h>
#include <stdbool.h>

/* Route-choice observation tallies (Phase 0 slice 3): filled by
   find_block_execute / store_block_execute, NULL-tolerant on the
   out-param; the network callers aggregate them into churn counters. */
typedef enum churn_route_source_e {
  CHURN_ROUTE_SOURCE_NONE = 0,
  CHURN_ROUTE_SOURCE_CONNMGR = 1,
  CHURN_ROUTE_SOURCE_EABF = 2,
  CHURN_ROUTE_SOURCE_RING = 3,
  CHURN_ROUTE_SOURCE_FLOOD = 4,
} churn_route_source_e;

typedef struct churn_route_tally_t {
  churn_route_source_e source;    /* last selection source */
  uint16_t selected;              /* hops appended */
  uint16_t rejects_dedup;         /* visited bloom + in-path */
  uint16_t rejects_weight;        /* below FIND_BLOCK_MIN_WEIGHT */
  uint16_t rejects_relay;         /* secure-mode relay_verified gate */
  uint16_t rejects_liveness;      /* conn-mgr liveness + consecutive-fails */
  uint16_t rejects_other;         /* rendezvous, EABF miss / ring-NULL, store score gate */
} churn_route_tally_t;

static inline void churn_route_reject(churn_route_tally_t* tally,
                                      bool dedup, bool weight, bool relay,
                                      bool liveness) {
  if (tally == NULL) return;
  if (dedup) tally->rejects_dedup++;
  else if (weight) tally->rejects_weight++;
  else if (relay) tally->rejects_relay++;
  else if (liveness) tally->rejects_liveness++;
  else tally->rejects_other++;
}
#endif
```

- `find_block_execute` (find_block.h/f.c): add trailing `churn_route_tally_t* route_out` (update header decl + definition; all NULL via `if (route_out != NULL)`/`churn_route_reject`). Increments at every rejection branch — find rejection map (source file:line of current tree): primary scan :305 (other: rendezvous), :308-315 (dedup), :318-321 (dedup), :324 (liveness), :327 (weight), :329 (relay); secondary mirror :346, :348-355, :358-361, :364, :366, :368; EABF walk :232 (other), :236 (other), :239 (other), :243-249 (dedup), :252-255 (dedup), :259 (liveness), :268 (weight), :269 (relay); conn-mgr :192-197 (dedup), :200-202 (dedup); flood :412-418, :420-423 (dedup). Selection: :204 (CONNMGR, selected=1), :283 (EABF, 1), :384-386 (RING, selected=count), :428 (FLOOD, selected=flood_count). Terminal returns (TTL/NOT_FOUND) leave source NONE — callers treat source NONE as no-selection.
- `store_block_execute` (store_block.h/f.c): same trailing param. Rejection map: conn-mgr :127-131 (dedup), :135-138 (dedup), :139-140 (other); EABF :165 (other), :168 (other), :169 (other), :170 (other — exhale), :171 (liveness), :175-181 (dedup), :183-185 (dedup), :187-188 weight is clamped not rejected → nothing; ring scans :226 (other), :229 (other), :232 (liveness), :236-242 (dedup), :245-247 (dedup), :250-251 (weight — score gate, map to weight), secondary :269-287 mirror (:269 other, :270 other, :271 liveness, :273-280 dedup, :282-284 dedup, :287 weight). Selection: :141 (CONNMGR, 1), :199 (EABF, 1), :300-302 (RING, count). ACCEPTED/MAX_HOPS/DECLINED terminals leave the tally as accumulated (no source).
- Unit tests: none possible at this layer without a network (pure module exercised via integration) — rely on Task 2's e2e.

Commit: `feat(route): route-choice tally out-params through find/store execute`

### Task 2: churn counters + network hooks + ring-lifecycle/closest instruments

**Files:** `src/Network/topology_metrics.h` (12 counters), `src/Network/topology_metrics.c` (aggregation helper), `src/Network/network.c`, `src/Network/closest_nodes.{h,c}`.

- API (topology_metrics.h/.c):
```c
void topology_metrics_churn_route_observed(topology_metrics_t* metrics,
                                           const churn_route_tally_t* tally);
```
bumps the 4 sel counters by source (if source != NONE: selected hops counted for that source — note selected hops counted at AGGREGATION from tally->selected once) and the 5 reject counters from the tally fields (NULL-tolerant on both). NOTE: find calls this at 2 sites (origin + forward), store at 2 sites — each call is one aggregation.
- network.c callers pass tally locals and call the aggregation after: origin find execute (~1091), forward find execute (~4888), store-carry execute (~1329), store peer execute (~5577).
- Ring lifecycle at the 5 network.c insert sites (salutation ~2643, add_node_to_ring ~2970/~3003, find-node ~4779, relay-admitted ~8011): after `ring_set_insert`, on `-1` → `ring_insert_dropped_full++`; on success with latency 0 → `ring_admissions_unmeasured++`. Each site knows its latency variable (read the site; the unmeasured condition is the latency value used in the call). Guard topology_metrics != NULL at each (field write pattern).
- ALSO fix-adjacent observation (NOT behavior): the ignored `-1` returns at ~4779 + relay sites LEAK the net_node_t — do NOT fix here (behavior); add one comment each.
- ClosestNodes: `closest_nodes_execute` (closest_nodes.h/f.c) gains trailing `bool* cache_short_circuit_out` (NULL-tolerant); set true when the cached-vs-itself branch (:152-163) returns FOUND via a cache hit (current==best). network.c closest-nodes handler (~4200) passes a local and bumps `closest_cache_short_circuit`.
- Update CTRL_CHURN? NO — new counters ride the existing churn object in /health (add the 12 keys in health_data_to_json_ex after the bg pair) + topology_report encode/decode tables (18→30 pairs: recount all key lengths carefully!) + test fixtures. CTRL format: EXTEND with the 12 counters as fields 12..23 (update handler + parser field loop 12→24? The CTRL line is getting long — instead cap: add a ONE-LINE tail `|<rt>:<ru>:<df:...>`? NO — keep the established pattern (flat pipe fields); extend to 24 counters and the parser loop to 24. Keep the handler doc comment in sync.)
- Health test (CollectTopologyMetrics + ToJsonIncludesChurnBlock) + report round-trip test: set/assert the new counters (a representative subset: all 12 ideally).
- Run + valgrind + one e2e (FindBlockChain — exercises route sources) single-process.

Commit: `feat(route): churn counters for route sources, ring admissions, closest short-circuit`

### Task 3: close-out
- de-wonk pass on touched files; TODO grep zero; full unit suite; e2e valgrind (--trace-children FindBlockChain); plan-doc deviation notes (Meridian helpers NOT instrumented — dormant, ring-full counter is the replacement-pressure signal; authority-restore ring admissions unobserved; record-level route fields skipped in favor of counters).
- docs commit + close OFFS-282 + summary.
