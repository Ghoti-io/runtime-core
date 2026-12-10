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
 * @file debug.h
 * @stability free
 *
 * The debugger's interfaces to an engine (AD-15, AD-18): what a debugger asks
 * of an engine beyond reading frames, without knowing which engine it is.
 *
 * An engine offers them through one optional member of its descriptor,
 * ::GRCORE_EngineDescriptor::debug. Every member of the interface is optional,
 * and the interface states its own `size`, so it grows at its end as the
 * debugger needs more: a member that is NULL, or past the `size` the engine
 * compiled, is one the engine does not offer, and the matching
 * `grcore_debug_*` call returns ::GRCORE_ERR_UNSUPPORTED (a predicate reads
 * false and a count zero). Core only dispatches; what each member does is the
 * engine's.
 *
 * Every call needs the context's guest state readable
 * (::grcore_context_guest_state_readable), as the frame walk does, and is
 * ::GRCORE_ERR_INVALID otherwise. The calls that change the guest (`evaluate`,
 * `set_variable`, `restart_frame`, `replace_source`, `arm_break`, `watch`) take
 * the context non-const, and are made by whoever holds a paused or at-poll
 * context.
 *
 * Strings an engine returns must stay valid until the context next runs.
 */

#ifndef GHOTI_IO_GRCORE_A_DEBUG_H
#define GHOTI_IO_GRCORE_A_DEBUG_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/a/engine.h>
#include <ghoti.io/runtime-core/a/frame.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A source, as its engine names and versions it. */
typedef struct GRCORE_DebugSource {
  const char * text; ///< The text. Need not be NUL-terminated.
  size_t length;     ///< Its length in bytes.
  uint64_t version;  ///< Changes whenever the text is replaced.
} GRCORE_DebugSource;

/** @brief A place a breakpoint can be armed. */
typedef struct GRCORE_BreakLocation {
  uint64_t function; ///< The poll identity's function.
  uint64_t offset;   ///< The poll identity's offset.
  uint32_t line;     ///< The source line, from 1.
  uint32_t column;   ///< The source column, from 1; 0 when the engine has none.
} GRCORE_BreakLocation;

/**
 * @brief An engine's debugger interface. Define it `static` with
 *   ::GRCORE_DEBUG_INTERFACE_INIT and name it from the engine descriptor.
 *
 * Values are a slot kind and its bits, as frames hold them; the engine keeps a
 * value it hands out alive until the context next runs.
 */
typedef struct GRCORE_DebugInterface {
  /** `sizeof(GRCORE_DebugInterface)` as the engine compiled it. */
  size_t size;

  /* Values. */

  /** How many children `value` has (properties, elements, entries). */
  GRCORE_Result (*child_count)(const GRCORE_Context * context,
      GRCORE_EngineId engine, GRCORE_SlotKind kind, uint64_t value,
      size_t * out_count);
  /** Child `index` of `value`, below the count. */
  GRCORE_Result (*child)(const GRCORE_Context * context, GRCORE_EngineId engine,
      GRCORE_SlotKind kind, uint64_t value, size_t index,
      GRCORE_Variable * out_child);

  /* Sources. */

  /** The breakable locations of lines `first_line` to `last_line` of
   *  `source`, at most `capacity` into `out`; `*out_count` is how many there
   *  are in all, which may be more than `capacity`. */
  GRCORE_Result (*breakable_locations)(const GRCORE_Context * context,
      GRCORE_EngineId engine, const char * source, uint32_t first_line,
      uint32_t last_line, GRCORE_BreakLocation * out, size_t capacity,
      size_t * out_count);
  /** The text and version of `source`. */
  GRCORE_Result (*source)(const GRCORE_Context * context, GRCORE_EngineId engine,
      const char * source, GRCORE_DebugSource * out_source);

  /* Frames. */

  /** An id for the logical activation `frame` belongs to, the same for every
   *  resumption of one async function or generator call. */
  GRCORE_Result (*logical_activation)(
      const GRCORE_AbstractFrame * frame, uint64_t * out_id);
  /** How many frames the engine elided just below `frame` (a tail call, a
   *  frame folded into this one). */
  size_t (*elided_frames)(const GRCORE_AbstractFrame * frame);
  /** Whether the user asked for `function` to be stepped over as library
   *  code. */
  bool (*blackboxed)(const GRCORE_Context * context, GRCORE_EngineId engine,
      uint64_t function);
  /** Whether `frame` is the outermost frame of a debugger evaluation, so the
   *  frames below it belong to the paused program. */
  bool (*evaluation_boundary)(const GRCORE_AbstractFrame * frame);

  /* Changes. */

  /** Evaluates `expression` in the scope of `frame`. */
  GRCORE_Result (*evaluate)(GRCORE_Context * context,
      const GRCORE_AbstractFrame * frame, const char * expression,
      size_t length, GRCORE_Variable * out_result);
  /** Sets variable `index` of scope `scope` of `frame`. */
  GRCORE_Result (*set_variable)(GRCORE_Context * context,
      const GRCORE_AbstractFrame * frame, size_t scope, size_t index,
      GRCORE_SlotKind kind, uint64_t value);
  /** Restarts `frame` from its first instruction when the context resumes. */
  GRCORE_Result (*restart_frame)(
      GRCORE_Context * context, const GRCORE_AbstractFrame * frame);
  /** Replaces the text of `source`; `*out_version` receives its new version. */
  GRCORE_Result (*replace_source)(GRCORE_Context * context,
      GRCORE_EngineId engine, const char * source, const char * text,
      size_t length, uint64_t * out_version);
  /** Arms or disarms a break at a poll identity. */
  GRCORE_Result (*arm_break)(GRCORE_Context * context, GRCORE_EngineId engine,
      uint64_t function, uint64_t offset, bool armed);
  /** Arms or disarms a watch on child `index` of `value`: the context pauses
   *  when it is written. */
  GRCORE_Result (*watch)(GRCORE_Context * context, GRCORE_EngineId engine,
      GRCORE_SlotKind kind, uint64_t value, size_t index, bool armed);
} GRCORE_DebugInterface;

