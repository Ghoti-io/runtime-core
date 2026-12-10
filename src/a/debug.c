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
 * Dispatch of the debugger's interfaces (a/debug.h, RC-23). Core only finds
 * the member and calls it; what it does is the engine's.
 */

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/a/debug.h>

bool grcore_debug_interface_valid(const GRCORE_DebugInterface * debug) {
  /* Judged by `size` alone, as a descriptor is. */
  return debug != NULL && debug->size >= GRCORE_DEBUG_INTERFACE_MIN_SIZE &&
      debug->size % _Alignof(GRCORE_DebugInterface) == 0;
}

static const GRCORE_DebugInterface * of_descriptor(
    const GRCORE_EngineDescriptor * descriptor) {
  return descriptor != NULL && GRCORE_ENGINE_DESCRIPTOR_HAS(descriptor, debug)
      ? descriptor->debug
      : NULL;
}

const GRCORE_DebugInterface * grcore_debug_interface(
    const GRCORE_Context * context, GRCORE_EngineId engine) {
  return context == NULL ? NULL
                         : of_descriptor(grcore_engine_descriptor(context, engine));
}

/* The interface of an engine whose guest state can be read, or NULL; sets
 * `*refusal` to why. */
static const GRCORE_DebugInterface * engine_debug(const GRCORE_Context * context,
    GRCORE_EngineId engine, GRCORE_Result * refusal) {
  if (context == NULL || !grcore_context_guest_state_readable(context) ||
      grcore_engine_descriptor(context, engine) == NULL) {
    *refusal = GRCORE_ERR_INVALID;
    return NULL;
  }
  *refusal = GRCORE_ERR_UNSUPPORTED;
  return grcore_debug_interface(context, engine);
}

static const GRCORE_DebugInterface * frame_debug(
    const GRCORE_AbstractFrame * frame, GRCORE_Result * refusal) {
  if (frame == NULL || frame->context == NULL ||
      !grcore_context_guest_state_readable(frame->context)) {
    *refusal = GRCORE_ERR_INVALID;
    return NULL;
  }
  *refusal = GRCORE_ERR_UNSUPPORTED;
  return of_descriptor(frame->descriptor);
}

/* The member if the interface offers it, else NULL. */
#define MEMBER(debug, member)                                                 \
  ((debug) != NULL && GRCORE_DEBUG_INTERFACE_HAS(debug, member) ? (debug)->member \
                                                                : NULL)

GRCORE_Result grcore_debug_child_count(const GRCORE_Context * context,
    GRCORE_EngineId engine, GRCORE_SlotKind kind, uint64_t value,
    size_t * out_count) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  if (out_count == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, child_count) == NULL) {
    return refusal;
  }
  return d->child_count(context, engine, kind, value, out_count);
}

GRCORE_Result grcore_debug_child(const GRCORE_Context * context,
    GRCORE_EngineId engine, GRCORE_SlotKind kind, uint64_t value, size_t index,
    GRCORE_Variable * out_child) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  if (out_child == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, child) == NULL) {
    return refusal;
  }
  return d->child(context, engine, kind, value, index, out_child);
}

GRCORE_Result grcore_debug_breakable_locations(const GRCORE_Context * context,
    GRCORE_EngineId engine, const char * source, uint32_t first_line,
    uint32_t last_line, GRCORE_BreakLocation * out, size_t capacity,
    size_t * out_count) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  if (source == NULL || out_count == NULL || (capacity != 0 && out == NULL) ||
      first_line > last_line) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, breakable_locations) == NULL) {
    return refusal;
  }
  return d->breakable_locations(
      context, engine, source, first_line, last_line, out, capacity, out_count);
}

GRCORE_Result grcore_debug_source(const GRCORE_Context * context,
    GRCORE_EngineId engine, const char * source, GRCORE_DebugSource * out_source) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  if (source == NULL || out_source == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, source) == NULL) {
    return refusal;
  }
  return d->source(context, engine, source, out_source);
}

GRCORE_Result grcore_debug_logical_activation(
    const GRCORE_AbstractFrame * frame, uint64_t * out_id) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = frame_debug(frame, &refusal);
  if (out_id == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, logical_activation) == NULL) {
    return refusal;
  }
  return d->logical_activation(frame, out_id);
}

size_t grcore_debug_elided_frames(const GRCORE_AbstractFrame * frame) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = frame_debug(frame, &refusal);
  return MEMBER(d, elided_frames) == NULL ? 0 : d->elided_frames(frame);
}

bool grcore_debug_blackboxed(const GRCORE_Context * context,
    GRCORE_EngineId engine, uint64_t function) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  return MEMBER(d, blackboxed) != NULL && d->blackboxed(context, engine, function);
}

bool grcore_debug_evaluation_boundary(const GRCORE_AbstractFrame * frame) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = frame_debug(frame, &refusal);
  return MEMBER(d, evaluation_boundary) != NULL && d->evaluation_boundary(frame);
}

GRCORE_Result grcore_debug_evaluate(GRCORE_Context * context,
    const GRCORE_AbstractFrame * frame, const char * expression, size_t length,
    GRCORE_Variable * out_result) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = frame_debug(frame, &refusal);
  if (context == NULL || (frame != NULL && frame->context != context) ||
      (length != 0 && expression == NULL) || out_result == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, evaluate) == NULL) {
    return refusal;
  }
  return d->evaluate(context, frame, expression, length, out_result);
}

GRCORE_Result grcore_debug_set_variable(GRCORE_Context * context,
    const GRCORE_AbstractFrame * frame, size_t scope, size_t index,
    GRCORE_SlotKind kind, uint64_t value) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = frame_debug(frame, &refusal);
  if (context == NULL || (frame != NULL && frame->context != context)) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, set_variable) == NULL) {
    return refusal;
  }
  return d->set_variable(context, frame, scope, index, kind, value);
}

GRCORE_Result grcore_debug_restart_frame(
    GRCORE_Context * context, const GRCORE_AbstractFrame * frame) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = frame_debug(frame, &refusal);
  if (context == NULL || (frame != NULL && frame->context != context)) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, restart_frame) == NULL) {
    return refusal;
  }
  return d->restart_frame(context, frame);
}

GRCORE_Result grcore_debug_replace_source(GRCORE_Context * context,
    GRCORE_EngineId engine, const char * source, const char * text,
    size_t length, uint64_t * out_version) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  if (source == NULL || (length != 0 && text == NULL) || out_version == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (MEMBER(d, replace_source) == NULL) {
    return refusal;
  }
  return d->replace_source(context, engine, source, text, length, out_version);
}

GRCORE_Result grcore_debug_arm_break(GRCORE_Context * context,
    GRCORE_EngineId engine, uint64_t function, uint64_t offset, bool armed) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  if (MEMBER(d, arm_break) == NULL) {
    return refusal;
  }
  return d->arm_break(context, engine, function, offset, armed);
}

GRCORE_Result grcore_debug_watch(GRCORE_Context * context,
    GRCORE_EngineId engine, GRCORE_SlotKind kind, uint64_t value, size_t index,
    bool armed) {
  GRCORE_Result refusal;
  const GRCORE_DebugInterface * d = engine_debug(context, engine, &refusal);
  if (MEMBER(d, watch) == NULL) {
    return refusal;
  }
  return d->watch(context, engine, kind, value, index, armed);
}
