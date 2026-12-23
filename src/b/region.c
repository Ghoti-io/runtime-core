/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Runtime-core.
 *
 * Ghoti.io Runtime-core is free software: you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License version
 * 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Runtime-core is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * Shared byte regions (RC-10, b/region.h).
 *
 * The group keeps a list of its live regions under its region mutex, which is
 * what a token is looked up in and what the last release takes a region out
 * of; the reference count is changed only under that mutex when it may reach
 * zero, so a lookup never revives a region on its way out. Each region has a
 * mutex of its own that serializes its growth.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "context_internal.h"
#include "group_internal.h"
#include "wait_internal.h"

/* The definitions take their export attribute from the declarations. */
#include <ghoti.io/runtime-core/b/region.h>
#include <ghoti.io/runtime-core/b/shared.h>

#include <string.h>

struct GRCORE_Region {
  GRCORE_Group * group;
  unsigned char * base;
  size_t reserved;   ///< Bytes reserved or mapped; 0 for an external region.
  size_t max_length;
  size_t committed;  ///< Bytes usable and charged (whole pages); under `mutex`.
  size_t length;     ///< Published sequentially consistent; read with acquire
                     ///< or sequentially consistent.
  size_t refs;       ///< Touched only through `__atomic` builtins.
  /** How many contexts have it attached, and whether one of them was not
   *  granted shared memory, which then holds it alone (RC-13); under
   *  `mutex`. */
  size_t attached;
  bool exclusive;
  uint64_t id;
  /** The group's region pages when it was made, which reserved it and
   *  commit it as it grows; NULL when the group's provider mapped it whole. */
  const GRCORE_RegionPages * pages;
  GRCORE_RegionReleaseFn release;
  void * user;
  /** The oldest waiter of each offset that has any (RC-12, wait.c), which
   *  leads to the others at its offset; under `mutex`, which is the waiter
   *  list's critical section. */
  GRCORE_WaitIndex waits;
  GCU_MUTEX_T mutex;
};

/* What a refused allocation through a counting pair was: the budget, or the
 * allocator. */
static GRCORE_Result refusal(const GRCORE_Counting * counting, uint64_t before) {
  return grcore_counting_refusals(counting) > before ? GRCORE_ERR_LIMIT
                                                     : GRCORE_ERR_OOM;
}

static bool round_to_pages(size_t bytes, size_t page, size_t * out) {
  if (bytes > SIZE_MAX - (page - 1u)) {
    return false;
  }
  *out = (bytes + page - 1u) & ~(page - 1u);
  return true;
}

/* Adds the region to its group's list and gives it an id. */
static GRCORE_Result enlist(GRCORE_Group * g, GRCORE_Region * r) {
  GRCORE_Result result = GRCORE_OK;
  GCU_MUTEX_LOCK(g->region_mutex);
  if (g->nregions == g->regions_cap) {
    size_t cap = g->regions_cap == 0 ? 8u : g->regions_cap * 2u;
    const GRCORE_Allocator * a = &g->counting.allocator;
    uint64_t before = grcore_counting_refusals(&g->counting);
    GRCORE_Region ** grown = cap > SIZE_MAX / sizeof *grown
        ? NULL
        : a->malloc_fn(a->ctx, cap * sizeof *grown);
    if (grown == NULL) {
      result = refusal(&g->counting, before);
    } else {
      if (g->nregions != 0) {
        memcpy(grown, g->regions, g->nregions * sizeof *grown);
      }
      a->free_fn(a->ctx, g->regions);
      g->regions = grown;
      g->regions_cap = cap;
    }
  }
  if (result == GRCORE_OK) {
    r->id = ++g->region_next_id;
    g->regions[g->nregions] = r;
    __atomic_store_n(&g->nregions, g->nregions + 1u, __ATOMIC_RELEASE);
  }
  GCU_MUTEX_UNLOCK(g->region_mutex);
  return result;
}

/* Gives back a region's address space, whichever way it was taken. */
static void unreserve(GRCORE_Region * r) {
  if (r->pages != NULL) {
    r->pages->release(r->pages->ctx, r->base, r->reserved);
  } else {
    r->group->pages->unmap(r->group->pages->ctx, r->base, r->reserved);
  }
}

