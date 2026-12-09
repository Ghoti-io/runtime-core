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
 * @file collector.h
 * @stability free
 * @boundary engine
 *
 * The collector cell and the two descriptor formats through which compiled
 * code stores references and allocates without knowing which collector it
 * runs under (AD-14, AD-19, AD-22).
 *
 * **The cell.** A context holds one pointer-sized word, the collector cell,
 * at the offset ::GRCORE_JitLayout states (`collector_cell_offset`). The heap
 * attached to the context stores there the address of its *state block*,
 * which does not move for the life of the heap. Compiled code loads the cell
 * through the context register and reaches every field the descriptors name
 * at an offset from it, so no address is baked into code that is shared
 * between contexts. This library stores the word and hands it back, and never
 * reads through it: the state block's layout is the heap's, stated only by its
 * descriptors.
 *
 * **The descriptors.** A *barrier descriptor* says how compiled code stores a
 * reference into a heap object and reads a weak slot; an *allocation
 * descriptor* says how it allocates. The heap fills both for its mode when it
 * attaches, and a code generator reads them at compile time. Each names a
 * form from a closed, versioned set. A form a code generator does not know is
 * never guessed at: it emits the call form, which is always correct, and
 * which is what a heap reports while barrier-verify or a torture mode is on.
 *
 * **Binding.** Every descriptor carries the collector's mode id and mode
 * version, the pair AD-22's sharing key and AD-14's stamp name, and the
 * format version of this header it was filled against. A code generator
 * records the three in the code it emits, as a ::GRCORE_CollectorStamp, and
 * the engine calls ::grcore_collector_bind before it runs that code in a
 * context: code is bound only to a context whose heap reports the same three.
 * Anything that changes a form, a constant or an entry a heap reports changes
 * its mode version, so code compiled against one heap's descriptors never
 * runs under a heap whose descriptors differ. The one exception is code that
 * used neither descriptor, stamped ::GRCORE_COLLECTOR_MODE_NONE, which binds
 * to any context.
 *
 * Everything here is `free`: a consumer requires the exact version of this
 * library it was built against. The production forms of the barrier
 * (incremental-update or snapshot sequences specified at instruction level)
 * join the sets below when the heap that uses them does; until then a heap
 * reports `CALL` or `NONE`, and the bump-pointer allocation form.
 */

#ifndef GHOTI_IO_GRCORE_A_COLLECTOR_H
#define GHOTI_IO_GRCORE_A_COLLECTOR_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/core.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The version of the formats in this header. A descriptor filled
 *  against another is refused. */
#define GRCORE_COLLECTOR_FORMAT_VERSION 1u

/** @brief The mode id of code that used neither descriptor: it binds to any
 *  context. No heap reports it. */
#define GRCORE_COLLECTOR_MODE_NONE 0u

/** @brief How many constants a descriptor carries. Their meaning is the
 *  form's. */
#define GRCORE_COLLECTOR_CONSTANTS 8u

/** @brief How many slow-path entries a barrier descriptor carries. */
#define GRCORE_BARRIER_ENTRIES 4u

/** @brief The most header words an allocation's fast path writes. */
#define GRCORE_ALLOC_HEADER_WORDS 4u

/** @brief A slow-path entry: a function whose signature its form states. */
typedef void (*GRCORE_CollectorEntry)(void);

/**
 * @brief How compiled code stores a reference into a heap object.
 *
 * Every form reads only the holder, the slot, the slot's old value, the new
 * value and the state block; a form with a value test uses the storing
 * engine's codec; none bakes in an address.
 */
typedef enum GRCORE_StoreForm {
  /** A plain store: the collector needs no barrier (an arena, a heap that
   *  never collects while compiled code runs). */
  GRCORE_STORE_FORM_NONE = 0,
  /** Call the store entry: `entries[GRCORE_BARRIER_ENTRY_STORE]` for a raw
   *  pointer slot and `entries[GRCORE_BARRIER_ENTRY_STORE_WORD]` for a value
   *  word, each `(state_block, holder, slot, value)`. Always correct. */
  GRCORE_STORE_FORM_CALL = 1,
  GRCORE_STORE_FORM_COUNT ///< One past the last form of this format version.
} GRCORE_StoreForm;

/** @brief How compiled code reads a weak slot (a weak cell, a weak array's
 *  element, an ephemeron's key or value) as a strong reference. */
typedef enum GRCORE_WeakReadForm {
  /** A plain load: the slot holds the reference as it is. */
  GRCORE_WEAK_READ_FORM_NONE = 0,
  /** Call `entries[GRCORE_BARRIER_ENTRY_WEAK_READ]` for a raw pointer slot
   *  or `entries[GRCORE_BARRIER_ENTRY_WEAK_READ_WORD]` for a value word,
   *  each `(state_block, holder, slot)` returning the referent. Always
   *  correct. */
  GRCORE_WEAK_READ_FORM_CALL = 1,
  GRCORE_WEAK_READ_FORM_COUNT ///< One past the last form.
} GRCORE_WeakReadForm;

