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
  g->seed_supplied = false;
  for (size_t i = 0; i < GRCORE_GROUP_HOLD_KIND_COUNT; i++) {
    g->holds[i] = 0;
  }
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
  if (GCU_MUTEX_CREATE(g->follow_mutex) != 0) {
    GCU_MUTEX_DESTROY(g->region_mutex);
    allocator->free_fn(allocator->ctx, g);
    return GRCORE_ERR_OOM;
  }
  grcore_meter_init(&g->meter);
  grcore_counting_init(&g->counting, &g->meter, allocator, pages);
  if (grcore_handles_table_init(&g->handles, g) != GRCORE_OK) {
    GCU_MUTEX_DESTROY(g->follow_mutex);
    GCU_MUTEX_DESTROY(g->region_mutex);
    allocator->free_fn(allocator->ctx, g);
    return GRCORE_ERR_OOM;
  }
  *out_group = g;
  return GRCORE_OK;
}

GRCORE_GroupBusy grcore_group_busy(const GRCORE_Group * group) {
  if (group == NULL) {
    return GRCORE_GROUP_IDLE;
  }
  if (grcore_group_context_count(group) != 0) {
    return GRCORE_GROUP_BUSY_CONTEXTS;
  }
  if (grcore_group_port_count(group) != 0) {
    return GRCORE_GROUP_BUSY_PORTS;
  }
  if (grcore_group_memory_charged(group) != 0) {
    return GRCORE_GROUP_BUSY_CHARGED;
  }
  if (grcore_group_region_count(group) != 0) {
    return GRCORE_GROUP_BUSY_REGIONS;
  }
  if (grcore_group_memory_in_flight(group) != 0) {
    return GRCORE_GROUP_BUSY_IN_FLIGHT;
  }
  static const GRCORE_GroupBusy held[GRCORE_GROUP_HOLD_KIND_COUNT] = {
      GRCORE_GROUP_BUSY_HOLD_DATA, GRCORE_GROUP_BUSY_HOLD_PROGRAM,
      GRCORE_GROUP_BUSY_HOLD_TASK};
  for (size_t i = 0; i < GRCORE_GROUP_HOLD_KIND_COUNT; i++) {
    if (__atomic_load_n(&group->holds[i], __ATOMIC_ACQUIRE) != 0) {
      return held[i];
    }
  }
  return GRCORE_GROUP_IDLE;
}

const char * grcore_group_busy_name(GRCORE_GroupBusy busy) {
  switch (busy) {
  case GRCORE_GROUP_IDLE: return "idle";
  case GRCORE_GROUP_BUSY_CONTEXTS: return "contexts";
  case GRCORE_GROUP_BUSY_PORTS: return "ports";
  case GRCORE_GROUP_BUSY_CHARGED: return "charged";
  case GRCORE_GROUP_BUSY_REGIONS: return "regions";
  case GRCORE_GROUP_BUSY_IN_FLIGHT: return "in flight";
  case GRCORE_GROUP_BUSY_HOLD_DATA: return "data hold";
  case GRCORE_GROUP_BUSY_HOLD_PROGRAM: return "program hold";
  case GRCORE_GROUP_BUSY_HOLD_TASK: return "task hold";
  }
  return "unknown";
}

GRCORE_Result grcore_group_hold(GRCORE_Group * group, GRCORE_GroupHold kind) {
  if (group == NULL || (unsigned)kind >= GRCORE_GROUP_HOLD_KIND_COUNT) {
    return GRCORE_ERR_INVALID;
  }
  uint64_t now = __atomic_load_n(&group->holds[kind], __ATOMIC_RELAXED);
  do {
    if (now == UINT64_MAX) {
      return GRCORE_ERR_INVALID;
    }
  } while (!__atomic_compare_exchange_n(&group->holds[kind], &now, now + 1u, 1,
      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
  return GRCORE_OK;
}

GRCORE_Result grcore_group_unhold(GRCORE_Group * group, GRCORE_GroupHold kind) {
  if (group == NULL || (unsigned)kind >= GRCORE_GROUP_HOLD_KIND_COUNT) {
    return GRCORE_ERR_INVALID;
  }
  /* Never below zero, even racing other unholds: an unmatched unhold
   * changes nothing. */
  uint64_t now = __atomic_load_n(&group->holds[kind], __ATOMIC_RELAXED);
  do {
    if (now == 0) {
      return GRCORE_ERR_INVALID;
    }
  } while (!__atomic_compare_exchange_n(&group->holds[kind], &now, now - 1u, 1,
      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
  return GRCORE_OK;
}

uint64_t grcore_group_hold_count(const GRCORE_Group * group, GRCORE_GroupHold kind) {
  if (group == NULL || (unsigned)kind >= GRCORE_GROUP_HOLD_KIND_COUNT) {
    return 0;
  }
  return __atomic_load_n(&group->holds[kind], __ATOMIC_ACQUIRE);
}

GRCORE_Result grcore_group_destroy(GRCORE_Group * group) {
  if (group == NULL || grcore_group_busy(group) != GRCORE_GROUP_IDLE) {
    return GRCORE_ERR_INVALID;
  }
  grcore_handles_table_destroy(&group->handles);
  if (group->regions != NULL) {
    group->counting.allocator.free_fn(group->counting.allocator.ctx, group->regions);
  }
  GCU_MUTEX_DESTROY(group->follow_mutex);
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

const GRCORE_Allocator * grcore_group_base_allocator(
    const GRCORE_Group * group) {
  return group == NULL ? NULL : group->allocator;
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