/* Frees the region's memory and record. It is no longer in the list. */
static void destroy(GRCORE_Region * r) {
  GRCORE_Group * g = r->group;
  if (r->reserved == 0) {
    if (r->release != NULL) {
      r->release(r->user, r->base); /* the host's memory, charged to no one here */
    }
  } else {
    if (r->committed != 0) {
      grcore_counting_uncharge(&g->counting, r->committed);
      __atomic_sub_fetch(&g->region_bytes, (uint64_t)r->committed, __ATOMIC_RELAXED);
    }
    unreserve(r);
  }
  GCU_MUTEX_DESTROY(r->mutex);
  g->counting.allocator.free_fn(g->counting.allocator.ctx, r);
}

static GRCORE_Result make(GRCORE_Group * group, size_t length, size_t max_length,
    GRCORE_Region ** out) {
  const GRCORE_Allocator * a = &group->counting.allocator;
  uint64_t before = grcore_counting_refusals(&group->counting);
  GRCORE_Region * r = a->malloc_fn(a->ctx, sizeof *r);
  if (r == NULL) {
    return refusal(&group->counting, before);
  }
  memset(r, 0, sizeof *r);
  if (GCU_MUTEX_CREATE(r->mutex) != 0) {
    a->free_fn(a->ctx, r);
    return GRCORE_ERR_OOM;
  }
  r->group = group;
  r->max_length = max_length;
  r->length = length;
  r->refs = 1;
  r->attached = 0;
  r->exclusive = false;
  *out = r;
  return GRCORE_OK;
}

static void unmake(GRCORE_Region * r) {
  GCU_MUTEX_DESTROY(r->mutex);
  r->group->counting.allocator.free_fn(r->group->counting.allocator.ctx, r);
}

GRCORE_Result grcore_region_create(GRCORE_Group * group, size_t length,
    size_t max_length, GRCORE_Region ** out_region) {
  if (group == NULL || out_region == NULL || max_length == 0 ||
      max_length < length) {
    return GRCORE_ERR_INVALID;
  }
  size_t page = group->pages->page_size;
  size_t reserved;
  size_t charge;
  if (!round_to_pages(max_length, page, &reserved) ||
      !round_to_pages(length, page, &charge)) {
    return GRCORE_ERR_LIMIT;
  }
  GRCORE_Region * r;
  GRCORE_Result result = make(group, length, max_length, &r);
  if (result != GRCORE_OK) {
    return result;
  }
  /* Address space only, through the group's region pages; without them the
   * group's provider maps the whole maximum (b/region.h). The pages are read
   * under the mutex that grcore_group_set_region_pages takes. */
  GCU_MUTEX_LOCK(group->region_mutex);
  r->pages = group->region_pages;
  GCU_MUTEX_UNLOCK(group->region_mutex);
  r->base = r->pages != NULL ? r->pages->reserve(r->pages->ctx, reserved)
                             : group->pages->map(group->pages->ctx, reserved);
  if (r->base == NULL) {
    unmake(r);
    return GRCORE_ERR_OOM;
  }
  r->reserved = reserved;
  if (charge != 0 && !grcore_counting_charge(&group->counting, charge)) {
    unreserve(r);
    unmake(r);
    return GRCORE_ERR_LIMIT;
  }
  if (charge != 0 && r->pages != NULL &&
      !r->pages->commit(r->pages->ctx, r->base, charge)) {
    grcore_counting_uncharge(&group->counting, charge);
    unreserve(r);
    unmake(r);
    return GRCORE_ERR_OOM;
  }
  r->committed = charge;
  __atomic_add_fetch(&group->region_bytes, (uint64_t)charge, __ATOMIC_RELAXED);
  result = enlist(group, r);
  if (result != GRCORE_OK) {
    destroy(r);
    return result;
  }
  *out_region = r;
  return GRCORE_OK;
}