/** @brief The barrier descriptor's slow-path entries, by position. */
typedef enum GRCORE_BarrierEntry {
  GRCORE_BARRIER_ENTRY_STORE = 0,      ///< Store a raw pointer.
  GRCORE_BARRIER_ENTRY_STORE_WORD = 1, ///< Store a value word.
  GRCORE_BARRIER_ENTRY_WEAK_READ = 2,  ///< Read a raw pointer weak slot.
  GRCORE_BARRIER_ENTRY_WEAK_READ_WORD = 3, ///< Read a value word weak slot.
} GRCORE_BarrierEntry;

/** @brief Elision flags: a store a code generator may emit plainly. Unset
 *  means not sound; a code generator elides nothing a flag does not state. */
typedef enum GRCORE_BarrierElision {
  /** The stored value is statically not a reference (an immediate under the
   *  storing engine's codec). */
  GRCORE_ELIDE_NOT_A_REFERENCE = 1u << 0,
  /** The holder was allocated since the last GC point. */
  GRCORE_ELIDE_NEW_HOLDER = 1u << 1,
  GRCORE_ELIDE_ALL = (1u << 2) - 1u ///< Every flag of this format version.
} GRCORE_BarrierElision;

/**
 * @brief The barrier descriptor: what a heap reports for its mode, and a
 *   code generator reads. Filled by the heap; `size` is `sizeof` it as the
 *   heap was built.
 *
 * A slow-path entry is a leaf: not a GC point, no allocation the caller can
 * observe, every register preserved but the ones `scratch_mask` names.
 */
typedef struct GRCORE_BarrierDescriptor {
  size_t size;              ///< `sizeof(GRCORE_BarrierDescriptor)`.
  uint32_t format_version;  ///< ::GRCORE_COLLECTOR_FORMAT_VERSION.
  uint32_t mode_id;         ///< The collector's mode; never MODE_NONE.
  uint32_t mode_version;    ///< Changes with anything below.
  uint32_t store_form;      ///< A ::GRCORE_StoreForm.
  uint32_t weak_read_form;  ///< A ::GRCORE_WeakReadForm.
  uint32_t elisions;        ///< ::GRCORE_BarrierElision flags.
  /** Registers a slow-path entry may change besides its result, as a bit
   *  per register in the target's numbering. */
  uint64_t scratch_mask;
  /** Offsets in the state block, header offsets, masks and shifts; what each
   *  means is the form's. Unused ones are zero. */
  uint64_t constants[GRCORE_COLLECTOR_CONSTANTS];
  /** By ::GRCORE_BarrierEntry. A form that calls one has it non-NULL. */
  GRCORE_CollectorEntry entries[GRCORE_BARRIER_ENTRIES];
} GRCORE_BarrierDescriptor;

/** @brief How compiled code allocates. */
typedef enum GRCORE_AllocForm {
  /** Every allocation calls `slow_path`. */
  GRCORE_ALLOC_FORM_CALL = 0,
  /**
   * Bump a cursor: load the cursor and the limit from the state block, round
   * the size up to `rounding`, and if it is at most `max_fast_bytes` and the
   * cursor plus the header and the size is at most the limit, store the new
   * cursor, write the header words and use the zeroed memory behind them;
   * otherwise call `slow_path`. The memory between the cursor and the limit is
   * zero. A heap forces every allocation down the slow path by making the
   * limit equal the cursor, which is how torture, a deterministic trigger, an
   * allocation hook and a quiet window's bound take effect with no test on
   * the fast path.
   */
  GRCORE_ALLOC_FORM_BUMP = 1,
  GRCORE_ALLOC_FORM_COUNT ///< One past the last form.
} GRCORE_AllocForm;

/**
 * @brief The allocation descriptor: the same kind of format for the
 *   allocation fast path.
 *
 * The slow path is a GC point with a stack map: `(state_block, type, bytes)`
 * returning the payload or NULL, as the heap's allocation entry does.
 */
typedef struct GRCORE_AllocDescriptor {
  size_t size;              ///< `sizeof(GRCORE_AllocDescriptor)`.
  uint32_t format_version;  ///< ::GRCORE_COLLECTOR_FORMAT_VERSION.
  uint32_t mode_id;         ///< As the barrier descriptor's.
  uint32_t mode_version;    ///< As the barrier descriptor's.
  uint32_t form;            ///< A ::GRCORE_AllocForm.
  uint32_t cursor_offset;   ///< BUMP: the cursor's offset in the state block.
  uint32_t limit_offset;    ///< BUMP: the limit's offset in the state block.
  uint32_t rounding;        ///< BUMP: a power of two the size is rounded to.
  uint32_t max_fast_bytes;  ///< BUMP: the largest size the fast path serves.
  uint32_t header_words;    ///< BUMP: how many header words precede a payload.
  /** BUMP: which header word holds the type, and which the rounded size;
   *  `header_words` or more for none. */
  uint32_t type_word;
  uint32_t size_word;       ///< As `type_word`.
  /** BUMP: each header word's fixed bits, to which the type or the size is
   *  added in its word. */
  uint64_t header_template[GRCORE_ALLOC_HEADER_WORDS];
  /** Further constants; what each means is the form's. */
  uint64_t constants[GRCORE_COLLECTOR_CONSTANTS];
  GRCORE_CollectorEntry slow_path; ///< Never NULL.
} GRCORE_AllocDescriptor;

