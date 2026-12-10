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
 * Context groups.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "group_internal.h"

#include <ghoti.io/runtime-core/b/charge.h>
#include <ghoti.io/runtime-core/b/region.h>

GRCORE_Result grcore_group_create(const GRCORE_Allocator * allocator,
    const GRCORE_PageProvider * pages, GRCORE_Group ** out_group) {
  if (out_group == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (allocator == NULL) {
    allocator = grcore_allocator_default();
  }
  if (pages == NULL) {
    pages = grcore_page_provider_default();
  }
  if (!grcore_page_provider_valid(pages) || pages->page_size == 0 ||
      pages->map == NULL || pages->unmap == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Group * g = allocator->malloc_fn(allocator->ctx, sizeof *g);
  if (g == NULL) {
    return GRCORE_ERR_OOM;
  }
  g->allocator = allocator;
  g->pages = pages;
  g->contexts = 0;
  g->ports = 0;
  g->seed_counter = 0;
  g->charged = 0;
  g->regions = NULL;
  g->nregions = 0;
  g->regions_cap = 0;
  g->region_next_id = 0;
  g->region_bytes = 0;
  g->in_flight = 0;
  g->region_pages = pages == grcore_page_provider_default()
      ? grcore_region_pages_default()
      : NULL;
  if (!grcore_entropy(&g->master_seed, sizeof g->master_seed)) {
    allocator->free_fn(allocator->ctx, g);
    return GRCORE_ERR_IO;
  }
  if (GCU_MUTEX_CREATE(g->region_mutex) != 0) {
    allocator->free_fn(allocator->ctx, g);
    return GRCORE_ERR_OOM;
  }
  grcore_meter_init(&g->meter);
  grcore_counting_init(&g->counting, &g->meter, allocator, pages);
  if (grcore_handles_table_init(&g->handles, g) != GRCORE_OK) {
    GCU_MUTEX_DESTROY(g->region_mutex);
    allocator->free_fn(allocator->ctx, g);
    return GRCORE_ERR_OOM;
  }
  *out_group = g;
  return GRCORE_OK;
}

GRCORE_Result grcore_group_destroy(GRCORE_Group * group) {
  if (group == NULL || grcore_group_context_count(group) != 0 ||
      grcore_group_port_count(group) != 0 ||
      grcore_group_memory_charged(group) != 0 ||
      grcore_group_memory_in_flight(group) != 0 ||
      grcore_group_region_count(group) != 0) {
    return GRCORE_ERR_INVALID;
  }
  grcore_handles_table_destroy(&group->handles);
  if (group->regions != NULL) {
    group->counting.allocator.free_fn(group->counting.allocator.ctx, group->regions);
  }
  GCU_MUTEX_DESTROY(group->region_mutex);
  group->allocator->free_fn(group->allocator->ctx, group);
  return GRCORE_OK;
}

size_t grcore_group_context_count(const GRCORE_Group * group) {
  return group == NULL ? 0 : __atomic_load_n(&group->contexts, __ATOMIC_ACQUIRE);
}

size_t grcore_group_port_count(const GRCORE_Group * group) {
  return group == NULL ? 0 : __atomic_load_n(&group->ports, __ATOMIC_ACQUIRE);
}

void grcore_group_port_enter(GRCORE_Group * group) {
  __atomic_add_fetch(&group->ports, 1, __ATOMIC_ACQ_REL);
}

void grcore_group_port_leave(GRCORE_Group * group) {
  __atomic_sub_fetch(&group->ports, 1, __ATOMIC_ACQ_REL);
}

void grcore_group_enter(GRCORE_Group * group) {
  __atomic_add_fetch(&group->contexts, 1, __ATOMIC_ACQ_REL);
}

void grcore_group_leave(GRCORE_Group * group) {
  __atomic_sub_fetch(&group->contexts, 1, __ATOMIC_ACQ_REL);
}

const GRCORE_Allocator * grcore_group_allocator(const GRCORE_Group * group) {
  return group == NULL ? NULL : &group->counting.allocator;
}

const GRCORE_PageProvider * grcore_group_page_provider(
    const GRCORE_Group * group) {
  return group == NULL ? NULL : &group->counting.pages;
}

uint64_t grcore_group_memory_in_use(const GRCORE_Group * group) {
  return group == NULL ? 0 : grcore_meter_in_use(&group->meter);
}

uint64_t grcore_group_memory_peak(const GRCORE_Group * group) {
  return group == NULL ? 0 : grcore_meter_peak(&group->meter);
}

uint64_t grcore_group_memory_blocks(const GRCORE_Group * group) {
  return group == NULL ? 0 : grcore_meter_blocks(&group->meter);
}

GRCORE_Result grcore_group_charge(GRCORE_Group * group, uint64_t bytes) {
  if (group == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (bytes == 0) {
    return GRCORE_OK;
  }
  if (!grcore_counting_charge(&group->counting, bytes)) {
    /* The limit refused it, as for every charge core makes. */
    return GRCORE_ERR_LIMIT;
  }
  __atomic_add_fetch(&group->charged, bytes, __ATOMIC_RELAXED);
  return GRCORE_OK;
}

GRCORE_Result grcore_group_release(GRCORE_Group * group, uint64_t bytes) {
  if (group == NULL) {
    return GRCORE_ERR_INVALID;
  }
  /* Taken off `charged` first, and only if that many are there, so a release
   * of more than was charged changes nothing, even racing other releases. The
   * meter then always holds at least what `charged` says. */
  uint64_t held = __atomic_load_n(&group->charged, __ATOMIC_RELAXED);
  do {
    if (bytes > held) {
      return GRCORE_ERR_INVALID;
    }
  } while (!__atomic_compare_exchange_n(&group->charged, &held, held - bytes,
      1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
  grcore_counting_uncharge(&group->counting, bytes);
  return GRCORE_OK;
}

uint64_t grcore_group_memory_charged(const GRCORE_Group * group) {
  return group == NULL ? 0 : __atomic_load_n(&group->charged, __ATOMIC_RELAXED);
}

GRCORE_Result grcore_group_set_memory_limit(GRCORE_Group * group,
    uint64_t bytes) {
  if (group == NULL) {
    return GRCORE_ERR_INVALID;
  }
  grcore_counting_set_limit(&group->counting, bytes, 0);
  return GRCORE_OK;
}

uint64_t grcore_group_memory_limit(const GRCORE_Group * group) {
  return group == NULL ? GRCORE_UNLIMITED
                       : grcore_counting_limit(&group->counting);
}

uint64_t grcore_group_memory_refusals(const GRCORE_Group * group) {
  return group == NULL ? 0 : grcore_counting_refusals(&group->counting);
}