GRCORE_Result grcore_region_create_external(GRCORE_Group * group, void * base,
    size_t length, size_t max_length, GRCORE_RegionReleaseFn release,
    void * user, GRCORE_Region ** out_region) {
  if (group == NULL || base == NULL || out_region == NULL || max_length == 0 ||
      max_length < length || (uintptr_t)base % 8u != 0) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Region * r;
  GRCORE_Result result = make(group, length, max_length, &r);
  if (result != GRCORE_OK) {
    return result;
  }
  r->base = base;
  result = enlist(group, r);
  if (result != GRCORE_OK) {
    unmake(r); /* the host's memory is still the host's: no release */
    return result;
  }
  r->release = release;
  r->user = user;
  *out_region = r;
  return GRCORE_OK;
}

GRCORE_Result grcore_region_retain(GRCORE_Region * region) {
  if (region == NULL) {
    return GRCORE_ERR_INVALID;
  }
  __atomic_add_fetch(&region->refs, 1u, __ATOMIC_RELAXED);
  return GRCORE_OK;
}

void grcore_region_release(GRCORE_Region * region) {
  if (region == NULL) {
    return;
  }
  GRCORE_Group * g = region->group;
  bool last = false;
  GCU_MUTEX_LOCK(g->region_mutex);
  if (__atomic_sub_fetch(&region->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    last = true;
    for (size_t i = 0; i < g->nregions; i++) {
      if (g->regions[i] == region) {
        g->regions[i] = g->regions[g->nregions - 1u];
        __atomic_store_n(&g->nregions, g->nregions - 1u, __ATOMIC_RELEASE);
        break;
      }
    }
  }
  GCU_MUTEX_UNLOCK(g->region_mutex);
  if (last) {
    destroy(region);
  }
}

void * grcore_region_data(const GRCORE_Region * region) {
  return region == NULL ? NULL : region->base;
}

size_t grcore_region_length(const GRCORE_Region * region) {
  return region == NULL ? 0 : __atomic_load_n(&region->length, __ATOMIC_ACQUIRE);
}

size_t grcore_region_length_seq_cst(const GRCORE_Region * region) {
  return region == NULL ? 0 : __atomic_load_n(&region->length, __ATOMIC_SEQ_CST);
}

size_t grcore_region_max_length(const GRCORE_Region * region) {
  return region == NULL ? 0 : region->max_length;
}

GRCORE_Result grcore_region_grow(GRCORE_Region * region, size_t new_length) {
  if (region == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Group * g = region->group;
  GRCORE_Result result = GRCORE_OK;
  GCU_MUTEX_LOCK(region->mutex);
  size_t current = __atomic_load_n(&region->length, __ATOMIC_RELAXED);
  size_t charge = region->committed;
  if (new_length < current) {
    result = GRCORE_ERR_INVALID;
  } else if (new_length > region->max_length) {
    result = GRCORE_ERR_LIMIT;
  } else if (region->reserved != 0 &&
      round_to_pages(new_length, g->pages->page_size, &charge) &&
      charge > region->committed) {
    size_t delta = charge - region->committed;
    if (!grcore_counting_charge(&g->counting, delta)) {
      result = GRCORE_ERR_LIMIT;
    } else if (region->pages != NULL &&
        !region->pages->commit(region->pages->ctx, region->base + region->committed,
            delta)) {
      grcore_counting_uncharge(&g->counting, delta);
      result = GRCORE_ERR_OOM;
    } else {
      region->committed = charge;
      __atomic_add_fetch(&g->region_bytes, (uint64_t)delta, __ATOMIC_RELAXED);
    }
  }
  if (result == GRCORE_OK) {
    /* Usable and charged before it is published. Sequentially consistent, so
     * that growth is in the one order of grcore_region_length_seq_cst and the
     * operations of b/shared.h; the mutex alone gives no such order with a
     * reader that does not take it. */
    __atomic_store_n(&region->length, new_length, __ATOMIC_SEQ_CST);
  }
  GCU_MUTEX_UNLOCK(region->mutex);
  return result;
}

GRCORE_RegionToken grcore_region_token(const GRCORE_Region * region) {
  GRCORE_RegionToken t = {region == NULL ? 0u : region->id};
  return t;
}

GRCORE_Result grcore_region_from_token(GRCORE_Group * group,
    GRCORE_RegionToken token, GRCORE_Region ** out_region) {
  if (group == NULL || out_region == NULL || token.id == 0) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result result = GRCORE_ERR_INVALID;
  GCU_MUTEX_LOCK(group->region_mutex);
  for (size_t i = 0; i < group->nregions; i++) {
    if (group->regions[i]->id == token.id) {
      __atomic_add_fetch(&group->regions[i]->refs, 1u, __ATOMIC_RELAXED);
      *out_region = group->regions[i];
      result = GRCORE_OK;
      break;
    }
  }
  GCU_MUTEX_UNLOCK(group->region_mutex);
  return result;
}

size_t grcore_group_region_count(const GRCORE_Group * group) {
  return group == NULL ? 0 : __atomic_load_n(&group->nregions, __ATOMIC_ACQUIRE);
}

uint64_t grcore_group_region_bytes(const GRCORE_Group * group) {
  return group == NULL ? 0 : __atomic_load_n(&group->region_bytes, __ATOMIC_RELAXED);
}

static bool context_ok(const GRCORE_Context * context) {
  return context != NULL && grcore_context_owned_by_caller(context);
}

/* Whether `context` holds what it attaches alone: what shared memory grants
 * is sharing (RC-13), and a deterministic context is never granted it
 * (RC-15). */
static bool holds_alone(const GRCORE_Context * context) {
  return (context->capabilities & GRCORE_CAPABILITY_SHARED_MEMORY) == 0;
}

/* Whether `context` may not attach `region` now: a context that holds alone
 * is refused one another context holds, and every context is refused one a
 * context holds alone. Called with the region's mutex held. */
static bool held_elsewhere(const GRCORE_Region * region, const GRCORE_Context * context) {
  return region->exclusive || (holds_alone(context) && region->attached != 0);
}

/* A context lets go of a region it had attached. */
static void unattach(GRCORE_Region * region) {
  GCU_MUTEX_LOCK(region->mutex);
  region->attached--;
  region->exclusive = false;
  GCU_MUTEX_UNLOCK(region->mutex);
}

GRCORE_Result grcore_context_region_attach(GRCORE_Context * context,
    GRCORE_Region * region) {
  if (!context_ok(context) || region == NULL || region->group != context->group) {
    return GRCORE_ERR_INVALID;
  }
  for (size_t i = 0; i < context->nregions; i++) {
    if (context->regions[i] == region) {
      return GRCORE_OK;
    }
  }
  /* A context not granted shared memory holds a region alone (RC-13); a
   * deterministic one is never granted it, since shared memory is written by
   * another thread at times no fuel count names (RC-15). Checked first and
   * claimed last, under the region's mutex, so a refused attach claims
   * nothing. */
  GCU_MUTEX_LOCK(region->mutex);
  bool shared = held_elsewhere(region, context);
  GCU_MUTEX_UNLOCK(region->mutex);
  if (shared) {
    return GRCORE_ERR_INVALID;
  }
  if (context->nregions == context->regions_cap) {
    size_t cap = context->regions_cap == 0 ? 4u : context->regions_cap * 2u;
    const GRCORE_Allocator * a = &context->counting.allocator;
    uint64_t before = grcore_counting_refusals(&context->counting);
    GRCORE_Region ** grown = cap > SIZE_MAX / sizeof *grown
        ? NULL
        : a->malloc_fn(a->ctx, cap * sizeof *grown);
    if (grown == NULL) {
      return refusal(&context->counting, before);
    }
    if (context->nregions != 0) {
      memcpy(grown, context->regions, context->nregions * sizeof *grown);
    }
    a->free_fn(a->ctx, context->regions);
    context->regions = grown;
    context->regions_cap = cap;
  }
  GCU_MUTEX_LOCK(region->mutex);
  shared = held_elsewhere(region, context);
  if (!shared) {
    region->attached++;
    region->exclusive = holds_alone(context);
  }
  GCU_MUTEX_UNLOCK(region->mutex);
  if (shared) {
    return GRCORE_ERR_INVALID; // another context attached it meanwhile
  }
  (void)grcore_region_retain(region);
  context->regions[context->nregions++] = region;
  return GRCORE_OK;
}

GRCORE_Result grcore_context_region_detach(GRCORE_Context * context,
    GRCORE_Region * region) {
  /* An interrupted wait is queued on the region by the membership this would
   * end (RC-12): it is abandoned or continued first. */
  if (!context_ok(context) || region == NULL || grcore_wait_on_region(context, region)) {
    return GRCORE_ERR_INVALID;
  }
  for (size_t i = 0; i < context->nregions; i++) {
    if (context->regions[i] == region) {
      context->regions[i] = context->regions[--context->nregions];
      unattach(region);
      grcore_region_release(region);
      return GRCORE_OK;
    }
  }
  return GRCORE_ERR_INVALID;
}

size_t grcore_context_region_count(const GRCORE_Context * context) {
  return context == NULL ? 0 : context->nregions;
}

void grcore_context_regions_free(GRCORE_Context * context) {
  while (context->nregions != 0) {
    GRCORE_Region * region = context->regions[--context->nregions];
    unattach(region);
    grcore_region_release(region);
  }
  const GRCORE_Allocator * a = &context->counting.allocator;
  a->free_fn(a->ctx, context->regions);
  context->regions = NULL;
  context->regions_cap = 0;
}

/* The index's key for an offset a wait may have. Every wait's offset is a
 * multiple of its width, 4 or 8, so the two lowest bits say nothing. */
static uint64_t offset_key(size_t offset) {
  return (uint64_t)offset / 4u;
}

/* The oldest waiter at `offset`, or NULL. The region's mutex is held. */
static GRCORE_WaitNode * oldest_at(const GRCORE_Region * region, size_t offset) {
  return offset % 4u != 0 ? NULL
                          : grcore_wait_index_find(&region->waits, offset_key(offset));
}

GRCORE_Result grcore_region_wait_enqueue(GRCORE_Region * region,
    GRCORE_WaitNode * node, size_t width, uint64_t expected, bool * out_equal) {
  GCU_MUTEX_LOCK(region->mutex);
  size_t length = __atomic_load_n(&region->length, __ATOMIC_ACQUIRE);
  if (node->offset > length || length - node->offset < width) {
    GCU_MUTEX_UNLOCK(region->mutex);
    return GRCORE_ERR_INVALID;
  }
  const unsigned char * at = region->base + node->offset;
  uint64_t value = width == 4
      ? grcore_shared_atomic_load_u32((const uint32_t *)(const void *)at)
      : grcore_shared_atomic_load_u64((const uint64_t *)(const void *)at);
  uint64_t want = width == 4 ? (expected & UINT32_MAX) : expected;
  *out_equal = value == want;
  grcore_wait_point(GRCORE_WAIT_POINT_CHECKED, node);
  if (*out_equal) {
    GRCORE_WaitNode * oldest =
        grcore_wait_index_add(&region->waits, &node->at, node, offset_key(node->offset));
    node->oldest = oldest == NULL;
    if (oldest == NULL) {
      node->qprev = node;
      node->qnext = node;
    } else {
      node->qprev = oldest->qprev;
      node->qnext = oldest;
      oldest->qprev->qnext = node;
      oldest->qprev = node;
    }
    __atomic_store_n(&node->state, GRCORE_WAIT_NODE_QUEUED, __ATOMIC_RELEASE);
  }
  GCU_MUTEX_UNLOCK(region->mutex);
  return GRCORE_OK;
}

/* The one after `node` at its offset, or NULL for the newest. */
static GRCORE_WaitNode * next_at(const GRCORE_WaitNode * node) {
  return node->qnext->oldest ? NULL : node->qnext;
}

/* Takes `node` off the queue. The region's mutex is held. */
static void unlink_waiter(GRCORE_Region * region, GRCORE_WaitNode * node) {
  if (node->oldest) {
    GRCORE_WaitNode * next = next_at(node);
    if (next == NULL) {
      grcore_wait_index_remove(&region->waits, &node->at);
    } else {
      grcore_wait_index_replace(&region->waits, &node->at, &next->at);
      next->oldest = true;
    }
    node->oldest = false;
  }
  node->qprev->qnext = node->qnext;
  node->qnext->qprev = node->qprev;
  node->qprev = NULL;
  node->qnext = NULL;
}

bool grcore_region_wait_dequeue(GRCORE_Region * region, GRCORE_WaitNode * node) {
  GCU_MUTEX_LOCK(region->mutex);
  bool queued = __atomic_load_n(&node->state, __ATOMIC_ACQUIRE) == GRCORE_WAIT_NODE_QUEUED;
  if (queued) {
    unlink_waiter(region, node);
    __atomic_store_n(&node->state, GRCORE_WAIT_NODE_IDLE, __ATOMIC_RELEASE);
  }
  GCU_MUTEX_UNLOCK(region->mutex);
  return queued;
}

void grcore_region_wait_notify(GRCORE_Region * region, size_t offset,
    size_t count, const GRCORE_Port * from, size_t * out_woken) {
  size_t woken = 0;
  GCU_MUTEX_LOCK(region->mutex);
  GRCORE_WaitNode * n = count == 0 ? NULL : oldest_at(region, offset);
  while (n != NULL && woken < count) {
    GRCORE_WaitNode * next = next_at(n);
    unlink_waiter(region, n);
    n->own = from != NULL && n->port == from;
    /* Before the wake, so that a waiter that sees its port's condition
     * signalled sees the state too. The node and its port stay until the
     * wake is done: a waiter that sees the mark passes through this mutex
     * before it uses the node again or returns (b/wait.c). */
    __atomic_store_n(&n->state, GRCORE_WAIT_NODE_NOTIFIED, __ATOMIC_RELEASE);
    grcore_wait_point(GRCORE_WAIT_POINT_MARKED, n);
    if (n->async) {
      grcore_port_wait_resolve(n->port, n);
    } else {
      grcore_port_wait_wake(n->port, n);
    }
    woken++;
    n = next;
  }
  GCU_MUTEX_UNLOCK(region->mutex);
  *out_woken = woken;
}

GRCORE_Result grcore_region_notify(GRCORE_Region * region,
    size_t offset, size_t count, size_t * out_woken) {
  if (region == NULL) {
    return GRCORE_ERR_INVALID;
  }
  size_t woken = 0;
  grcore_region_wait_notify(region, offset, count, NULL, &woken);
  if (out_woken != NULL) {
    *out_woken = woken;
  }
  return GRCORE_OK;
}

size_t grcore_region_waiters(GRCORE_Region * region, size_t offset) {
  if (region == NULL) {
    return 0;
  }
  size_t count = 0;
  GCU_MUTEX_LOCK(region->mutex);
  for (const GRCORE_WaitNode * n = oldest_at(region, offset); n != NULL; n = next_at(n)) {
    count++;
  }
  GCU_MUTEX_UNLOCK(region->mutex);
  return count;
}

/* The region pages of the default provider: PROT_NONE then mprotect, or
 * MEM_RESERVE then MEM_COMMIT (page.c); a reservation is released as the
 * default provider unmaps a mapping. */
static void * default_reserve(void * ctx, size_t size) {
  (void)ctx;
  return grcore_page_reserve(size);
}

static bool default_commit(void * ctx, void * ptr, size_t size) {
  (void)ctx;
  return grcore_page_commit(ptr, size);
}

static void default_release(void * ctx, void * ptr, size_t size) {
  (void)ctx;
  const GRCORE_PageProvider * p = grcore_page_provider_default();
  p->unmap(p->ctx, ptr, size);
}

static const GRCORE_RegionPages default_region_pages = {
    NULL, default_reserve, default_commit, default_release};

const GRCORE_RegionPages * grcore_region_pages_default(void) {
  return &default_region_pages;
}

GRCORE_Result grcore_group_set_region_pages(
    GRCORE_Group * group, const GRCORE_RegionPages * pages) {
  if (group == NULL || (pages != NULL && (pages->reserve == NULL ||
                                          pages->commit == NULL ||
                                          pages->release == NULL))) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result result = GRCORE_OK;
  GCU_MUTEX_LOCK(group->region_mutex);
  if (group->nregions != 0) {
    result = GRCORE_ERR_INVALID;
  } else if (pages != NULL) {
    group->region_pages = pages;
  } else {
    group->region_pages = group->pages == grcore_page_provider_default()
        ? grcore_region_pages_default()
        : NULL;
  }
  GCU_MUTEX_UNLOCK(group->region_mutex);
  return result;
}
