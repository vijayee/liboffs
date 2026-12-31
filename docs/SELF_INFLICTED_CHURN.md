# Self-Inflicted Churn in the OFFS Network

## Purpose and scope

This document records implementation defects and incomplete mechanisms that can create avoidable **routing-state churn, request amplification, stale-peer rediscovery, replica movement, and data loss** in `liboffs`.

It is based on a static source trace of repository revision **`a5a3a8d`**, including the working tree present during inspection. No tests were run and no runtime frequencies were measured. Line references are navigation aids for that revision; they are not a substitute for reproduction or fleet telemetry.

“Churn” here does **not** necessarily mean physical nodes joining or leaving. Hardware failures, operator shutdowns, and ordinary network churn remain unavoidable. The concern is behavior that the implementation itself generates or amplifies.

This is a focused network/storage-correctness report, not a replacement for the broader production audits.

## Executive summary

The highest-impact problems are:

1. **StoreBlock can report acceptance without establishing the requested remote replicas—or even committing verified bytes.**
2. **FindBlock combines per-hop branching with incomplete global deduplication, cancellation, and branch-termination accounting.**
3. **Ring membership admits unmeasured peers into the innermost ring and lacks active replacement, eviction, and failure-feedback paths.**
4. **ClosestNodes/FindNode do not implement the convergence behavior described by the design documents.**
5. **EABF routing has only partial live coverage, so cold lookups frequently depend on exploratory forwarding.**
6. **Rank, inhale, and exhale paths add broadcast/forwarding traffic outside FindBlock, with incomplete rate-limit coverage.**

Changing `FIND_BLOCK_FORWARD_FANOUT` alone addresses only one source of duplicate traffic. It does not repair storage commitments, routing-table quality, or lookup completion.

## Priority map

| Priority | Area | Primary risk |
|---|---|---|
| P0 | StoreBlock commitment and replication | False durability, lost blocks, repeated repair/retrieval |
| P0 | FindBlock query lifecycle | Request trees, duplicate block replies, premature failure |
| P1 | Ring membership and latency maintenance | Stale/misclassified peers, unstable route selection |
| P1 | ClosestNodes/FindNode | Non-convergent discovery and polluted routing state |
| P1 | EABF coverage and semantics | Weak hints, exploratory fallback, future false routes |
| P1 | Rank/respiration/background protocols | Additional broadcast and cascading lookup traffic |
| P2 | Discovery, configuration, and identity | Slow healing, difficult tuning, hostile-state poisoning |

---

## 1. StoreBlock commitment and replication

### 1.1 Acceptance returns before replication hops are selected

`store_block_execute()` initializes `*next_hop_count = 0` and immediately returns `STORE_BLOCK_ACCEPTED` when the local acceptance test succeeds:

- `src/Network/store_block.c:90-111`
- Candidate selection occurs only afterward at `src/Network/store_block.c:118-305`.

Both important callers depend on that returned hop list:

- Local announcement: `src/Network/network.c:1261-1303`
- Incoming accepted store: `src/Network/network.c:5398-5411`, `5472-5511`

Therefore, the accepted path cannot execute its nominal “forward if more replicas are needed” branch with hops produced by that call. At low local capacity, where acceptance is likely, an ordinary PUT can stop before creating remote replicas.

The nominal target is also conflated with forwarding width: the origin initializes `replicas_needed` from `STORE_BLOCK_FORWARD_FANOUT`, currently 3 (`src/Network/network.c:1233-1245`; `src/Network/store_block.h:15-21`). Replica targets and branch width should be independent parameters.

### 1.2 The origin can finalize without remote commitments

The local store tracker can:

- count local `STORE_BLOCK_ACCEPTED` as one accepted replica;
- set `replicas_remaining = 0` when `next_hop_count == 0`;
- finalize immediately.

See `src/Network/network.c:1313-1341`.

Consequently, `replicas_needed=3` is not evidence that three distinct remote holders exist. This is a reporting and durability problem, not merely an inefficient placement policy.

### 1.3 `accepted=1` is not proof of storage

In the incoming accepted path, absent data, failed content verification, or failure to construct/store a block can leave `block == NULL` (`src/Network/network.c:5429-5469`). The accepted response is nevertheless built and sent unconditionally at `src/Network/network.c:5564-5602`.

A StoreBlock acknowledgement therefore does not prove that the responder:

1. received complete bytes;
2. verified them against the requested hash;
3. committed them to its cache;
4. can serve them later.

This also makes an accepted response unsuitable as the trigger for a provider advertisement or a durability decision.

### 1.4 Respiration can turn false commitment into loss

