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
 * Group, private part: the layout contexts read.
 */

#ifndef GHOTI_IO_GRCORE_B_GROUP_INTERNAL_H
#define GHOTI_IO_GRCORE_B_GROUP_INTERNAL_H

#include <ghoti.io/runtime-core/macros.h>

#include "account_internal.h"
#include "handles_internal.h"

#include <ghoti.io/cutil/mutex.h>

#include <ghoti.io/runtime-core/b/group.h>

#ifdef __cplusplus
extern "C" {
#endif

struct GRCORE_Group {
  const GRCORE_Allocator * allocator; ///< Base, never NULL.
  const GRCORE_PageProvider * pages;  ///< Base, never NULL.
  GRCORE_Meter meter;
  GRCORE_Counting counting;
  size_t contexts; ///< Touched only through `__atomic` builtins.
  size_t ports;    ///< Likewise.
  GRCORE_HandleTable handles; ///< The cross-heap handle table (b/handles.h).
  uint64_t master_seed;       ///< The seed sequence's master (b/seeds.h).
  bool seed_supplied;         ///< Whether the host supplied it (RC-15).
  GRCORE_ALIGN8 uint64_t seed_counter; ///< Draws taken; touched only through `__atomic`.
  /** Bytes charged with grcore_group_charge() and not released; touched only
   * through `__atomic`. */
  GRCORE_ALIGN8 uint64_t charged;
  /* Shared regions (RC-10, region.c). The list and the id counter are under
   * `region_mutex`; `nregions` is also read with an acquire load. */
  GCU_MUTEX_T region_mutex;
  struct GRCORE_Region ** regions;
  size_t nregions;
  size_t regions_cap;
  uint64_t region_next_id;
  /** Bytes the regions are charged for; touched only through `__atomic`. */
  GRCORE_ALIGN8 uint64_t region_bytes;
  /** How regions reserve and commit (NULL: map whole); under `region_mutex`. */
  const struct GRCORE_RegionPages * region_pages;
  /** Bytes in flight between contexts (RC-32, charge.c), on the meter without
   *  its limit; touched only through `__atomic`. */
  GRCORE_ALIGN8 uint64_t in_flight;
  /** Holds by kind (RC-33); touched only through `__atomic`. */
  GRCORE_ALIGN8 uint64_t holds[GRCORE_GROUP_HOLD_KIND_COUNT];
  /** Guards every context's `leader` and `followers` (request.c), and every
   *  write of a context's `port`: a follower and its leader may be on
   *  different threads. Lock order: a region's mutex, then this, then one
   *  port's mutex. No thread takes this while it holds a port's mutex, and
   *  none holds two ports' (design.md, "Waking a follower"). */
  GCU_MUTEX_T follow_mutex;
};

/** Address space of `size` bytes (a multiple of the default page size) from
 *  the default provider, neither readable nor writable; released with the
 *  default provider's `unmap`. NULL on failure. */
void * grcore_page_reserve(size_t size);
/** The region pages built in for the default provider (region.c). */
const struct GRCORE_RegionPages * grcore_region_pages_default(void);

/** Makes a page-aligned range of a reservation readable, writable and
 *  zero-filled. */
bool grcore_page_commit(void * ptr, size_t size);

/** @brief The next draw of the group's sequence: a new context's seed. */
uint64_t grcore_group_next_seed(GRCORE_Group * group);
/** @brief Operating-system entropy; false when there is none. */
bool grcore_entropy(void * bytes, size_t length);

/** @brief Counts a context in. */
void grcore_group_enter(GRCORE_Group * group);
/** @brief Counts a context out. */
void grcore_group_leave(GRCORE_Group * group);
/** @brief Counts a port in. */
void grcore_group_port_enter(GRCORE_Group * group);
/** @brief Counts a port out. The group may be destroyed after this. */
void grcore_group_port_leave(GRCORE_Group * group);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_GROUP_INTERNAL_H */
