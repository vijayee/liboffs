//
// Created by victor on 5/15/25.
//

#include "wanted_list.h"
#include "../Util/allocator.h"
#include "../RefCounter/refcounter.h"

/* Release one requester node: notify ownership bookkeeping — the requester
   stream reference (moved in from the NETWORK_LOCAL_FIND_BLOCK payload) is
   dropped through the stream's own destructor, which frees the stream (and
   its embedded actor) when this was the last reference. */
static void _wanted_requester_release(wanted_requester_t* req) {
  if (req == NULL) return;
  if (req->owner != NULL && req->owner_destructor != NULL) {
    req->owner_destructor(req->owner);
  }
  free(req);
}

wanted_list_t* wanted_list_create(void) {
  wanted_list_t* wl = get_clear_memory(sizeof(wanted_list_t));
  size_t bloom_size;
  uint32_t hash_count;
  bloom_filter_optimal_size(10000, 0.01, &bloom_size, &hash_count);
  if (bloom_size < WANTED_BLOOM_SIZE) bloom_size = WANTED_BLOOM_SIZE;
  if (hash_count < WANTED_BLOOM_HASHES) hash_count = WANTED_BLOOM_HASHES;
  wl->bloom = bloom_filter_create(bloom_size, hash_count);
  wl->entries = NULL;
  wl->entry_count = 0;
  return wl;
}

void wanted_list_destroy(wanted_list_t* wl) {
  if (wl == NULL) return;
  wanted_entry_t* entry = wl->entries;
  while (entry != NULL) {
    wanted_entry_t* next = entry->next;
    if (entry->hash != NULL) buffer_destroy(entry->hash);
    wanted_requester_t* req = entry->requesters;
    while (req != NULL) {
      wanted_requester_t* next_req = req->next;
      _wanted_requester_release(req);
      req = next_req;
    }
    free(entry);
    entry = next;
  }
  bloom_filter_destroy(wl->bloom);
  free(wl);
}

bool wanted_list_check(wanted_list_t* wl, buffer_t* hash) {
  if (wl == NULL) return false;
  return bloom_filter_contains(wl->bloom, hash->data, hash->size);
}

wanted_entry_t* wanted_list_find(wanted_list_t* wl, buffer_t* hash) {
  if (wl == NULL) return NULL;
  wanted_entry_t* entry = wl->entries;
  while (entry != NULL) {
    if (buffer_compare(entry->hash, hash) == 0) return entry;
    entry = entry->next;
  }
  return NULL;
}

void wanted_list_add(wanted_list_t* wl, buffer_t* hash, actor_t* actor,
                     stream_t* owner, uint64_t deadline_ms,
                     uint8_t verify_only) {
  /* The caller moves the adopted in-flight requester stream reference into
     this node — record the release path NOW, before anything else can drop
     the reference. */
  void (*owner_destructor)(stream_t*) =
      (owner != NULL) ? owner->destructor : NULL;
  wanted_entry_t* entry = wanted_list_find(wl, hash);
  if (entry != NULL) {
    /* Entry exists — prepend requester. Preserve the existing deadline (the
       first requester set it; a late joiner shouldn't extend it). */
    wanted_requester_t* req = get_clear_memory(sizeof(wanted_requester_t));
    req->actor = actor;
    req->owner = owner;
    req->owner_destructor = owner_destructor;
    req->next = entry->requesters;
    entry->requesters = req;
    /* Propagate verify mode: a verify-only requester joining an existing
       entry must not inherit a re-store that refills the shed. Safe for the
       stream requester too — the found result is still notified with its
       block attached; it only loses the opportunistic local re-store. */
    if (verify_only) entry->verify_only = 1;
  } else {
    /* New entry */
    if (hash != NULL && hash->data != NULL && hash->size > 0) {
      bloom_filter_add(wl->bloom, hash->data, hash->size);
    }
    entry = get_clear_memory(sizeof(wanted_entry_t));
    entry->hash = REFERENCE(hash, buffer_t);
    entry->deadline_ms = deadline_ms;
    entry->verify_only = verify_only;
    entry->fanout_count = 0;
    entry->not_found_count = 0;
    wanted_requester_t* req = get_clear_memory(sizeof(wanted_requester_t));
    req->actor = actor;
    req->owner = owner;
    req->owner_destructor = owner_destructor;
    req->next = NULL;
    entry->requesters = req;
    entry->next = wl->entries;
    wl->entries = entry;
    wl->entry_count++;
  }
}

wanted_entry_t* wanted_list_get(wanted_list_t* wl, buffer_t* hash) {
  return wanted_list_find(wl, hash);
}

size_t wanted_list_sweep(wanted_list_t* wl, uint64_t now_ms,
                         wanted_list_sweep_cb cb, void* user_data) {
  if (wl == NULL) return 0;
  size_t swept = 0;
  wanted_entry_t** current = &wl->entries;
  while (*current != NULL) {
    wanted_entry_t* entry = *current;
    if (entry->deadline_ms != 0 && entry->deadline_ms <= now_ms) {
      /* Expired — unlink, hand (hash, requesters) to the callback, then free
         the entry. The callback owns `requesters` (must free each requester).
         The callback may REFERENCE `hash` to keep it alive beyond the callback;
         the buffer_destroy below decrements the refcount, so REFERENCE nets
         +1 for the callback's result. See audit #5/#9. */
      *current = entry->next;
      wl->entry_count--;
      if (cb != NULL) {
        cb(entry->hash, entry->requesters, entry->message_id, user_data);
      } else {
        /* No callback — free the requesters ourselves (caller opted out). */
        wanted_requester_list_destroy(entry->requesters);
      }
      buffer_destroy(entry->hash);
      free(entry);
      swept++;
    } else {
      current = &entry->next;
    }
  }
  return swept;
}

