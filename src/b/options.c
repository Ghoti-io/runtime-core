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
 * Context options.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "options_internal.h"

#include <ghoti.io/runtime-core/b/options.h>

#include <stdlib.h>
#include <string.h>

typedef struct Entry {
  const GRCORE_Key * key;
  size_t size;
  void * bytes;
} Entry;

struct GRCORE_Options {
  const GRCORE_Allocator * allocator;
  uint64_t fuel;
  uint64_t memory_bytes;
  uint64_t memory_reserve;
  uint64_t guest_depth;
  uint64_t native_depth;
  uint64_t native_stack_bytes;
  bool index_masking;
  uint32_t persistent_limit;
  bool deterministic;
  GRCORE_Capabilities capabilities;
  Entry * entries;
  size_t count;
};

GRCORE_Result grcore_options_create(
    const GRCORE_Allocator * allocator, GRCORE_Options ** out_options) {
  if (out_options == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (allocator == NULL) {
    allocator = grcore_allocator_default();
  }
  GRCORE_Options * o = allocator->malloc_fn(allocator->ctx, sizeof *o);
  if (o == NULL) {
    return GRCORE_ERR_OOM;
  }
  o->allocator = allocator;
  o->fuel = GRCORE_UNLIMITED;
  o->memory_bytes = GRCORE_UNLIMITED;
  o->memory_reserve = GRCORE_DEFAULT_MEMORY_RESERVE;
  o->guest_depth = GRCORE_UNLIMITED;
  o->native_depth = GRCORE_UNLIMITED;
  o->native_stack_bytes = GRCORE_UNLIMITED;
  o->index_masking = true;
  o->persistent_limit = GRCORE_PERSISTENT_LIMIT_DEFAULT;
  o->deterministic = false;
  o->capabilities = 0;
  o->entries = NULL;
  o->count = 0;
  *out_options = o;
  return GRCORE_OK;
}

void grcore_options_destroy(GRCORE_Options * options) {
  if (options == NULL) {
    return;
  }
  const GRCORE_Allocator * a = options->allocator;
  for (size_t i = 0; i < options->count; i++) {
    a->free_fn(a->ctx, options->entries[i].bytes);
  }
  a->free_fn(a->ctx, options->entries);
  a->free_fn(a->ctx, options);
}

#define SETTER(name, field)                                                    \
  GRCORE_Result grcore_options_set_##name(                                     \
      GRCORE_Options * options, uint64_t value) {                              \
    if (options == NULL) {                                                     \
      return GRCORE_ERR_INVALID;                                               \
    }                                                                          \
    options->field = value;                                                    \
    return GRCORE_OK;                                                          \
  }                                                                            \
  uint64_t grcore_options_get_##name(const GRCORE_Options * options) {         \
    return options == NULL ? GRCORE_UNLIMITED : options->field;                \
  }

SETTER(fuel, fuel)
SETTER(memory_bytes, memory_bytes)

GRCORE_Result grcore_options_set_memory_reserve(
    GRCORE_Options * options, uint64_t bytes) {
  if (options == NULL) {
    return GRCORE_ERR_INVALID;
  }
  options->memory_reserve = bytes;
  return GRCORE_OK;
}

uint64_t grcore_options_get_memory_reserve(const GRCORE_Options * options) {
  return options == NULL ? GRCORE_DEFAULT_MEMORY_RESERVE
                         : options->memory_reserve;
}

SETTER(guest_depth, guest_depth)
SETTER(native_depth, native_depth)
SETTER(native_stack_bytes, native_stack_bytes)

GRCORE_Result grcore_options_set_index_masking(
    GRCORE_Options * options, bool enabled) {
  if (options == NULL) {
    return GRCORE_ERR_INVALID;
  }
  options->index_masking = enabled;
  return GRCORE_OK;
}

bool grcore_options_get_index_masking(const GRCORE_Options * options) {
  return options == NULL || options->index_masking;
}