Respiration’s store-then-delete behavior uses the aggregated acceptance result when deciding whether to remove a preserved local block (`src/Network/respiration_actor.c:295-327`, `375-463`). False or incomplete acceptance can therefore progress from “missing intended redundancy” to actual loss of the local copy.

### Resulting churn

- repeated retrieval attempts for blocks believed replicated;
- emergency re-storage or recall after avoidable loss;
- oscillation between local acceptance, forwarding, and shedding;
- false confidence in availability metrics.

### Required correctness invariants

- A success response is emitted only after verified local commitment.
- PUT reports the number of **distinct, verified, addressable holders**, not the number of optimistic responses.
- Acceptance and continued replication are separate decisions.
- Replica count and forwarding fanout are independent.
- A local last copy is never deleted based on an unverified remote claim.

---

## 2. FindBlock amplification and completion

### 2.1 Fanout 2 is per forwarding node

The constants are:

- `FIND_BLOCK_FORWARD_FANOUT = 2` (`src/Network/find_block.h:15-24`)
- `FORWARD_TTL = 6` (`src/Network/wire.h:64-80`)

A strong EABF hint selects one next hop. Without one, ring roulette and connected-peer fallback can each select up to two (`src/Network/find_block.c:177-286`, `288-434`).

For a full binary walk through six forwarding levels:

\[
2+4+8+16+32+64=126
\]

forwarded requests are possible, or 127 contacted nodes including the origin. This is a structural bound, not a prediction for every query; hits and dead ends reduce it. It demonstrates that TTL and per-hop fanout do not provide a small global work budget.

### 2.2 Sibling branches do not share a complete visited set

Forwarding copies the current path/visited Bloom state into each child and sends the same message ID to each selected child (`src/Network/network.c:4869-4931`). Nodes reached later by one sibling are not thereby known to the other.

There is no intermediate recent-query table that suppresses duplicate arrivals by origin/query ID. The message log is observational; it is not a duplicate-suppression mechanism (`src/Network/message_log.c:15-51`).

Branches can therefore converge and repeat work even though each branch has its own cycle protection.

### 2.3 Successful branches can multiply block traffic

A holder can return the complete block (`src/Network/network.c:911-958`). Intermediate response handlers can cache it and relay it upstream (`src/Network/network.c:4995-5154`).

The first found result removes the origin’s wanted entry and notifies local requesters, but there is no wire-level FindBlock cancellation message for already-running remote branches. The existing cancellation path prunes a local requester (`src/Network/network.c:727-736`, `7556-7566`); it does not stop the distributed search tree.

This explains why lowering fanout reduces duplicate block replies without eliminating their cause.

### 2.4 Not-found aggregation does not model the whole search tree

The origin records its immediate reachable fanout (`src/Network/network.c:1214-1221`). Every deeper not-found relayed to the origin increments one shared counter (`src/Network/network.c:5191-5217`).

Multiple terminal failures from one subtree can therefore satisfy the threshold while another immediate branch is still live. The model needs per-branch state and terminal aggregation, not a flat count of all descendant failures against only the root’s child count.

The normal 30-second deadline limits waiting locally, but does not correct premature failure or stop already-forwarded traffic (`src/Network/network.c:1650-1654`, `3530-3560`).

### Resulting churn

- exponential exploration on cold/absent keys;
- repeated processing of the same query at convergent nodes;
- duplicate payload transfer and cache insertion;
- premature “not found” and caller retries;
- searches continuing after their result is already satisfied.

### Required correctness invariants

- Every query has an explicit total contact/message budget and overall deadline.
- Each node processes a given origin/query ID at most once within a bounded recent-query window.
- Success is followed by cancellation of outstanding branches.
- Failure reaches the origin only when all outstanding branches have failed or the deadline expires.
- A verified result ends retrieval; later duplicate responses cannot create additional user-visible work.

---

## 3. Ring membership and latency maintenance

### 3.1 Unmeasured peers enter the innermost ring

Direct-salutation and gossip-discovery paths can create ring entries with latency 0:

- `src/Network/network.c:2506-2553`
- `src/Network/network.c:2902-2917`

`ring_set_get_ring_index()` maps latency 0 to ring 0 (`src/Network/ring_set.c:53-60`). Ring 0 is the innermost/lowest-latency band, so an unknown measurement is treated as best possible rather than unknown or outermost.

Existing entries return early instead of being re-binned after later measurement (`src/Network/network.c:2858-2864`). The comment describing deferred insertion until PingResponse is not implemented by that response path (`src/Network/network.c:2889-2901`, `2607-2634`).

### 3.2 Reference Meridian replacement behavior is not active

