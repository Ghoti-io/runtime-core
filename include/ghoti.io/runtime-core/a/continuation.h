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
 * @file continuation.h
 * @stability free
 *
 * The continuation record a host callback leaves when it returns `PENDING`
 * (AD-23, AD-17).
 *
 * A host callback (a native, or a type's operation) that needs guest code run
 * does not call it from C. It returns `PENDING` to its engine at once, naming
 * the guest call it wants, a continuation to run with the result, and the
 * values the continuation needs. The engine then asks core to keep that as a
 * record (::grcore_continuation_push), pushes the guest callee as an ordinary
 * guest frame above it, and runs it. No host C frame is live while the callee
 * runs, so a pause, a resume on another thread, a snapshot or a limit unwind
 * crosses the record as it crosses any frame: the record is data on the guest
 * stack.
 *
 * **The record is a frame** of kind ::GRCORE_FRAME_BOUNDARY, pushed by core
 * above the frame it continues. Its header names the engine whose callback
 * returned `PENDING`, its poll identity is the continued operation's, and its
 * callback position is the callback's step with the poll index at 0 and
 * `continuation` c + 1, c being the continuation it waits to run. Its slots,
 * fixed:
 *
 * | Slot | Content |
 * | --- | --- |
 * | 0 | ::GRCORE_CONTINUATION_VERSION |
 * | 1 | The callback id the engine registered for the callback |
 * | 2 | The continuation index |
 * | 3 | The callback's dispatch step |
 * | 4 | The callee's ::GRCORE_CalleeStatus |
 * | 5 | `n`, the count of saved values |
 * | 6 | The delivered value (a VALUE slot) |
 * | 7 to 7 + n - 1 | The saved values (VALUE slots) |
 *
 * Core reads a record's slots by that table, never by the engine's descriptor
 * (whose `slot_kind`, `roots`, `unwind` and scope hooks are never called for
 * a record), and traces its VALUE slots with the engine's codec.
 *
 * **The protocol, as the engine runs it:**
 *
 * 1. The callback returns `PENDING`. The engine copies the callback's live
 *    handles into ::grcore_continuation_push's values and releases the
 *    callback's scope and pins. The continued frame stays inside the
 *    callback's step (::grcore_stack_callback_begin), so a walk shows where it
 *    waits.
 * 2. The engine pushes the callee's guest frame above the record and runs it.
 *    It may pause, unwind, migrate or be snapshotted like any guest frame.
 * 3. The callee returns: the engine pops its frames and calls
 *    ::grcore_continuation_deliver with ::GRCORE_CALLEE_RETURNED and the
 *    result. It raises a guest exception: the engine, propagating it, stops
 *    at the record and delivers ::GRCORE_CALLEE_RAISED with the exception.
 * 4. The engine reads the record (::grcore_continuation_read,
 *    ::grcore_continuation_value), roots what it read, and calls
 *    ::grcore_continuation_resume, which pops the record, restarts the
 *    callback poll index of the frame below and enters continuation c there
 *    (its callback position's `continuation` becomes c + 1, so its polls are
 *    told apart from the ones the callback made before `PENDING`). It then
 *    runs the continuation,
 *    once, with the saved values and the delivered one; an error the
 *    continuation returns after ::GRCORE_CALLEE_RAISED is raised again at its
 *    return.
 *
 * A limit unwind (fuel, memory, terminate) pops a record like any frame and
 * runs no continuation. A record cannot outlive the frame it continues.
 *
 * **A step's finish (RC-43).** A frame rebuilt for the interpreter in the middle
 * of an operation (a compiled frame's forced exit after the first half of a
 * dispatch step ran, a getter called) names the step and the value to deliver
 * there with a record whose callback id is ::GRCORE_CONTINUATION_STEP_FINISH,
 * pushed already delivered by ::grcore_continuation_push_delivered. The
 * interpreter, finding it above a frame it is about to dispatch, reads it,
 * roots its values and resumes it as in step 4; the frame below leaves any
 * callback it was in, and the engine runs the step's finish once with the
 * delivered value (raising it at the operation when it was
 * ::GRCORE_CALLEE_RAISED). So the first half never runs twice, across a pause,
 * a migration or a snapshot between the rebuild and the finish.
 *
 * A continuation that itself returns `PENDING` pushes a new record above the
 * frame below, as in step 1. A callee that has no guest frame (a native, or a
 * callable instance) is called by the engine with the record on top, and if
 * that callback returns `PENDING` its record is pushed above this one: records
 * of a chain stack, innermost on top.
 */
#ifndef GHOTI_IO_GRCORE_A_CONTINUATION_H
#define GHOTI_IO_GRCORE_A_CONTINUATION_H

#include <ghoti.io/runtime-core/macros.h>
#include <ghoti.io/runtime-core/a/stack.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief What a guest-stack frame is (AD-17). There is no third kind. */
typedef enum {
  GRCORE_FRAME_GUEST = 0,    ///< An engine's frame; slot kinds from its descriptor.
  GRCORE_FRAME_BOUNDARY = 1  ///< A continuation record; slot kinds from core.
} GRCORE_FrameKind;

/** @brief The record format this version writes and reads. */
#define GRCORE_CONTINUATION_VERSION 1u

/** @brief The callback id of a step-finish record (RC-43): no callback; the
 *  frame below finishes the record's dispatch step with the delivered value.
 *  No callback may be registered or requested with it. */
#define GRCORE_CONTINUATION_STEP_FINISH UINT64_MAX

/** @brief The record's fixed slots, before the saved values. */
#define GRCORE_CONTINUATION_FIXED_SLOTS 7u

/** @brief Where the record's callee is. */
typedef enum {
  GRCORE_CALLEE_RUNNING = 0,  ///< Not yet delivered.
  GRCORE_CALLEE_RETURNED = 1, ///< It returned; the delivered value is its result.
  GRCORE_CALLEE_RAISED = 2    ///< It raised a guest exception, the delivered value.
} GRCORE_CalleeStatus;

/** @brief A record's fixed fields, as ::grcore_continuation_read gives them. */
typedef struct GRCORE_Continuation {
  GRCORE_EngineId engine;     ///< The engine whose callback returned `PENDING`.
  uint64_t callback;          ///< The callback id.
  uint64_t continuation;      ///< The continuation index.
  uint32_t step;              ///< The callback's dispatch step.
  GRCORE_CalleeStatus status; ///< Where the callee is.
  uint64_t delivered;         ///< The delivered value word; zero while running.
  size_t value_count;         ///< Saved values.
} GRCORE_Continuation;

/**
 * @brief A frame's kind.
 *
 * @param stack The stack.
 * @param frame The frame.
 * @param out_kind Receives the kind. Written only on success.
 * @return ::GRCORE_OK or ::GRCORE_ERR_INVALID.
 */
GRCORE_API GRCORE_Result grcore_stack_frame_kind(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, GRCORE_FrameKind * out_kind);

/**
 * @brief Keeps a record for a callback that returned `PENDING`: pushes it on
 *   top of the stack, above the frame it continues.
 *
 * The top frame must be `engine`'s: the guest frame whose operation called the
 * callback, or, for a callback called as a callee with no guest frame, the
 * record that call continues. The record takes that frame's poll identity.
 * Pushing it enters one level of guest depth, as any push does.
 *
 * @param stack The stack. The caller must own its context.
 * @param engine The engine whose callback returned `PENDING`.
 * @param callback The callback's registered id.
 * @param continuation The continuation index; below `UINT32_MAX`, since a
 *   callback position carries it as c + 1 in 32 bits.
 * @param step The callback's dispatch step.
 * @param values The saved values, as value words of `engine`'s encoding; may
 *   be NULL when `value_count` is 0.
 * @param value_count How many.
 * @param out_record Receives the record. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_LIMIT or ::GRCORE_ERR_OOM as
 *   ::grcore_stack_push; ::GRCORE_ERR_INVALID for a NULL argument, a
 *   non-owner, an empty stack, a top frame of another engine, a `callback` of
 *   ::GRCORE_CONTINUATION_STEP_FINISH, or more values than a frame can hold.
 *   A failure pushes nothing.
 */
GRCORE_API GRCORE_Result grcore_continuation_push(GRCORE_Stack * stack,
    GRCORE_EngineId engine, uint64_t callback, uint64_t continuation,
    uint32_t step, const uint64_t * values, size_t value_count,
    GRCORE_FrameRef * out_record);

/**
 * @brief Names the dispatch step a rebuilt frame finishes, and the value it
 *   finishes with (RC-43): pushes a step-finish record, already delivered,
 *   above the frame.
 *
 * The top frame must be `engine`'s: the frame rebuilt for the interpreter.
 * The record's callback id is ::GRCORE_CONTINUATION_STEP_FINISH, its
 * continuation index 0, its poll identity the frame's, and its callback
 * position outside any callback (all zero; `step` is the record's slot 3, which
 * ::grcore_continuation_read gives). ::grcore_continuation_read and
 * ::grcore_continuation_value read it, and ::grcore_continuation_resume pops
 * it, leaving the frame below outside any callback.
 *
 * @param stack The stack. The caller must own its context.
 * @param engine The engine whose frame was rebuilt.
 * @param step The dispatch step whose finish runs.
 * @param status ::GRCORE_CALLEE_RETURNED (finish with `word`) or
 *   ::GRCORE_CALLEE_RAISED (raise `word` at the operation).
 * @param word The value, as a value word of `engine`'s encoding.
 * @param values Saved values the finish needs; may be NULL when
 *   `value_count` is 0.
 * @param value_count How many.
 * @param out_record Receives the record. Written only on success.
 * @return As ::grcore_continuation_push; ::GRCORE_ERR_INVALID also for a
 *   `status` that is not returned or raised.
 */
GRCORE_API GRCORE_Result grcore_continuation_push_delivered(
    GRCORE_Stack * stack, GRCORE_EngineId engine, uint32_t step,
    GRCORE_CalleeStatus status, uint64_t word, const uint64_t * values,
    size_t value_count, GRCORE_FrameRef * out_record);

/**
 * @brief A record's fixed fields.
 *
 * @param stack The stack.
 * @param record The record.
 * @param out Receives them. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or a frame that is not a
 *   record.
 */
GRCORE_API GRCORE_Result grcore_continuation_read(const GRCORE_Stack * stack,
    GRCORE_FrameRef record, GRCORE_Continuation * out);

/**
 * @brief One of a record's saved values.
 *
 * @param stack The stack.
 * @param record The record.
 * @param index Which, below the record's value count.
 * @param out_word Receives the value word. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL, a frame that is not a
 *   record, or an index past the count.
 */
GRCORE_API GRCORE_Result grcore_continuation_value(const GRCORE_Stack * stack,
    GRCORE_FrameRef record, size_t index, uint64_t * out_word);

/**
 * @brief The callee returned or raised: records how, and the value.
 *
 * The record must be the top frame (the callee's frames are popped) and its
 * callee still running: a record is delivered to once.
 *
 * @param stack The stack. The caller must own its context.
 * @param record The record.
 * @param status ::GRCORE_CALLEE_RETURNED or ::GRCORE_CALLEE_RAISED.
 * @param word The result, or the exception, as a value word.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID otherwise (nothing changes).
 */
GRCORE_API GRCORE_Result grcore_continuation_deliver(GRCORE_Stack * stack,
    GRCORE_FrameRef record, GRCORE_CalleeStatus status, uint64_t word);

/**
 * @brief Pops a delivered record so that its continuation can run.
 *
 * The record must be the top frame and delivered to. Its values die with it:
 * read them first and root them. The frame below has its callback poll index
 * restarted and enters the record's continuation c (its callback position is
 * the record's step, poll index 0, `continuation` c + 1), or, for a
 * step-finish record, leaves any callback it was in; a record below, of a
 * chain, keeps its own step and continuation. The frame below is returned.
 *
 * @param stack The stack. The caller must own its context.
 * @param record The record.
 * @param out_below Receives the frame below, which the continuation
 *   continues. May be NULL.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID otherwise (nothing changes).
 */
GRCORE_API GRCORE_Result grcore_continuation_resume(GRCORE_Stack * stack,
    GRCORE_FrameRef record, GRCORE_FrameRef * out_below);

/**
 * @brief Delivers the callee's value to the record on top, reads the record
 *   and pops it, in one call: ::grcore_continuation_deliver,
 *   ::grcore_continuation_read, ::grcore_continuation_value and
 *   ::grcore_continuation_resume, for an engine on its return path.
 *
 * The record must be the top frame and its callee still running. The words
 * copied out are no longer roots once it returns: the engine roots them.
 *
 * @param stack The stack. The caller must own its context.
 * @param status ::GRCORE_CALLEE_RETURNED or ::GRCORE_CALLEE_RAISED.
 * @param word The result, or the exception, as a value word.
 * @param out Receives the record's fields, with `status` and `delivered` as
 *   delivered.
 * @param values Receives the first `value_capacity` saved values (all of them
 *   when `out->value_count` is no larger). May be NULL with a capacity of 0.
 * @param value_capacity How many words `values` holds.
 * @param out_below Receives the frame below. May be NULL.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID otherwise (nothing changes).
 */
GRCORE_API GRCORE_Result grcore_continuation_finish(GRCORE_Stack * stack,
    GRCORE_CalleeStatus status, uint64_t word, GRCORE_Continuation * out,
    uint64_t * values, size_t value_capacity, GRCORE_FrameRef * out_below);

/**
 * @brief The innermost frame that is no continuation record: the frame of the
 *   function running, or waiting for a callback's call.
 *
 * @param stack The stack.
 * @return The frame; the null reference when there is none.
 */
GRCORE_API GRCORE_FrameRef grcore_stack_guest_frame(
    const GRCORE_Stack * stack);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_A_CONTINUATION_H */
