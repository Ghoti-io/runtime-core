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
 * @file shared.c
 *
 * The one path to a shared region's bytes (shared.h), on cutil's fixed-width
 * atomics.
 */

#include <ghoti.io/runtime-core/b/shared.h>

#include <ghoti.io/cutil/atomic.h>

#include <stdbool.h>

uint8_t grcore_shared_load_u8(const uint8_t * address) {
  return gcu_atomic_load_relaxed_u8(address);
}

uint16_t grcore_shared_load_u16(const uint16_t * address) {
  return gcu_atomic_load_relaxed_u16(address);
}

uint32_t grcore_shared_load_u32(const uint32_t * address) {
  return gcu_atomic_load_relaxed_u32(address);
}

uint64_t grcore_shared_load_u64(const uint64_t * address) {
  return gcu_atomic_load_relaxed_u64(address);
}

void grcore_shared_store_u8(uint8_t * address, uint8_t value) {
  gcu_atomic_store_relaxed_u8(address, value);
}

void grcore_shared_store_u16(uint16_t * address, uint16_t value) {
  gcu_atomic_store_relaxed_u16(address, value);
}

void grcore_shared_store_u32(uint32_t * address, uint32_t value) {
  gcu_atomic_store_relaxed_u32(address, value);
}

void grcore_shared_store_u64(uint64_t * address, uint64_t value) {
  gcu_atomic_store_relaxed_u64(address, value);
}

/* Whether a bulk operation's arguments are acceptable. */
static bool bulk_valid(const void * a, const void * b, size_t count, size_t element) {
  if (element != 1 && element != 2 && element != 4 && element != 8) {
    return false;
  }
  if (count == 0) {
    return true;
  }
  if (a == NULL || b == NULL || count > SIZE_MAX / element) {
    return false;
  }
  return (uintptr_t)a % element == 0 && (uintptr_t)b % element == 0;
}

/* Moves element `i` of `source` to element `i` of `destination`. */
static void move_one(unsigned char * destination, const unsigned char * source,
    size_t i, size_t element) {
  size_t at = i * element;
  switch (element) {
    case 1:
      gcu_atomic_store_relaxed_u8(destination + at,
          gcu_atomic_load_relaxed_u8(source + at));
      break;
    case 2:
      gcu_atomic_store_relaxed_u16((uint16_t *)(void *)(destination + at),
          gcu_atomic_load_relaxed_u16((const uint16_t *)(const void *)(source + at)));
      break;
    case 4:
      gcu_atomic_store_relaxed_u32((uint32_t *)(void *)(destination + at),
          gcu_atomic_load_relaxed_u32((const uint32_t *)(const void *)(source + at)));
      break;
    default:
      gcu_atomic_store_relaxed_u64((uint64_t *)(void *)(destination + at),
          gcu_atomic_load_relaxed_u64((const uint64_t *)(const void *)(source + at)));
      break;
  }
}

GRCORE_Result grcore_shared_copy(void * destination, const void * source,
    size_t count, size_t element) {
  if (!bulk_valid(destination, source, count, element)) {
    return GRCORE_ERR_INVALID;
  }
  unsigned char * d = destination;
  const unsigned char * s = source;
  if ((uintptr_t)d > (uintptr_t)s) {
    for (size_t i = count; i-- > 0;) {
      move_one(d, s, i, element);
    }
  } else {
    for (size_t i = 0; i < count; i++) {
      move_one(d, s, i, element);
    }
  }
  return GRCORE_OK;
}

GRCORE_Result grcore_shared_fill(void * destination, uint64_t value,
    size_t count, size_t element) {
  if (!bulk_valid(destination, destination, count, element)) {
    return GRCORE_ERR_INVALID;
  }
  unsigned char * d = destination;
  for (size_t i = 0; i < count; i++) {
    size_t at = i * element;
    switch (element) {
      case 1:
        gcu_atomic_store_relaxed_u8(d + at, (uint8_t)value);
        break;
      case 2:
        gcu_atomic_store_relaxed_u16((uint16_t *)(void *)(d + at), (uint16_t)value);
        break;
      case 4:
        gcu_atomic_store_relaxed_u32((uint32_t *)(void *)(d + at), (uint32_t)value);
        break;
      default:
        gcu_atomic_store_relaxed_u64((uint64_t *)(void *)(d + at), value);
        break;
    }
  }
  return GRCORE_OK;
}
