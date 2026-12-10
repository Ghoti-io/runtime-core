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
 * The counting allocator and page provider.
 *
 * Each allocation carries a header the size of `max_align_t`, which keeps the
 * payload aligned and records its size, so a free or a realloc can credit
 * exactly what was charged. A base allocation that fails changes no counter.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "account_internal.h"

#include <ghoti.io/runtime-core/b/request.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HEADER (sizeof(max_align_t))

_Static_assert(sizeof(max_align_t) >= sizeof(size_t),
    "the header must hold a size");

static void note_peak(GRCORE_Meter * m, uint64_t value) {
  uint64_t peak = __atomic_load_n(&m->peak, __ATOMIC_RELAXED);
  while (value > peak &&
      !__atomic_compare_exchange_n(
          &m->peak, &peak, value, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
  }
}

static void meter_sub(GRCORE_Meter * m, uint64_t bytes, uint64_t blocks) {
  __atomic_sub_fetch(&m->in_use, bytes, __ATOMIC_RELAXED);
  __atomic_sub_fetch(&m->blocks, blocks, __ATOMIC_RELAXED);
}

void grcore_meter_init(GRCORE_Meter * meter) {
  memset(meter, 0, sizeof *meter);
}

uint64_t grcore_meter_in_use(const GRCORE_Meter * meter) {
  return __atomic_load_n(&meter->in_use, __ATOMIC_RELAXED);
}

uint64_t grcore_meter_peak(const GRCORE_Meter * meter) {
  return __atomic_load_n(&meter->peak, __ATOMIC_RELAXED);
}

uint64_t grcore_meter_blocks(const GRCORE_Meter * meter) {
  return __atomic_load_n(&meter->blocks, __ATOMIC_RELAXED);
}

/* Reserves `add` bytes on the meter if that keeps it within the budget and
 * its reserve. The test and the charge are one compare-and-swap, so threads
 * charging one meter at once (a group's, AD-13) can never take it past the
 * cap together, whichever of them is refused. With no limit there is nothing
 * to test and the bytes are added. Nothing is reserved, and the refusal is
 * counted, when it would pass the cap. A reservation whose allocation then
 * fails is given back with `unreserve`; `in_use` holds it meanwhile, which
 * only a reading taken during the call can see. */
static bool reserve(GRCORE_Counting * c, uint64_t add) {
  uint64_t limit = __atomic_load_n(&c->limit, __ATOMIC_RELAXED);
  if (limit == UINT64_MAX) {
    __atomic_add_fetch(&c->meter->in_use, add, __ATOMIC_RELAXED);
    return true;
  }
  uint64_t reserve_bytes = __atomic_load_n(&c->reserve, __ATOMIC_RELAXED);
  uint64_t cap = reserve_bytes > UINT64_MAX - limit ? UINT64_MAX : limit + reserve_bytes;
  uint64_t now = __atomic_load_n(&c->meter->in_use, __ATOMIC_RELAXED);
  do {
    if (add > cap || now > cap - add) {
      __atomic_add_fetch(&c->refusals, 1, __ATOMIC_RELAXED);
      return false;
    }
  } while (!__atomic_compare_exchange_n(&c->meter->in_use, &now, now + add, 1,
      __ATOMIC_RELAXED, __ATOMIC_RELAXED));
  return true;
}

static void unreserve(GRCORE_Counting * c, uint64_t bytes) {
  __atomic_sub_fetch(&c->meter->in_use, bytes, __ATOMIC_RELAXED);
}

/* After a reservation is kept: the block, the high-water mark, and past the
 * budget the memory request, which the next slow poll turns into a verdict. */
static void kept(GRCORE_Counting * c, uint64_t blocks) {
  __atomic_add_fetch(&c->meter->blocks, blocks, __ATOMIC_RELAXED);
  uint64_t now = __atomic_load_n(&c->meter->in_use, __ATOMIC_RELAXED);
  note_peak(c->meter, now);
  uint64_t limit = __atomic_load_n(&c->limit, __ATOMIC_RELAXED);
  if (c->request_word != NULL && limit != UINT64_MAX && now > limit) {
    __atomic_fetch_or(c->request_word,
        UINT64_C(1) << GRCORE_REQUEST_MEMORY, __ATOMIC_RELEASE);
  }
}

static void * counted_finish(GRCORE_Counting * c, unsigned char * raw,
    size_t size) {
  if (raw == NULL) {
    unreserve(c, size);
    return NULL;
  }
  memcpy(raw, &size, sizeof size);
  kept(c, 1);
  return raw + HEADER;
}

static void * counted_malloc(void * ctx, size_t size) {
  GRCORE_Counting * c = ctx;
  if (size > SIZE_MAX - HEADER) {
    return NULL;
  }
  if (!reserve(c, size)) {
    return NULL;
  }
  const GRCORE_Allocator * b = c->base_allocator;
  return counted_finish(c, b->malloc_fn(b->ctx, size + HEADER), size);
}

static void * counted_calloc(void * ctx, size_t nitems, size_t size) {
  GRCORE_Counting * c = ctx;
  if (size != 0 && nitems > (SIZE_MAX - HEADER) / size) {
    return NULL;
  }
  if (!reserve(c, (uint64_t)nitems * size)) {
    return NULL;
  }
  const GRCORE_Allocator * b = c->base_allocator;
  return counted_finish(
      c, b->calloc_fn(b->ctx, 1, nitems * size + HEADER), nitems * size);
}

static void * counted_realloc(void * ctx, void * ptr, size_t size) {
  GRCORE_Counting * c = ctx;
  if (ptr == NULL) {
    return counted_malloc(ctx, size);
  }
  if (size > SIZE_MAX - HEADER) {
    return NULL;
  }
  const GRCORE_Allocator * b = c->base_allocator;
  unsigned char * raw = (unsigned char *)ptr - HEADER;
  size_t old;
  memcpy(&old, raw, sizeof old);
  if (size > old && !reserve(c, size - old)) {
    return NULL;
  }
  unsigned char * grown = b->realloc_fn(b->ctx, raw, size + HEADER);
  if (grown == NULL) {
    if (size > old) {
      unreserve(c, size - old);
    }
    return NULL;
  }
  memcpy(grown, &size, sizeof size);
  if (size >= old) {
    kept(c, 0);
  } else {
    meter_sub(c->meter, old - size, 0);
  }
  return grown + HEADER;
}

static void counted_free(void * ctx, void * ptr) {
  GRCORE_Counting * c = ctx;
  if (ptr == NULL) {
    return;
  }
  unsigned char * raw = (unsigned char *)ptr - HEADER;
  size_t old;
  memcpy(&old, raw, sizeof old);
  meter_sub(c->meter, old, 1);
  c->base_allocator->free_fn(c->base_allocator->ctx, raw);
}

static void * counted_map(void * ctx, size_t size) {
  GRCORE_Counting * c = ctx;
  if (size == 0 || c->pages.page_size == 0 ||
      size % c->pages.page_size != 0) {
    return NULL;
  }
  if (!reserve(c, size)) {
    return NULL;
  }
  void * p = c->base_pages->map(c->base_pages->ctx, size);
  if (p == NULL) {
    unreserve(c, size);
    return NULL;
  }
  kept(c, 1);
  return p;
}

static void counted_unmap(void * ctx, void * ptr, size_t size) {
  GRCORE_Counting * c = ctx;
  if (ptr == NULL) {
    return;
  }
  c->base_pages->unmap(c->base_pages->ctx, ptr, size);
  meter_sub(c->meter, size, 1);
}

/* Protection changes no byte count, so nothing is charged; the call goes to
 * the provider that made the mapping. */
static bool counted_protect(
    void * ctx, void * ptr, size_t size, GRCORE_PageAccess access) {
  GRCORE_Counting * c = ctx;
  return c->base_pages->protect(c->base_pages->ctx, ptr, size, access);
}

void grcore_counting_init(GRCORE_Counting * counting, GRCORE_Meter * meter,
    const GRCORE_Allocator * base_allocator,
    const GRCORE_PageProvider * base_pages) {
  counting->base_allocator =
      base_allocator != NULL ? base_allocator : grcore_allocator_default();
  counting->base_pages =
      base_pages != NULL ? base_pages : grcore_page_provider_default();
  counting->meter = meter;
  counting->limit = UINT64_MAX;
  counting->reserve = 0;
  counting->refusals = 0;
  counting->request_word = NULL;
  counting->allocator.ctx = counting;
  counting->allocator.malloc_fn = counted_malloc;
  counting->allocator.calloc_fn = counted_calloc;
  counting->allocator.realloc_fn = counted_realloc;
  counting->allocator.free_fn = counted_free;
  counting->pages.size = sizeof counting->pages;
  counting->pages.ctx = counting;
  counting->pages.page_size = counting->base_pages->page_size;
  counting->pages.map = counted_map;
  counting->pages.unmap = counted_unmap;
  /* A base provider whose size ends before `protect` has none. */
  counting->pages.protect = GRCORE_PAGE_PROVIDER_HAS(counting->base_pages, protect) &&
          counting->base_pages->protect != NULL
      ? counted_protect
      : NULL;
}

void grcore_counting_set_limit(
    GRCORE_Counting * counting, uint64_t limit, uint64_t reserve) {
  __atomic_store_n(&counting->reserve, reserve, __ATOMIC_RELAXED);
  __atomic_store_n(&counting->limit, limit, __ATOMIC_RELAXED);
}

uint64_t grcore_counting_limit(const GRCORE_Counting * counting) {
  return __atomic_load_n(&counting->limit, __ATOMIC_RELAXED);
}

uint64_t grcore_counting_reserve(const GRCORE_Counting * counting) {
  return __atomic_load_n(&counting->reserve, __ATOMIC_RELAXED);
}

bool grcore_counting_charge(GRCORE_Counting * counting, uint64_t bytes) {
  if (!reserve(counting, bytes)) {
    return false;
  }
  kept(counting, 0);
  return true;
}

void grcore_counting_force(GRCORE_Counting * counting, uint64_t bytes) {
  uint64_t now = __atomic_add_fetch(&counting->meter->in_use, bytes, __ATOMIC_RELAXED);
  note_peak(counting->meter, now);
}

void grcore_counting_uncharge(GRCORE_Counting * counting, uint64_t bytes) {
  meter_sub(counting->meter, bytes, 0);
}

uint64_t grcore_counting_refusals(const GRCORE_Counting * counting) {
  return __atomic_load_n(&counting->refusals, __ATOMIC_RELAXED);
}
