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

/*
 * The persistent-handle table (RC-6, b/persistent.h).
 */

#include <ghoti.io/runtime-core/macros.h>

#include "context_internal.h"

#include <ghoti.io/runtime-core/b/budget.h>
#include <ghoti.io/runtime-core/b/options.h>
#include <ghoti.io/runtime-core/b/persistent.h>

#include <stdint.h>
#include <string.h>

enum { ENTRY_FREE = 0, ENTRY_LIVE, ENTRY_REVOKED };

struct GRCORE_PersistentEntry {
  uint64_t word;          ///< LIVE: the value; FREE: the next free index (or UINT32_MAX).
  uint64_t generation;    ///< The generation of the token issued for this use.
  const GRCORE_ValueCodec * codec;
  uint8_t state;
  uint8_t young;          ///< The index is on the young list.
};

typedef struct GRCORE_PersistentEntry Entry;

static bool usable(const GRCORE_Context * context) {
  return context != NULL && grcore_context_owned_by_caller(context);
}

/** The entry a token names in any state, or NULL when the token is stale. */
static Entry * lookup(const GRCORE_Context * context, GRCORE_Persistent p) {
  if (p.generation == 0 || p.reserved != 0 || p.index >= context->persistent_used) {
    return NULL;
  }
  Entry * e = &context->persistent[p.index];
  return e->generation == p.generation && e->state != ENTRY_FREE ? e : NULL;
}

/** Doubles the table and the young list together, so a push never fails. */
static GRCORE_Result grow(GRCORE_Context * context) {
  uint32_t capacity = context->persistent_capacity == 0
      ? 16u
      : context->persistent_capacity * 2u;
  if (capacity <= context->persistent_capacity) {
    return GRCORE_ERR_LIMIT;
  }
  const GRCORE_Allocator * a = &context->counting.allocator;
  uint64_t refusals = grcore_counting_refusals(&context->counting);
  Entry * entries = a->malloc_fn(a->ctx, (size_t)capacity * sizeof *entries);
  uint32_t * young = entries == NULL
      ? NULL
      : a->malloc_fn(a->ctx, (size_t)capacity * sizeof *young);
  if (young == NULL) {
    if (entries != NULL) {
      a->free_fn(a->ctx, entries);
    }
    return grcore_counting_refusals(&context->counting) > refusals
        ? GRCORE_ERR_LIMIT
        : GRCORE_ERR_OOM;
  }
  if (context->persistent_used != 0) {
    memcpy(entries, context->persistent,
        (size_t)context->persistent_used * sizeof *entries);
  }
  if (context->persistent_young_count != 0) {
    memcpy(young, context->persistent_young,
        (size_t)context->persistent_young_count * sizeof *young);
  }
  if (context->persistent != NULL) {
    a->free_fn(a->ctx, context->persistent);
  }
  if (context->persistent_young != NULL) {
    a->free_fn(a->ctx, context->persistent_young);
  }
  context->persistent = entries;
  context->persistent_young = young;
  context->persistent_capacity = capacity;
  context->persistent_young_capacity = capacity;
  return GRCORE_OK;
}

static void mark_young(GRCORE_Context * context, uint32_t index) {
  Entry * e = &context->persistent[index];
  if (!e->young) {
    e->young = 1;
    context->persistent_young[context->persistent_young_count++] = index;
  }
}

GRCORE_Result grcore_persistent_create(GRCORE_Context * context,
    const GRCORE_ValueCodec * codec, uint64_t word, GRCORE_Persistent * out) {
  if (!usable(context) || out == NULL || context->tearing_down ||
      (codec != NULL && !grcore_value_codec_valid(codec))) {
    return GRCORE_ERR_INVALID;
  }
  if (context->persistent_live >= context->persistent_limit) {
    return GRCORE_ERR_LIMIT;
  }
  uint32_t index;
  if (context->persistent_free != UINT32_MAX) {
    index = context->persistent_free;
  } else {
    if (context->persistent_used == context->persistent_capacity) {
      GRCORE_Result r = grow(context);
      if (r != GRCORE_OK) {
        return r;
      }
    }
    index = context->persistent_used;
    Entry * fresh = &context->persistent[index];
    memset(fresh, 0, sizeof *fresh);
    context->persistent_used++;
  }
  Entry * e = &context->persistent[index];
  if (index == context->persistent_free) {
    context->persistent_free = (uint32_t)e->word;
  }
  e->word = word;
  e->generation = ++context->persistent_generation;
  e->codec = codec;
  e->state = ENTRY_LIVE;
  mark_young(context, index);
  context->persistent_live++;
  out->generation = e->generation;
  out->index = index;
  out->reserved = 0;
  return GRCORE_OK;
}

GRCORE_Result grcore_persistent_get(GRCORE_Context * context,
    GRCORE_Persistent persistent, uint64_t * out_word) {
  if (!usable(context) || out_word == NULL) {
    return GRCORE_ERR_INVALID;
  }
  Entry * e = lookup(context, persistent);
  if (e == NULL || e->state != ENTRY_LIVE) {
    return GRCORE_ERR_INVALID;
  }
  *out_word = e->word;
  return GRCORE_OK;
}

GRCORE_Result grcore_persistent_set(GRCORE_Context * context,
    GRCORE_Persistent persistent, uint64_t word) {
  if (!usable(context)) {
    return GRCORE_ERR_INVALID;
  }
  Entry * e = lookup(context, persistent);
  if (e == NULL || e->state != ENTRY_LIVE) {
    return GRCORE_ERR_INVALID;
  }
  e->word = word;
  mark_young(context, persistent.index);
  return GRCORE_OK;
}