The following helpers are defined but have no production callers:

- `ring_set_eligible_for_replacement()`
- `ring_set_promote_secondary()`
- `ring_set_erase()`

See `src/Network/ring_set.c:116-155`.

The hypervolume/polytope diversity procedure exists in documentation (`docs/Meridian.md:56-68`; `docs/superpowers/Network Design.md:400-407`), not in a live implementation. The presence of exponential latency rings therefore does not imply the reference protocol’s diversity and churn behavior.

### 3.3 Disconnect and failure feedback leave stale routing state

QUIC disconnect removes connection-manager, EABF, Hebbian, and rate-limit state but does not erase or replace the corresponding ring member (`src/Network/network.c:7407-7425`).

`net_node_record_fail()` has no production caller (`src/Network/net_node.c:216`), even though StoreBlock filters candidates using `consecutive_fails` (`src/Network/store_block.c:228-232`, `269-271`). The filter cannot perform its intended role without updates.

### 3.4 Latency freshness is not enforced

`latency_cache_get()` returns values without checking their timestamps (`src/Network/latency_cache.c:60-71`). `latency_cache_evict_expired()` exists (`latency_cache.c:73-88`) but has no production caller.

The separate `net_node_update_latency()` helper likewise has no production caller. Ping updates live latency caches and per-connection RTT state, but this is not equivalent to complete ring-member reclassification and lifecycle maintenance.

### Resulting churn

- unreachable peers remain eligible for routing;
- unmeasured peers receive artificially favorable placement;
- good later measurements do not repair ring position;
- selection repeatedly attempts dead or unsuitable hops;
- failed directed routing falls back to broader exploration;
- network views remain divergent after disconnects.

### Required correctness invariants

- Unknown latency is never interpreted as zero-latency membership.
- A peer is re-binned when reliable measurements change.
- Disconnect/failure removes or demotes stale members and activates bounded replacement.
- Failure counters used by route/storage filters are actually updated.
- Latency and membership freshness have enforced expiry policies.

---

## 4. ClosestNodes and FindNode do not provide the documented convergence

### 4.1 Cached beta convergence compares a value with itself

The cached-latency branch calls:

- `closest_nodes_beta_converged(latency_us, latency_us, ...)`

at `src/Network/closest_nodes.c:152-163`.

This does not compare an incumbent distance with improved candidate progress. A cached value can therefore produce `FOUND` without a nearest-node search or evidence of convergence.

### 4.2 MeasureNodes does not measure targets

`measure_nodes_execute()` reads the respondent’s latency cache and returns zero for unknown targets (`src/Network/measure_nodes.c:9-30`). It does not directly probe the targets.

The live ClosestNodes path therefore lacks the reference Meridian operation of measuring candidate distance to the target.

### 4.3 Fallback has no closer-to-target progress test

ClosestNodes gathers primary and secondary ring members and roulette-selects up to three (`src/Network/closest_nodes.c:268-349`; `src/Network/wire.h:76-82`). It does not evaluate their target distances and forward only to a sufficiently closer best node.

Fanout without a progress rule can create work without convergence.

### 4.4 FindNode ignores its target

The separate FindNode response path returns the first eight primary entries while walking low-latency rings upward (`src/Network/network.c:4611-4644`). It does not compute XOR distance to `target_id`, despite the design document describing that behavior (`docs/superpowers/Network Design.md:103-113`).

### Resulting churn

- false convergence followed by repeated discovery;
- stale or unsuitable contacts returned as closest;
- additional forwarding without measurable progress;
- polluted peer samples and poor bootstrap healing.

### Required correctness invariants

- Every forwarded closest-node query makes a defined, tested improvement toward the target.
- Target distances come from real measurement or an explicitly defined identifier metric, not self-comparison.
- FindNode returns nodes ordered by the protocol’s actual target metric.
- Termination is based on convergence/exhaustion, not an arbitrary cached value.

---

## 5. EABF coverage and semantics

### 5.1 Multi-hop merging is not live

`attenuated_bloom_filter_merge()` and the `eabf_merge()` wrapper exist (`src/Bloom/attenuated_bloom_filter.c:62-75`; `src/Network/eabf.c:46-49`), but there is no production call site.

The architecture documentation correctly notes that live hints are effectively one-hop (`docs/HowOFFSWorks.md:151-155`). Cold and stale lookups therefore lose the intended directed multi-hop coverage and reach exploratory forwarding more often.

### 5.2 Global-table update semantics are unsafe if activated

