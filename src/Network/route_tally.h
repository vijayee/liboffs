#ifndef OFFS_ROUTE_TALLY_H
#define OFFS_ROUTE_TALLY_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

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