GRCORE_Result grcore_persistent_release(
    GRCORE_Context * context, GRCORE_Persistent persistent) {
  if (!usable(context)) {
    return GRCORE_ERR_INVALID;
  }
  Entry * e = lookup(context, persistent);
  if (e == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (e->state == ENTRY_LIVE) {
    context->persistent_live--;
  } else {
    context->persistent_revoked--;
  }
  /* The generation stays, so the old token keeps failing until the slot is
   * reused under a new one. */
  e->state = ENTRY_FREE;
  e->codec = NULL;
  e->word = context->persistent_free;
  context->persistent_free = persistent.index;
  return GRCORE_OK;
}

static void revoke_entry(GRCORE_Context * context, Entry * e) {
  e->state = ENTRY_REVOKED;
  e->word = 0;
  e->codec = NULL;
  context->persistent_live--;
  context->persistent_revoked++;
}

GRCORE_Result grcore_persistent_revoke(
    GRCORE_Context * context, GRCORE_Persistent persistent) {
  if (!usable(context)) {
    return GRCORE_ERR_INVALID;
  }
  Entry * e = lookup(context, persistent);
  if (e == NULL || e->state != ENTRY_LIVE) {
    return GRCORE_ERR_INVALID;
  }
  revoke_entry(context, e);
  return GRCORE_OK;
}

size_t grcore_persistent_revoke_all(GRCORE_Context * context) {
  if (!usable(context)) {
    return 0;
  }
  size_t n = 0;
  for (uint32_t i = 0; i < context->persistent_used; i++) {
    if (context->persistent[i].state == ENTRY_LIVE) {
      revoke_entry(context, &context->persistent[i]);
      n++;
    }
  }
  return n;
}

GRCORE_PersistentStatus grcore_persistent_status(
    const GRCORE_Context * context, GRCORE_Persistent persistent) {
  if (!usable(context)) {
    return GRCORE_PERSISTENT_RELEASED;
  }
  const Entry * e = lookup(context, persistent);
  if (e == NULL) {
    return GRCORE_PERSISTENT_RELEASED;
  }
  return e->state == ENTRY_LIVE ? GRCORE_PERSISTENT_LIVE
                                : GRCORE_PERSISTENT_REVOKED;
}

size_t grcore_persistent_live_count(const GRCORE_Context * context) {
  return context == NULL ? 0u : context->persistent_live;
}

size_t grcore_persistent_revoked_count(const GRCORE_Context * context) {
  return context == NULL ? 0u : context->persistent_revoked;
}

GRCORE_Result grcore_context_set_persistent_limit(
    GRCORE_Context * context, uint32_t limit) {
  if (!usable(context)) {
    return GRCORE_ERR_INVALID;
  }
  if (limit > GRCORE_PERSISTENT_LIMIT_MAX) {
    return GRCORE_ERR_LIMIT;
  }
  context->persistent_limit =
      limit == 0 ? GRCORE_PERSISTENT_LIMIT_DEFAULT : limit;
  return GRCORE_OK;
}

uint32_t grcore_context_persistent_limit(const GRCORE_Context * context) {
  return context == NULL ? GRCORE_PERSISTENT_LIMIT_DEFAULT
                         : context->persistent_limit;
}

static void visit(GRCORE_Context * context, Entry * e,
    const GRCORE_RootVisitor * visitor) {
  context->root_codec = e->codec;
  visitor->slot(visitor->user, &e->word);
}

void grcore_persistent_enumerate(
    GRCORE_Context * context, const GRCORE_RootVisitor * visitor) {
  if (visitor->slot == NULL) {
    return;
  }
  for (uint32_t i = 0; i < context->persistent_used; i++) {
    if (context->persistent[i].state == ENTRY_LIVE) {
      visit(context, &context->persistent[i], visitor);
    }
  }
  context->root_codec = NULL;
}

GRCORE_Result grcore_context_enumerate_persistent(
    GRCORE_Context * context, const GRCORE_RootVisitor * visitor) {
  if (!usable(context) || visitor == NULL) {
    return GRCORE_ERR_INVALID;
  }
  grcore_persistent_enumerate(context, visitor);
  return GRCORE_OK;
}

GRCORE_Result grcore_context_enumerate_young_persistent(
    GRCORE_Context * context, const GRCORE_RootVisitor * visitor) {
  if (!usable(context) || visitor == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (visitor->slot != NULL) {
    for (uint32_t k = 0; k < context->persistent_young_count; k++) {
      Entry * e = &context->persistent[context->persistent_young[k]];
      if (e->state == ENTRY_LIVE) {
        visit(context, e, visitor);
      }
    }
  }
  context->root_codec = NULL;
  return GRCORE_OK;
}

size_t grcore_persistent_young_count(const GRCORE_Context * context) {
  return context == NULL ? 0u : context->persistent_young_count;
}

GRCORE_Result grcore_persistent_age(GRCORE_Context * context) {
  if (!usable(context)) {
    return GRCORE_ERR_INVALID;
  }
  for (uint32_t k = 0; k < context->persistent_young_count; k++) {
    context->persistent[context->persistent_young[k]].young = 0;
  }
  context->persistent_young_count = 0;
  return GRCORE_OK;
}

void grcore_persistent_free(GRCORE_Context * context) {
  const GRCORE_Allocator * a = &context->counting.allocator;
  if (context->persistent != NULL) {
    a->free_fn(a->ctx, context->persistent);
  }
  if (context->persistent_young != NULL) {
    a->free_fn(a->ctx, context->persistent_young);
  }
  context->persistent = NULL;
  context->persistent_young = NULL;
  context->persistent_capacity = 0;
  context->persistent_young_capacity = 0;
  context->persistent_used = 0;
  context->persistent_live = 0;
  context->persistent_revoked = 0;
  context->persistent_young_count = 0;
  context->persistent_free = UINT32_MAX;
}