On TTL expiry, code inserts the missing block hash into every global EABF (`src/Network/network.c:4784-4793`). Successful finds similarly update every global entry (`src/Network/network.c:5006-5012`). Those filters are later interpreted as evidence that a peer provides a route (`src/Network/find_block.c:214-285`).

A full trace found no production insertion into this global table, so these loops are normally inert in the current live path. They should nevertheless not be activated as written: a failed lookup is WANT/negative information, not positive HAS/route evidence.

The separate per-peer WANT ledger is real and should remain semantically distinct (`src/Network/peer_connection.c:229-259`).

### 5.3 Multiple TTL mechanisms have different live status

Per-peer HAS/WANT timing wheels expire level-0 hints (`src/Network/peer_connection.c:183-259`). The separate `eabf_ttl_table_add()` path has no production caller (`src/Network/eabf.c:179-205`). Documentation or future changes should not assume both paths are active.

### Resulting churn

- low useful-hint coverage and more random exploration;
- stale or ambiguous routing evidence if global semantics are activated;
- false expectations about multi-hop coverage and expiry behavior.

### Required correctness invariants

- HAS, WANT, and VISITED/NEGATE are separate data types with separate update rules.
- Positive route evidence identifies the actual confirmed holder/next hop and expires.
- Every advertised EABF level has a real production population and maintenance path.
- Hint value is measured by saved lookups versus maintenance and false/stale-lead cost.

---

## 6. Background protocols create additional traffic churn

FindBlock is not the only amplification source.

### 6.1 Rank promotion

Rank changes initially advertise hash/FIB information to every connected peer (`src/Network/network.c:5290-5310`). Receivers can then forward rank information to up to three ring nodes for six hops (`src/Network/network.c:5953-6071`; `src/Network/wire.h:253-268`).

Popularity updates can therefore trigger both broadcast and multi-hop traffic.

Incoming network-supplied FIB values can also become local metadata or raise the stored rank (`src/BlockCache/block_cache.c:620-623`, `667-675`). Popularity is attacker-influenceable input unless bounded and validated; exaggerated values can cause unwarranted retention and promotion.

### 6.2 Inhale / SeekingBlocks

Inhale sends SeekingBlocks to all connected peers on its capacity-dependent schedule (`src/Network/network.c:2777-2840`). Each responder can offer up to 20 blocks, and absent offered hashes can trigger local finds (`src/Network/network.c:5903-5950`; `src/Network/wire.h:64-68`).

This creates a cascade: capacity state → broadcast seek → multiple offers → multiple searches.

The responder also scans its full index to construct a bounded offer list (`src/BlockCache/block_cache.c:1303-1385`), so network traffic is not the only amplification cost.

### 6.3 Exhale presence checks

Current exhale verification can ping every connected peer per candidate (`src/Network/network.c:7501-7547`). Batches contain up to 40 candidates (`src/Network/respiration.h:12-25`; `src/BlockCache/block_cache.c:1565-1633`).

Presence checking is preferable to an exploratory FindBlock, but “direct ping” must still have a scoped recipient set and a total per-cycle budget.

### 6.4 Rate limiting and pacing are incomplete

Inbound limiting covers FIND, STORE, SEEK, PING_CAPACITY, and PING, but not ClosestNodes, RankBlock, or PingBlock; responses are also exempt (`src/Network/network.c:6693-6704`). There is no general outbound pacing in `conn_state_send`.

Inverse small-network scaling can enlarge rates and bursts (`src/Network/rate_limit.c:174-180`), which is particularly relevant when a small fleet is already saturated. The peer count used for scaling is refreshed on a five-minute metrics tick (`src/Network/network.c:6918-6920`), so it can lag rapid membership changes.

### Resulting churn

- rank storms during popularity changes;
- seek/find cascades while inhaling;
- peer-wide probe bursts while exhaling;
- background work starving foreground reads/writes;
- small-network behavior that becomes more aggressive as capacity pressure rises.

### Required correctness invariants

- Every protocol has explicit recipient, cadence, concurrency, byte, and message budgets.
- Background work is coalesced and paced, with foreground-aware admission.
- Rate limiting covers every inbound message class and has a defined response policy.
- Peer-supplied popularity cannot directly force unbounded promotion or replication.

---

## 7. Discovery, configuration, and identity contribute to instability

### 7.1 Gossip timeout tracking is not connected to live exchanges

The nominal gossip scheduler has timeout state, but live sends do not populate `gossip.active`/`query_table`. The advertised exchange timeout therefore does not track those exchanges. This weakens failure detection and timely repair.

### 7.2 Anti-entropy repairs IDs, not reachability