/** @brief What code records about the descriptors it was compiled against. */
typedef struct GRCORE_CollectorStamp {
  uint32_t format_version; ///< ::GRCORE_COLLECTOR_FORMAT_VERSION.
  uint32_t mode_id;        ///< ::GRCORE_COLLECTOR_MODE_NONE if it used neither.
  uint32_t mode_version;   ///< The descriptors' mode version.
} GRCORE_CollectorStamp;

/**
 * @brief Checks a barrier descriptor: its size, format version, a mode id
 *   that is not MODE_NONE, known forms and flags, and an entry for each form
 *   that calls one.
 *
 * @param descriptor The descriptor.
 * @param out_reason Receives a static string naming the first fault; may be
 *   NULL.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID.
 */
GRCORE_API GRCORE_Result grcore_barrier_descriptor_check(
    const GRCORE_BarrierDescriptor * descriptor, const char ** out_reason);

/**
 * @brief Checks an allocation descriptor: its size, format version, mode id,
 *   a known form and a slow path; for BUMP, a power-of-two rounding of at
 *   least 8, a fast-path bound that is a multiple of it, distinct 8-aligned
 *   cursor and limit offsets, and at most ::GRCORE_ALLOC_HEADER_WORDS header
 *   words.
 *
 * @param descriptor The descriptor.
 * @param out_reason As for ::grcore_barrier_descriptor_check.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID.
 */
GRCORE_API GRCORE_Result grcore_alloc_descriptor_check(
    const GRCORE_AllocDescriptor * descriptor, const char ** out_reason);

/**
 * @brief Attaches a collector to the context's cell: the heap calls this when
 *   it attaches, and with every argument NULL when it detaches.
 *
 * The descriptors are the heap's, read in place, and must stay as they are
 * until it detaches. Both must pass their check and name the same mode id and
 * version.
 *
 * @param context The context. The caller must own it.
 * @param state_block The address compiled code reaches the heap's state
 *   through. This library stores it and never reads through it.
 * @param barrier The barrier descriptor.
 * @param alloc The allocation descriptor.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL context, a non-owner,
 *   a descriptor that fails its check, two that disagree, a collector already
 *   attached, a detach with nothing attached, or a mix of NULL and non-NULL
 *   arguments. Nothing changes on a refusal.
 */
GRCORE_API GRCORE_Result grcore_context_set_collector(GRCORE_Context * context,
    void * state_block, const GRCORE_BarrierDescriptor * barrier,
    const GRCORE_AllocDescriptor * alloc);

/**
 * @brief The cell's word: the attached heap's state block. Any thread.
 *
 * @param context The context.
 * @return The address, or NULL when no collector is attached or `context` is
 *   NULL.
 */
GRCORE_API void * grcore_context_collector_cell(const GRCORE_Context * context);

/**
 * @brief The attached heap's barrier descriptor, which a code generator reads
 *   at compile time. Any thread.
 *
 * @return The descriptor, or NULL when none is attached or `context` is NULL.
 */
GRCORE_API const GRCORE_BarrierDescriptor * grcore_context_barrier_descriptor(
    const GRCORE_Context * context);

/**
 * @brief The attached heap's allocation descriptor. Any thread.
 *
 * @return The descriptor, or NULL when none is attached or `context` is NULL.
 */
GRCORE_API const GRCORE_AllocDescriptor * grcore_context_alloc_descriptor(
    const GRCORE_Context * context);

/**
 * @brief The stamp of code compiled against the context's descriptors now.
 *
 * @return The attached heap's format version, mode id and mode version; for a
 *   context with none attached (or NULL), the ::GRCORE_COLLECTOR_MODE_NONE
 *   stamp.
 */
GRCORE_API GRCORE_CollectorStamp grcore_context_collector_stamp(
    const GRCORE_Context * context);

/**
 * @brief The binding check: may code with this stamp run in this context?
 *
 * Code stamped ::GRCORE_COLLECTOR_MODE_NONE (of this format version) binds to
 * any context. Other code binds only to a context whose attached heap reports
 * the same format version, mode id and mode version.
 *
 * @param context The context.
 * @param stamp The code's stamp.
 * @param out_reason Receives a static string on a refusal, naming what
 *   differs; may be NULL.
 * @return ::GRCORE_OK; ::GRCORE_ERR_UNSUPPORTED when it does not bind;
 *   ::GRCORE_ERR_INVALID for a NULL argument.
 */
GRCORE_API GRCORE_Result grcore_collector_bind(const GRCORE_Context * context,
    const GRCORE_CollectorStamp * stamp, const char ** out_reason);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_A_COLLECTOR_H */
