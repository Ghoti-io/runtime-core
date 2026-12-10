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
 * The call request (a/call_request.h, AD-23): kept on the stack between the
 * callback that makes it and the engine's take or drop.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "guest_internal.h"

#include <ghoti.io/runtime-core/a/call_request.h>
#include <ghoti.io/runtime-core/a/continuation.h>
#include <ghoti.io/runtime-core/b/budget.h>

#include <string.h>

static bool owned(const GRCORE_Stack * stack) {
  return stack != NULL && grcore_context_is_owner(stack->context);
}

/* The engine of the top frame; zero for an empty stack. */
static GRCORE_EngineId top_engine(const GRCORE_Stack * stack) {
  GRCORE_FrameHeader h;
  if (stack->top == 0 ||
      !grcore_stack_read_frame(stack, (GRCORE_FrameRef){stack->top}, &h)) {
    return 0;
  }
  return h.engine;
}

static bool counted(const uint64_t * words, size_t count) {
  return words != NULL || count == 0;
}

GRCORE_Result grcore_call_request(
    GRCORE_Stack * stack, const GRCORE_CallRequest * request) {
  if (request == NULL || !owned(stack) || stack->request.pending ||
      request->callee_engine == 0 ||
      request->callee_engine > stack->engine_count ||
      request->continuation >= UINT32_MAX ||
      request->callback == GRCORE_CONTINUATION_STEP_FINISH ||
      !counted(request->args, request->arg_count) ||
      !counted(request->saved, request->saved_count) ||
      request->arg_count > GRCORE_FRAME_MAX_SLOTS ||
      request->saved_count >
          GRCORE_FRAME_MAX_SLOTS - GRCORE_CONTINUATION_FIXED_SLOTS) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_EngineId caller = top_engine(stack);
  if (caller == 0) {
    return GRCORE_ERR_INVALID;
  }
  size_t total = request->arg_count + request->saved_count;
  if (total > stack->request.capacity) {
    /* Grown to exactly what is asked; the old words hold nothing live. */
    const GRCORE_Allocator * a = grcore_context_allocator(stack->context);
    if (total > SIZE_MAX / sizeof(uint64_t)) {
      return GRCORE_ERR_OOM;
    }
    uint64_t refusals = grcore_context_memory_refusals(stack->context);
    uint64_t * grown = a->malloc_fn(a->ctx, total * sizeof(uint64_t));
    if (grown == NULL) {
      return grcore_guest_alloc_failure(stack->context, refusals);
    }
    a->free_fn(a->ctx, stack->request.words);
    stack->request.words = grown;
    stack->request.capacity = total;
  }
  if (request->arg_count != 0) {
    memcpy(stack->request.words, request->args,
        request->arg_count * sizeof(uint64_t));
  }
  if (request->saved_count != 0) {
    memcpy(stack->request.words + request->arg_count, request->saved,
        request->saved_count * sizeof(uint64_t));
  }
  stack->request.caller_engine = caller;
  stack->request.callee_engine = request->callee_engine;
  stack->request.callee = request->callee;
  stack->request.callback = request->callback;
  stack->request.continuation = request->continuation;
  stack->request.arg_count = request->arg_count;
  stack->request.saved_count = request->saved_count;
  stack->request.pending = true;
  return GRCORE_OK;
}

bool grcore_call_request_pending(const GRCORE_Stack * stack) {
  return stack != NULL && stack->request.pending;
}

GRCORE_Result grcore_call_request_peek(
    const GRCORE_Stack * stack, GRCORE_CallTarget * out_target) {
  if (out_target == NULL || stack == NULL || !stack->request.pending) {
    return GRCORE_ERR_INVALID;
  }
  out_target->callee_engine = stack->request.callee_engine;
  out_target->callee = stack->request.callee;
  out_target->arg_count = stack->request.arg_count;
  return GRCORE_OK;
}

void grcore_call_request_clear(GRCORE_Stack * stack) {
  stack->request.pending = false;
  stack->request.caller_engine = 0;
  stack->request.callee_engine = 0;
  stack->request.callee = 0;
  stack->request.callback = 0;
  stack->request.continuation = 0;
  stack->request.arg_count = 0;
  stack->request.saved_count = 0;
}

GRCORE_Result grcore_call_request_take(GRCORE_Stack * stack, uint32_t step,
    uint64_t * out_args, size_t args_capacity, GRCORE_FrameRef * out_record) {
  if (out_record == NULL || !owned(stack) || !stack->request.pending ||
      top_engine(stack) != stack->request.caller_engine ||
      args_capacity < stack->request.arg_count ||
      (out_args == NULL && stack->request.arg_count != 0)) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_FrameRef record;
  /* The push may grow the stack buffer; the words are the request's own. */
  GRCORE_Result r = grcore_continuation_push(stack,
      stack->request.caller_engine, stack->request.callback,
      stack->request.continuation, step,
      stack->request.words + stack->request.arg_count,
      stack->request.saved_count, &record);
  if (r != GRCORE_OK) {
    return r;
  }
  if (stack->request.arg_count != 0) {
    memcpy(out_args, stack->request.words,
        stack->request.arg_count * sizeof(uint64_t));
  }
  grcore_call_request_clear(stack);
  *out_record = record;
  return GRCORE_OK;
}

GRCORE_Result grcore_call_request_drop(GRCORE_Stack * stack) {
  if (!owned(stack) || !stack->request.pending) {
    return GRCORE_ERR_INVALID;
  }
  grcore_call_request_clear(stack);
  return GRCORE_OK;
}

void grcore_call_request_roots(GRCORE_Context * context, GRCORE_Stack * stack,
    const GRCORE_RootVisitor * visitor) {
  if (!stack->request.pending || visitor->slot == NULL) {
    return;
  }
  /* The callee and its arguments are the callee engine's values; the saved
   * values are the calling engine's. */
  (void)grcore_context_set_root_codec(context,
      grcore_engine_codec(stack->engines[stack->request.callee_engine - 1]));
  visitor->slot(visitor->user, &stack->request.callee);
  for (size_t i = 0; i < stack->request.arg_count; i++) {
    visitor->slot(visitor->user, &stack->request.words[i]);
  }
  (void)grcore_context_set_root_codec(context,
      grcore_engine_codec(stack->engines[stack->request.caller_engine - 1]));
  for (size_t i = 0; i < stack->request.saved_count; i++) {
    visitor->slot(visitor->user, &stack->request.words[stack->request.arg_count + i]);
  }
}