GRCORE_Result grcore_options_set_persistent_limit(
    GRCORE_Options * options, uint32_t limit) {
  if (options == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (limit > GRCORE_PERSISTENT_LIMIT_MAX) {
    return GRCORE_ERR_LIMIT;
  }
  options->persistent_limit =
      limit == 0 ? GRCORE_PERSISTENT_LIMIT_DEFAULT : limit;
  return GRCORE_OK;
}

uint32_t grcore_options_get_persistent_limit(const GRCORE_Options * options) {
  return options == NULL ? GRCORE_PERSISTENT_LIMIT_DEFAULT
                         : options->persistent_limit;
}

static Entry * find(const GRCORE_Options * options, const GRCORE_Key * key) {
  for (size_t i = 0; i < options->count; i++) {
    if (options->entries[i].key == key) {
      return &options->entries[i];
    }
  }
  return NULL;
}

GRCORE_Result grcore_options_set_keyed(GRCORE_Options * options,
    const GRCORE_Key * key, const void * bytes, size_t size) {
  if (options == NULL || key == NULL || (bytes == NULL && size > 0)) {
    return GRCORE_ERR_INVALID;
  }
  const GRCORE_Allocator * a = options->allocator;
  Entry * existing = find(options, key);
  if (size == 0) {
    if (existing != NULL) {
      a->free_fn(a->ctx, existing->bytes);
      size_t index = (size_t)(existing - options->entries);
      memmove(existing, existing + 1,
          (options->count - index - 1) * sizeof *existing);
      options->count--;
    }
    return GRCORE_OK;
  }
  void * copy = a->malloc_fn(a->ctx, size);
  if (copy == NULL) {
    return GRCORE_ERR_OOM;
  }
  memcpy(copy, bytes, size);
  if (existing != NULL) {
    a->free_fn(a->ctx, existing->bytes);
    existing->bytes = copy;
    existing->size = size;
    return GRCORE_OK;
  }
  Entry * grown = a->realloc_fn(
      a->ctx, options->entries, (options->count + 1) * sizeof *grown);
  if (grown == NULL) {
    a->free_fn(a->ctx, copy);
    return GRCORE_ERR_OOM;
  }
  options->entries = grown;
  grown[options->count].key = key;
  grown[options->count].size = size;
  grown[options->count].bytes = copy;
  options->count++;
  return GRCORE_OK;
}

GRCORE_Result grcore_options_get_keyed(const GRCORE_Options * options,
    const GRCORE_Key * key, const void ** out_bytes, size_t * out_size) {
  if (options == NULL || key == NULL || out_bytes == NULL ||
      out_size == NULL) {
    return GRCORE_ERR_INVALID;
  }
  const Entry * e = find(options, key);
  *out_bytes = e != NULL ? e->bytes : NULL;
  *out_size = e != NULL ? e->size : 0;
  return GRCORE_OK;
}

GRCORE_Result grcore_options_clone(const GRCORE_Options * source,
    const GRCORE_Allocator * allocator, GRCORE_Options ** out_options) {
  if (out_options == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Options * o;
  GRCORE_Result r = grcore_options_create(allocator, &o);
  if (r != GRCORE_OK) {
    return r;
  }
  if (source != NULL) {
    o->fuel = source->fuel;
    o->memory_bytes = source->memory_bytes;
    o->memory_reserve = source->memory_reserve;
    o->guest_depth = source->guest_depth;
    o->native_depth = source->native_depth;
    o->native_stack_bytes = source->native_stack_bytes;
    o->index_masking = source->index_masking;
    o->persistent_limit = source->persistent_limit;
    o->deterministic = source->deterministic;
    o->capabilities = source->capabilities;
    for (size_t i = 0; i < source->count; i++) {
      r = grcore_options_set_keyed(
          o, source->entries[i].key, source->entries[i].bytes,
          source->entries[i].size);
      if (r != GRCORE_OK) {
        grcore_options_destroy(o);
        return r;
      }
    }
  }
  *out_options = o;
  return GRCORE_OK;
}

GRCORE_Result grcore_options_set_deterministic(
    GRCORE_Options * options, bool deterministic) {
  if (options == NULL) {
    return GRCORE_ERR_INVALID;
  }
  options->deterministic = deterministic;
  return GRCORE_OK;
}

bool grcore_options_get_deterministic(const GRCORE_Options * options) {
  return options != NULL && options->deterministic;
}

GRCORE_Result grcore_options_set_capabilities(
    GRCORE_Options * options, GRCORE_Capabilities capabilities) {
  if (options == NULL || (capabilities & ~GRCORE_CAPABILITIES_ALL) != 0) {
    return GRCORE_ERR_INVALID;
  }
  options->capabilities = capabilities;
  return GRCORE_OK;
}

GRCORE_Capabilities grcore_options_get_capabilities(const GRCORE_Options * options) {
  return options == NULL ? 0 : options->capabilities;
}