wanted_requester_t* wanted_list_remove(wanted_list_t* wl, buffer_t* hash) {
  wanted_entry_t** current = &wl->entries;
  while (*current != NULL) {
    if (buffer_compare((*current)->hash, hash) == 0) {
      wanted_entry_t* entry = *current;
      *current = entry->next;
      wl->entry_count--;
      wanted_requester_t* requesters = entry->requesters;
      buffer_destroy(entry->hash);
      free(entry);
      /* Note: bloom filters don't support deletion.
       * False positives from stale bloom entries just mean
       * a redundant FindBlock that resolves quickly. The bloom is
       * never rebuilt — the false positive rate stays low while
       * the wanted_list is small, which it is given short
       * per-request deadlines. See audit #33. */
      return requesters;
    }
    current = &(*current)->next;
  }
  return NULL;
}

void wanted_requester_list_destroy(wanted_requester_t* requesters) {
  while (requesters != NULL) {
    wanted_requester_t* next = requesters->next;
    _wanted_requester_release(requesters);
    requesters = next;
  }
}

void wanted_list_prune_requester(wanted_list_t* wl, const actor_t* actor) {
  if (wl == NULL || actor == NULL) return;
  wanted_entry_t** current = &wl->entries;
  while (*current != NULL) {
    wanted_entry_t* entry = *current;
    /* Unlink every requester node that matches, releasing them as we go. */
    wanted_requester_t** req = &entry->requesters;
    while (*req != NULL) {
      if ((*req)->actor == actor) {
        wanted_requester_t* dead = *req;
        *req = dead->next;
        _wanted_requester_release(dead);
      } else {
        req = &(*req)->next;
      }
    }
    if (entry->requesters == NULL) {
      /* The dying stream was the only requester — drop the whole entry so the
         sweep never notifies nothing and the search stops being tracked. */
      *current = entry->next;
      wl->entry_count--;
      buffer_destroy(entry->hash);
      free(entry);
    } else {
      current = &entry->next;
    }
  }
}

/* Phase 2 (§2.4, wanted_list.h). The no-entry/over-capacity paths leave the
   child table EMPTY (child_count == 0, legacy flat mode) rather than a
   partial table — a partial table could never reach
   child_terminal_count >= child_count for the dropped branches and would
   strand the search until the deadline sweep. Duplicate child ids (not
   produced by today's routing, defensive) collapse into one slot. */
void wanted_list_record_children(wanted_list_t* wl, buffer_t* hash,
                                 const node_id_t* child_ids,
                                 uint8_t child_count) {
  if (wl == NULL || hash == NULL || child_ids == NULL) return;
  wanted_entry_t* entry = wanted_list_find(wl, hash);
  if (entry == NULL) return;
  if (child_count == 0 || child_count > WANTED_CHILDREN_MAX) {
    /* Flat fallback (wanted_list.h): empty table keeps the legacy
       threshold; also clears a stale table from an earlier fan-out. */
    entry->child_count = 0;
    entry->child_terminal_count = 0;
    return;
  }
  entry->child_count = 0;
  entry->child_terminal_count = 0;
  for (uint8_t index = 0; index < child_count; index++) {
    const node_id_t* candidate = &child_ids[index];
    bool already_recorded = false;
    for (uint8_t slot = 0; slot < entry->child_count; slot++) {
      if (node_id_equals(&entry->children[slot], candidate)) {
        already_recorded = true;
        break;
      }
    }
    if (already_recorded) continue;
    entry->children[entry->child_count] = *candidate;
    entry->child_terminal[entry->child_count] = 0;
    entry->child_count++;
  }
}

/* Phase 2 (§2.4, wanted_list.h): mark one recorded child terminal.
   Idempotent — a re-arrival from an already-terminal subtree returns true
   without re-marking, keeping the arrival attributed to that child instead
   of counting against the legacy flat threshold. */
bool wanted_list_mark_child_terminal(wanted_list_t* wl, buffer_t* hash,
                                     const node_id_t* child_id) {
  if (wl == NULL || hash == NULL || child_id == NULL) return false;
  wanted_entry_t* entry = wanted_list_find(wl, hash);
  if (entry == NULL || entry->child_count == 0) return false;
  for (uint8_t slot = 0; slot < entry->child_count; slot++) {
    if (!node_id_equals(&entry->children[slot], child_id)) continue;
    if (!entry->child_terminal[slot]) {
      entry->child_terminal[slot] = 1;
      entry->child_terminal_count++;
    }
    return true;
  }
  /* Unknown child — not attributed; the caller falls back to the flat
     threshold. */
  return false;
}

bool wanted_list_children_all_terminal(wanted_entry_t* entry) {
  if (entry == NULL || entry->child_count == 0) return false;
  return entry->child_terminal_count >= entry->child_count;
}
