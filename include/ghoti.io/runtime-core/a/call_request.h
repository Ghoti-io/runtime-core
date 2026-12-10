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
 * @file call_request.h
 * @stability free
 *
 * The call request: how a host callback asks for guest code to be run and to
 * be called again with the result (AD-23, AD-28), the same in every engine
 * and on every tier.
 *
 * A host callback (a native, a lazy factory, a host type's operation) that
 * needs guest code makes a request with ::grcore_call_request and returns its
 * engine's `PENDING` status at once, touching nothing else. The request names
 * the callee (a value of the engine that will run it, which may be another
 * engine of the same context), its arguments, the continuation to run with
 * the result, and the values the continuation needs. It is core's, not the
 * engine's, so the engine that called the callback reads it the same way
 * whether the callback was called by its interpreter or from a compiled
 * native-call site, and a callback of one engine can request a callee of
 * another.
 *
 * **Who does what.**
 *
 * 1. The callback calls ::grcore_call_request and returns `PENDING`. A
 *    callback that returns anything else with a request made is a defect of
 *    the callback: the engine drops the request (::grcore_call_request_drop)
 *    and fails the call as a host-function failure. A callback that returns
 *    `PENDING` with no request made is the same failure.
 * 2. The engine that called it reads the target (::grcore_call_request_peek),
 *    and takes the request (::grcore_call_request_take) with the callback's
 *    dispatch step: core pushes the continuation record (a/continuation.h)
 *    with the saved values, hands back the arguments, and holds nothing more.
 *    On a compiled native-call site the same take happens in the engine's
 *    handler for the call-request status of that site (the compiled tier's
 *    status, beyond OK, deopt and unwind, is the compiler library's).
 * 3. The engine pushes the callee's frame above the record, writes the
 *    arguments into it, and runs it: as one of its own frames, or through a
 *    resumable boundary when the callee is another engine's. The protocol
 *    then goes on as a/continuation.h says: delivery, resume, continuation.
 *
 * **No request crosses a poll.** A request lives from the callback's call to
 * its engine's take or drop, with no poll, pause, snapshot or migration in
 * between. Until then its values are roots (core's root source reports
 * them, each in its own engine's encoding) so an allocation the engine makes
 * while reading it cannot lose them. A snapshot taken with a request made is
 * refused, and a limit unwind (::grcore_unwind_all) drops it. Arguments handed
 * back by the take are raw words again: the engine writes them into the
 * callee's frame before its next allocation or poll.
 *
 * Threads: the context's owner, while it runs.
 */
#ifndef GHOTI_IO_GRCORE_A_CALL_REQUEST_H
#define GHOTI_IO_GRCORE_A_CALL_REQUEST_H

#include <ghoti.io/runtime-core/macros.h>
#include <ghoti.io/runtime-core/a/stack.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A request, as a callback makes it. */
typedef struct GRCORE_CallRequest {
  GRCORE_EngineId callee_engine; ///< The engine whose callee it is.
  uint64_t callee;               ///< The callee: a value word of `callee_engine`'s encoding.
  const uint64_t * args;         ///< The arguments, value words of `callee_engine`'s encoding; may be NULL when `arg_count` is 0.
  size_t arg_count;              ///< How many.
  uint64_t callback;             ///< The callback's registered id, kept in the record; never ::GRCORE_CONTINUATION_STEP_FINISH.
  uint64_t continuation;         ///< The continuation index, below `UINT32_MAX`.
  const uint64_t * saved;        ///< The values the continuation needs, value words of the calling engine's encoding (the top frame's engine); may be NULL when `saved_count` is 0.
  size_t saved_count;            ///< How many.
} GRCORE_CallRequest;

/** @brief What a request calls, as ::grcore_call_request_peek reads it. */
typedef struct GRCORE_CallTarget {
  GRCORE_EngineId callee_engine; ///< The engine whose callee it is.
  uint64_t callee;               ///< The callee's value word.
  size_t arg_count;              ///< The arguments the take hands back.
} GRCORE_CallTarget;

/**
 * @brief Makes a request: called by a host callback, which then returns its
 *   engine's `PENDING` status.
 *
 * The top frame is the frame the callback runs for (its engine is the calling
 * engine; a callback called as a callee with no guest frame runs for the
 * record on top). Every word is copied.
 *
 * @param stack The stack. The caller must own its context.
 * @param request The request.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL, a non-owner, an empty
 *   stack, a request already made and not yet taken or dropped, a callee
 *   engine not registered, a continuation index of `UINT32_MAX` or more, a
 *   `callback` of ::GRCORE_CONTINUATION_STEP_FINISH (reserved, RC-43), a
 *   NULL array with a non-zero count, or more arguments or saved values than a
 *   frame can hold; ::GRCORE_ERR_LIMIT or ::GRCORE_ERR_OOM when the copy
 *   cannot be allocated (past the memory reserve, or the allocator returned
 *   NULL). A failure makes no request.
 */
GRCORE_API GRCORE_Result grcore_call_request(
    GRCORE_Stack * stack, const GRCORE_CallRequest * request);

/**
 * @brief Whether a request is made and not yet taken or dropped.
 *
 * @param stack The stack.
 * @return True if one is; false otherwise, and for NULL.
 */
GRCORE_API bool grcore_call_request_pending(const GRCORE_Stack * stack);

/**
 * @brief What the pending request calls.
 *
 * @param stack The stack.
 * @param out_target Receives the target. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or no request.
 */
GRCORE_API GRCORE_Result grcore_call_request_peek(
    const GRCORE_Stack * stack, GRCORE_CallTarget * out_target);

/**
 * @brief Takes the pending request: pushes its continuation record and hands
 *   back its arguments.
 *
 * The record is ::grcore_continuation_push's, for the top frame's engine,
 * with the request's callback id, continuation index and saved values and the
 * given step. The request is then gone.
 *
 * @param stack The stack. The caller must own its context.
 * @param step The callback's dispatch step.
 * @param out_args Receives the arguments, ::GRCORE_CallTarget's `arg_count`
 *   of them; may be NULL when there are none.
 * @param args_capacity How many words `out_args` holds.
 * @param out_record Receives the record. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL, a non-owner, no
 *   request, a top frame no longer of the engine that was on top when the
 *   request was made, or too small an `out_args`; as ::grcore_continuation_push
 *   otherwise. A failure keeps the request and pushes nothing.
 */
GRCORE_API GRCORE_Result grcore_call_request_take(GRCORE_Stack * stack,
    uint32_t step, uint64_t * out_args, size_t args_capacity,
    GRCORE_FrameRef * out_record);

/**
 * @brief Drops the pending request: the callback that made it did not return
 *   `PENDING`, or the engine refuses it (an opaque operation).
 *
 * @param stack The stack. The caller must own its context.
 * @return ::GRCORE_OK if a request was dropped; ::GRCORE_ERR_INVALID for
 *   NULL, a non-owner, or no request.
 */
GRCORE_API GRCORE_Result grcore_call_request_drop(GRCORE_Stack * stack);

#ifdef __cplusplus
}
#endif
#endif