Anti-entropy exchanges a Bloom digest over ring-member node IDs and offers capped novel IDs (`src/Network/anti_entropy.c:50-93`; `src/Network/network.c:3931-4081`). It does not exchange current addresses or latency evidence.

Offered IDs are inserted through the address-less/zero-latency path (`src/Network/network.c:4033-4039`, `4073-4080`), compounding the ring-0 misclassification problem. Membership convergence is not equivalent to reachable-route convergence.

### 7.3 Important bounds are compile-time rather than generally exposed configuration

Find/Store/Closest/Rank fanout, TTL, ring sizes, request timeout, read-window size, and respiration batching are fixed in code rather than exposed through the general runtime field registry. This makes controlled fleet experiments and emergency mitigation harder.

### 7.4 Default peer authentication is insufficient for hostile deployment

The default `allow_secure=false` leaves TLS peer authentication disabled (`README.md:96-102`). Public-key/ID self-consistency alone does not establish a trusted identity or prevent an attacker from minting many identities.

This is not itself a churn generator, but it permits routing, popularity, and relay state poisoning that can manifest as churn.

---

## 8. Recommended repair order

### Phase 0 — Measure before changing topology

Instrument:

- requested, acknowledged, and verified distinct replica counts;
- total RPCs, unique nodes, duplicate query arrivals, and response bytes per lookup;
- active branches and termination reason per lookup;
- route-choice reason: local, direct HAS, EABF, roulette, or connected fallback;
- ring insertion source, measurement state, re-binning, eviction, and replacement;
- messages and bytes by background protocol;
- foreground latency while background maintenance is active.

Use present, absent, cold, and hot keys under identical churn traces. Runtime measurements, not this static report, should determine fleet-level priority after correctness blockers are fixed.

### Phase 1 — Make storage commitments truthful

- Decouple acceptance from replica forwarding.
- Emit acceptance only after verified commitment.
- Count distinct verified holders.
- Make replica target and forwarding width independent.
- Prevent unsafe last-copy shedding.

### Phase 2 — Make every lookup finite and correctly aggregated

- Add query-wide work and time budgets.
- Add bounded per-node query-ID deduplication.
- Track complete branch state.
- Cancel all outstanding work after verified success.
- Prevent duplicate payload responses from creating additional work.

### Phase 3 — Repair peer-state lifecycle

- Keep unmeasured peers out of ring 0.
- Re-bin on fresh measurements.
- Remove/demote disconnected peers.
- Wire failure recording and replacement.
- Enforce latency/member expiry.

### Phase 4 — Correct discovery/routing semantics

- Require measurable progress for ClosestNodes.
- Implement real target measurement.
- Make FindNode honor its target metric.
- Separate HAS/WANT/NEGATE and activate only maintained EABF paths.

### Phase 5 — Bound background work and secure the inputs

- Scope rank, inhale, and exhale recipients.
- Add per-cycle and global foreground-aware budgets.
- Cover all message types with deliberate inbound/outbound policies.
- Expose experimentally important bounds through validated configuration.
- Require authenticated identities for untrusted deployment and treat popularity as untrusted input.

Only after these corrections should the current overlay be compared fairly with a structured provider-record directory or another storage architecture.

---

## 9. Minimum regression tests

1. **Low-capacity PUT:** establishes the requested number of distinct, verified holders and reports the actual count.
2. **Failed write/verification:** never returns an accepted storage commitment.
3. **Store-then-delete:** cannot delete the last verified copy based on an unverified acknowledgement.
4. **Absent key:** terminates within the query budget without exceeding it and without premature branch failure.
5. **Convergent branches:** each node handles the query once and the origin aggregates all branches correctly.
6. **Successful parallel search:** verified success cancels remaining branches and duplicate data responses are suppressed.
7. **Unknown/stale peer:** is not classified as innermost, is re-binned on measurement, and is removed/replaced after failure.
8. **Closest-node query:** every forward makes the required progress and terminates on convergence/exhaustion.
9. **FindNode:** results are actually ordered/selected by the target metric.
10. **Rank/inhale/exhale cycle:** remains within explicit message, byte, and concurrency budgets while foreground traffic stays within its latency objectives.
11. **EABF lifecycle:** WANT never becomes HAS, confirmed routes expire, and every active level has population and maintenance coverage.

## Conclusion

The current network’s instability is not adequately described as “Meridian fanout is too high.” The implementation contains interacting commitment, completion, peer-lifecycle, and background-budget gaps. Those gaps generate avoidable traffic and storage churn and make genuine node churn more damaging.

The immediate objective should be **truthful storage, finite searches, fresh peer state, and bounded maintenance**. An overlay redesign cannot substitute for those properties.