/** @brief The smallest `size` an interface may state: through `child_count`. */
#define GRCORE_DEBUG_INTERFACE_MIN_SIZE                                     \
  (offsetof(GRCORE_DebugInterface, child_count) +                           \
      sizeof(((GRCORE_DebugInterface *)0)->child_count))

/** @brief Whether `debug`'s `size` covers `member`. */
#define GRCORE_DEBUG_INTERFACE_HAS(debug, member)                       \
  ((debug)->size >= offsetof(GRCORE_DebugInterface, member) +           \
      sizeof((debug)->member))

/**
 * @brief An interface's initialiser: the size, then every member in order,
 *   NULL where the engine offers nothing.
 */
#define GRCORE_DEBUG_INTERFACE_INIT(...) { sizeof(GRCORE_DebugInterface), __VA_ARGS__ }

/**
 * @brief Whether an interface is acceptable in a descriptor: `size` at least
 *   ::GRCORE_DEBUG_INTERFACE_MIN_SIZE and a multiple of its alignment.
 *
 * @param debug The interface; NULL is not valid.
 * @return Whether it is.
 */
GRCORE_API bool grcore_debug_interface_valid(const GRCORE_DebugInterface * debug);

/**
 * @brief The interface of the engine registered under `engine`.
 *
 * @param context The context.
 * @param engine The engine.
 * @return The interface; NULL for none, an unknown engine or NULL context.
 */
GRCORE_API const GRCORE_DebugInterface * grcore_debug_interface(
    const GRCORE_Context * context, GRCORE_EngineId engine);

/** @brief Calls `child_count`. */
GRCORE_API GRCORE_Result grcore_debug_child_count(const GRCORE_Context * context,
    GRCORE_EngineId engine, GRCORE_SlotKind kind, uint64_t value,
    size_t * out_count);
/** @brief Calls `child`. */
GRCORE_API GRCORE_Result grcore_debug_child(const GRCORE_Context * context,
    GRCORE_EngineId engine, GRCORE_SlotKind kind, uint64_t value, size_t index,
    GRCORE_Variable * out_child);
/** @brief Calls `breakable_locations`; `out` may be NULL when `capacity` is
 *  zero, to learn the count. */
GRCORE_API GRCORE_Result grcore_debug_breakable_locations(
    const GRCORE_Context * context, GRCORE_EngineId engine, const char * source,
    uint32_t first_line, uint32_t last_line, GRCORE_BreakLocation * out,
    size_t capacity, size_t * out_count);
/** @brief Calls `source`. */
GRCORE_API GRCORE_Result grcore_debug_source(const GRCORE_Context * context,
    GRCORE_EngineId engine, const char * source, GRCORE_DebugSource * out_source);
/** @brief Calls `logical_activation` of the frame's engine. */
GRCORE_API GRCORE_Result grcore_debug_logical_activation(
    const GRCORE_AbstractFrame * frame, uint64_t * out_id);
/** @brief Calls `elided_frames`; zero when unsupported. */
GRCORE_API size_t grcore_debug_elided_frames(const GRCORE_AbstractFrame * frame);
/** @brief Calls `blackboxed`; false when unsupported. */
GRCORE_API bool grcore_debug_blackboxed(const GRCORE_Context * context,
    GRCORE_EngineId engine, uint64_t function);
/** @brief Calls `evaluation_boundary`; false when unsupported. */
GRCORE_API bool grcore_debug_evaluation_boundary(const GRCORE_AbstractFrame * frame);
/** @brief Calls `evaluate` of the frame's engine. */
GRCORE_API GRCORE_Result grcore_debug_evaluate(GRCORE_Context * context,
    const GRCORE_AbstractFrame * frame, const char * expression, size_t length,
    GRCORE_Variable * out_result);
/** @brief Calls `set_variable` of the frame's engine. */
GRCORE_API GRCORE_Result grcore_debug_set_variable(GRCORE_Context * context,
    const GRCORE_AbstractFrame * frame, size_t scope, size_t index,
    GRCORE_SlotKind kind, uint64_t value);
/** @brief Calls `restart_frame` of the frame's engine. */
GRCORE_API GRCORE_Result grcore_debug_restart_frame(
    GRCORE_Context * context, const GRCORE_AbstractFrame * frame);
/** @brief Calls `replace_source`. */
GRCORE_API GRCORE_Result grcore_debug_replace_source(GRCORE_Context * context,
    GRCORE_EngineId engine, const char * source, const char * text,
    size_t length, uint64_t * out_version);
/** @brief Calls `arm_break`. */
GRCORE_API GRCORE_Result grcore_debug_arm_break(GRCORE_Context * context,
    GRCORE_EngineId engine, uint64_t function, uint64_t offset, bool armed);
/** @brief Calls `watch`. */
GRCORE_API GRCORE_Result grcore_debug_watch(GRCORE_Context * context,
    GRCORE_EngineId engine, GRCORE_SlotKind kind, uint64_t value, size_t index,
    bool armed);

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_A_DEBUG_H
