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

/* External charges and charges that move between contexts (RC-22, RC-32). */

#include <ghoti.io/runtime-core/b/charge.h>

#include "account_internal.h"
#include "context_internal.h"
#include "group_internal.h"

#include <stddef.h>

static bool context_ok(const GRCORE_Context * context) {
  return context != NULL && grcore_context_owned_by_caller(context);
}

GRCORE_Result grcore_context_charge_external(
    GRCORE_Context * context, uint64_t bytes) {
  if (!context_ok(context)) {
    return GRCORE_ERR_INVALID;
  }
  if (bytes == 0) {
    return GRCORE_OK;
  }
  if (bytes > UINT64_MAX - context->external_bytes ||
      !grcore_counting_charge(&context->counting, bytes)) {
    return GRCORE_ERR_LIMIT;
  }
  context->external_bytes += bytes;
  return GRCORE_OK;
}

GRCORE_Result grcore_context_release_external(
    GRCORE_Context * context, uint64_t bytes) {
  if (!context_ok(context) || bytes > context->external_bytes) {
    return GRCORE_ERR_INVALID;
  }
  if (bytes != 0) {
    context->external_bytes -= bytes;
    grcore_counting_uncharge(&context->counting, bytes);
  }
  return GRCORE_OK;
}

uint64_t grcore_context_memory_external(const GRCORE_Context * context) {
  return context == NULL ? 0 : context->external_bytes;
}

GRCORE_Result grcore_charge_detach(GRCORE_Context * context, uint64_t bytes,
    GRCORE_InFlightCharge * out) {
  if (!context_ok(context) || out == NULL || bytes > context->external_bytes) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Group * g = context->group;
  /* The group takes the bytes before the context lets them go, so no reading
   * ever sees them charged to no one. */
  grcore_counting_force(&g->counting, bytes);
  __atomic_add_fetch(&g->in_flight, bytes, __ATOMIC_RELAXED);
  context->external_bytes -= bytes;
  grcore_counting_uncharge(&context->counting, bytes);
  out->group = g;
  out->bytes = bytes;
  return GRCORE_OK;
}

/* Takes a settled charge's bytes off the group. */
static void settle(GRCORE_InFlightCharge * charge) {
  GRCORE_Group * g = charge->group;
  __atomic_sub_fetch(&g->in_flight, charge->bytes, __ATOMIC_RELAXED);
  grcore_counting_uncharge(&g->counting, charge->bytes);
  charge->group = NULL;
  charge->bytes = 0;
}

GRCORE_Result grcore_charge_adopt(
    GRCORE_Context * context, GRCORE_InFlightCharge * charge) {
  if (!context_ok(context) || charge == NULL || charge->group == NULL ||
      charge->group != context->group) {
    return GRCORE_ERR_INVALID;
  }
  if (charge->bytes != 0) {
    if (charge->bytes > UINT64_MAX - context->external_bytes ||
        !grcore_counting_charge(&context->counting, charge->bytes)) {
      return GRCORE_ERR_LIMIT; /* still in flight, unchanged */
    }
    context->external_bytes += charge->bytes;
  }
  settle(charge);
  return GRCORE_OK;
}

GRCORE_Result grcore_charge_drop(GRCORE_InFlightCharge * charge) {
  if (charge == NULL || charge->group == NULL) {
    return GRCORE_ERR_INVALID;
  }
  settle(charge);
  return GRCORE_OK;
}

uint64_t grcore_group_memory_in_flight(const GRCORE_Group * group) {
  return group == NULL ? 0 : __atomic_load_n(&group->in_flight, __ATOMIC_RELAXED);
}
