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
 * The collector cell and the descriptor checks. In B's source because the
 * cell is a member of B's private context struct.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "context_internal.h"

#include <ghoti.io/runtime-core/a/collector.h>

#include <stdbool.h>
#include <stddef.h>

static GRCORE_Result fault(const char ** out_reason, const char * reason) {
  if (out_reason != NULL) {
    *out_reason = reason;
  }
  return GRCORE_ERR_INVALID;
}

GRCORE_Result grcore_barrier_descriptor_check(
    const GRCORE_BarrierDescriptor * d, const char ** out_reason) {
  if (d == NULL) {
    return fault(out_reason, "no barrier descriptor");
  }
  if (d->size != sizeof *d) {
    return fault(out_reason, "the barrier descriptor's size is not this format's");
  }
  if (d->format_version != GRCORE_COLLECTOR_FORMAT_VERSION) {
    return fault(out_reason, "the barrier descriptor is of another format version");
  }
  if (d->mode_id == GRCORE_COLLECTOR_MODE_NONE) {
    return fault(out_reason, "the barrier descriptor names no collector mode");
  }
  if (d->store_form >= GRCORE_STORE_FORM_COUNT) {
    return fault(out_reason, "unknown store form");
  }
  if (d->weak_read_form >= GRCORE_WEAK_READ_FORM_COUNT) {
    return fault(out_reason, "unknown weak-read form");
  }
  if ((d->elisions & ~(uint32_t)GRCORE_ELIDE_ALL) != 0) {
    return fault(out_reason, "unknown elision flag");
  }
  if (d->store_form == GRCORE_STORE_FORM_CALL &&
      (d->entries[GRCORE_BARRIER_ENTRY_STORE] == NULL ||
          d->entries[GRCORE_BARRIER_ENTRY_STORE_WORD] == NULL)) {
    return fault(out_reason, "the call store form has no store entry");
  }
  if (d->weak_read_form == GRCORE_WEAK_READ_FORM_CALL &&
      (d->entries[GRCORE_BARRIER_ENTRY_WEAK_READ] == NULL ||
          d->entries[GRCORE_BARRIER_ENTRY_WEAK_READ_WORD] == NULL)) {
    return fault(out_reason, "the call weak-read form has no weak-read entry");
  }
  return GRCORE_OK;
}

GRCORE_Result grcore_alloc_descriptor_check(
    const GRCORE_AllocDescriptor * d, const char ** out_reason) {
  if (d == NULL) {
    return fault(out_reason, "no allocation descriptor");
  }
  if (d->size != sizeof *d) {
    return fault(out_reason, "the allocation descriptor's size is not this format's");
  }
  if (d->format_version != GRCORE_COLLECTOR_FORMAT_VERSION) {
    return fault(out_reason, "the allocation descriptor is of another format version");
  }
  if (d->mode_id == GRCORE_COLLECTOR_MODE_NONE) {
    return fault(out_reason, "the allocation descriptor names no collector mode");
  }
  if (d->form >= GRCORE_ALLOC_FORM_COUNT) {
    return fault(out_reason, "unknown allocation form");
  }
  if (d->slow_path == NULL) {
    return fault(out_reason, "the allocation descriptor has no slow path");
  }
  if (d->form == GRCORE_ALLOC_FORM_BUMP) {
    if (d->rounding < 8 || (d->rounding & (d->rounding - 1)) != 0) {
      return fault(out_reason, "the rounding is not a power of two of at least 8");
    }
    if (d->max_fast_bytes % d->rounding != 0) {
      return fault(out_reason, "the fast-path bound is not a multiple of the rounding");
    }
    if (d->cursor_offset % 8 != 0 || d->limit_offset % 8 != 0 ||
        d->cursor_offset == d->limit_offset) {
      return fault(out_reason, "the cursor and the limit are not two 8-aligned words");
    }
    if (d->header_words > GRCORE_ALLOC_HEADER_WORDS) {
      return fault(out_reason, "too many header words");
    }
  }
  return GRCORE_OK;
}

GRCORE_Result grcore_context_set_collector(GRCORE_Context * context,
    void * state_block, const GRCORE_BarrierDescriptor * barrier,
    const GRCORE_AllocDescriptor * alloc) {
  if (context == NULL || !grcore_context_owned_by_caller(context)) {
    return GRCORE_ERR_INVALID;
  }
  bool detach = state_block == NULL && barrier == NULL && alloc == NULL;
  if (detach) {
    if (context->collector_barrier == NULL) {
      return GRCORE_ERR_INVALID;
    }
    context->collector_cell = NULL;
    context->collector_barrier = NULL;
    context->collector_alloc = NULL;
    return GRCORE_OK;
  }
  if (state_block == NULL || context->collector_barrier != NULL ||
      grcore_barrier_descriptor_check(barrier, NULL) != GRCORE_OK ||
      grcore_alloc_descriptor_check(alloc, NULL) != GRCORE_OK ||
      barrier->mode_id != alloc->mode_id ||
      barrier->mode_version != alloc->mode_version) {
    return GRCORE_ERR_INVALID;
  }
  context->collector_cell = state_block;
  context->collector_barrier = barrier;
  context->collector_alloc = alloc;
  return GRCORE_OK;
}

void * grcore_context_collector_cell(const GRCORE_Context * context) {
  return context == NULL ? NULL : context->collector_cell;
}

const GRCORE_BarrierDescriptor * grcore_context_barrier_descriptor(
    const GRCORE_Context * context) {
  return context == NULL ? NULL : context->collector_barrier;
}

const GRCORE_AllocDescriptor * grcore_context_alloc_descriptor(
    const GRCORE_Context * context) {
  return context == NULL ? NULL : context->collector_alloc;
}

GRCORE_CollectorStamp grcore_context_collector_stamp(
    const GRCORE_Context * context) {
  GRCORE_CollectorStamp s = {GRCORE_COLLECTOR_FORMAT_VERSION,
      GRCORE_COLLECTOR_MODE_NONE, 0};
  if (context != NULL && context->collector_barrier != NULL) {
    s.mode_id = context->collector_barrier->mode_id;
    s.mode_version = context->collector_barrier->mode_version;
  }
  return s;
}

GRCORE_Result grcore_collector_bind(const GRCORE_Context * context,
    const GRCORE_CollectorStamp * stamp, const char ** out_reason) {
  if (context == NULL || stamp == NULL) {
    return GRCORE_ERR_INVALID;
  }
  const char * reason = NULL;
  const GRCORE_BarrierDescriptor * d = context->collector_barrier;
  if (stamp->format_version != GRCORE_COLLECTOR_FORMAT_VERSION) {
    reason = "the code was compiled against another descriptor format version";
  } else if (stamp->mode_id == GRCORE_COLLECTOR_MODE_NONE) {
    return GRCORE_OK;
  } else if (d == NULL) {
    reason = "the code needs a collector and the context has none attached";
  } else if (stamp->mode_id != d->mode_id) {
    reason = "the code was compiled for another collector mode";
  } else if (stamp->mode_version != d->mode_version) {
    reason = "the code was compiled for another version of the collector mode";
  } else {
    return GRCORE_OK;
  }
  if (out_reason != NULL) {
    *out_reason = reason;
  }
  return GRCORE_ERR_UNSUPPORTED;
}
