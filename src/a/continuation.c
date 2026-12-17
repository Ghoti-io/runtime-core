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
 * The continuation record (AD-23, RC-1): a frame of its own kind on the
 * guest stack, read by a fixed layout.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "guest_internal.h"

#include <ghoti.io/runtime-core/a/continuation.h>

#include <string.h>

/* The fixed slots, by index (a/continuation.h). */
enum {
  REC_VERSION = 0,
  REC_CALLBACK = 1,
  REC_CONTINUATION = 2,
  REC_STEP = 3,
  REC_STATUS = 4,
  REC_COUNT = 5,
  REC_DELIVERED = 6
};

bool grcore_frame_slot_is_value(const GRCORE_FrameHeader * h,
    const GRCORE_AbstractFrame * frame, size_t index) {
  if (h->kind == GRCORE_FRAME_BOUNDARY) {
    return index >= REC_DELIVERED;
  }
  const GRCORE_EngineDescriptor * d = frame->descriptor;
  return d->slot_kind != NULL && d->slot_kind(frame, index) == GRCORE_SLOT_VALUE;
}

static bool owned(const GRCORE_Stack * stack) {
  return stack != NULL && grcore_context_is_owner(stack->context);
}

static uint64_t * slots_at(const GRCORE_Stack * stack, size_t offset) {
  return (uint64_t *)(void *)(stack->buffer + offset + GRCORE_FRAME_HEADER);
}

static uint64_t slot(const GRCORE_Stack * stack, size_t offset, size_t i) {
  uint64_t w;
  memcpy(&w, stack->buffer + offset + GRCORE_FRAME_HEADER + 8u * i, sizeof w);
  return w;
}

static void set_slot(GRCORE_Stack * stack, size_t offset, size_t i, uint64_t w) {
  memcpy(stack->buffer + offset + GRCORE_FRAME_HEADER + 8u * i, &w, sizeof w);
}

/* A live record: the frame reads as a frame and is one. */
static bool read_record(const GRCORE_Stack * stack, GRCORE_FrameRef ref,
    GRCORE_FrameHeader * h) {
  return grcore_stack_read_frame(stack, ref, h) &&
      h->kind == GRCORE_FRAME_BOUNDARY &&
      h->slot_count >= GRCORE_CONTINUATION_FIXED_SLOTS;
}

GRCORE_Result grcore_stack_frame_kind(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, GRCORE_FrameKind * out_kind) {
  GRCORE_FrameHeader h;
  if (out_kind == NULL || !grcore_stack_read_frame(stack, frame, &h)) {
    return GRCORE_ERR_INVALID;
  }
  *out_kind = (GRCORE_FrameKind)h.kind;
  return GRCORE_OK;
}

/* Pushes a record above the top frame, which must be `engine`'s. A callback's
 * record waits inside the callback's step, in continuation c; a step-finish
 * record (RC-43) is outside any callback, its step in its slot alone. */
static GRCORE_Result push_record(GRCORE_Stack * stack, GRCORE_EngineId engine,
    uint64_t callback, uint64_t continuation, uint32_t step,
    const uint64_t * values, size_t value_count, GRCORE_FrameRef * out_record) {
  GRCORE_FrameHeader below;
  if (out_record == NULL || !owned(stack) || stack->top == 0 ||
      (values == NULL && value_count != 0) || continuation >= UINT32_MAX ||
      value_count > GRCORE_FRAME_MAX_SLOTS - GRCORE_CONTINUATION_FIXED_SLOTS ||
      !grcore_stack_read_frame(stack, (GRCORE_FrameRef){stack->top}, &below) ||
      below.engine != engine) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_FrameRef ref;
  GRCORE_Result r = grcore_stack_push(
      stack, engine, GRCORE_CONTINUATION_FIXED_SLOTS + value_count, &ref);
  if (r != GRCORE_OK) {
    return r;
  }
  bool finish = callback == GRCORE_CONTINUATION_STEP_FINISH;
  /* The push wrote a guest frame with its slots zeroed; make it a record. The
   * identity is the continued operation's, and the callback position is the
   * callback's step with no poll made yet. */
  GRCORE_FrameHeader h;
  memcpy(&h, stack->buffer + ref.offset, sizeof h);
  h.function = below.function;
  h.offset = below.offset;
  h.guest_function = 0; /* a record pairs with no compiled frame */
  h.step = finish ? 0u : step; /* outside a callback a position has no step */
  h.callback_poll = 0;
  h.callback_polls = 0;
  h.in_callback = finish ? 0 : 1;
  h.continuation = finish ? 0u : (uint32_t)continuation + 1u;
  h.kind = GRCORE_FRAME_BOUNDARY;
  memcpy(stack->buffer + ref.offset, &h, sizeof h);
  set_slot(stack, ref.offset, REC_VERSION, GRCORE_CONTINUATION_VERSION);
  set_slot(stack, ref.offset, REC_CALLBACK, callback);
  set_slot(stack, ref.offset, REC_CONTINUATION, continuation);
  set_slot(stack, ref.offset, REC_STEP, step);
  set_slot(stack, ref.offset, REC_STATUS, GRCORE_CALLEE_RUNNING);
  set_slot(stack, ref.offset, REC_COUNT, value_count);
  if (value_count != 0) {
    memcpy(slots_at(stack, ref.offset) + GRCORE_CONTINUATION_FIXED_SLOTS, values,
        8u * value_count);
  }
  *out_record = ref;
  return GRCORE_OK;
}

GRCORE_Result grcore_continuation_push(GRCORE_Stack * stack,
    GRCORE_EngineId engine, uint64_t callback, uint64_t continuation,
    uint32_t step, const uint64_t * values, size_t value_count,
    GRCORE_FrameRef * out_record) {
  if (callback == GRCORE_CONTINUATION_STEP_FINISH) {
    return GRCORE_ERR_INVALID; /* reserved: push_delivered's */
  }
  return push_record(stack, engine, callback, continuation, step, values,
      value_count, out_record);
}

GRCORE_Result grcore_continuation_push_delivered(GRCORE_Stack * stack,
    GRCORE_EngineId engine, uint32_t step, GRCORE_CalleeStatus status,
    uint64_t word, const uint64_t * values, size_t value_count,
    GRCORE_FrameRef * out_record) {
  if (out_record == NULL ||
      (status != GRCORE_CALLEE_RETURNED && status != GRCORE_CALLEE_RAISED)) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_FrameRef ref;
  GRCORE_Result r = push_record(stack, engine, GRCORE_CONTINUATION_STEP_FINISH,
      0, step, values, value_count, &ref);
  if (r != GRCORE_OK) {
    return r;
  }
  set_slot(stack, ref.offset, REC_DELIVERED, word);
  set_slot(stack, ref.offset, REC_STATUS, (uint64_t)status);
  *out_record = ref;
  return GRCORE_OK;
}

GRCORE_Result grcore_continuation_read(const GRCORE_Stack * stack,
    GRCORE_FrameRef record, GRCORE_Continuation * out) {
  GRCORE_FrameHeader h;
  if (out == NULL || !read_record(stack, record, &h)) {
    return GRCORE_ERR_INVALID;
  }
  out->engine = h.engine;
  out->callback = slot(stack, record.offset, REC_CALLBACK);
  out->continuation = slot(stack, record.offset, REC_CONTINUATION);
  out->step = (uint32_t)slot(stack, record.offset, REC_STEP);
  out->status = (GRCORE_CalleeStatus)slot(stack, record.offset, REC_STATUS);
  out->delivered = slot(stack, record.offset, REC_DELIVERED);
  out->value_count = (size_t)slot(stack, record.offset, REC_COUNT);
  return GRCORE_OK;
}

GRCORE_Result grcore_continuation_value(const GRCORE_Stack * stack,
    GRCORE_FrameRef record, size_t index, uint64_t * out_word) {
  GRCORE_FrameHeader h;
  if (out_word == NULL || !read_record(stack, record, &h) ||
      index >= h.slot_count - GRCORE_CONTINUATION_FIXED_SLOTS) {
    return GRCORE_ERR_INVALID;
  }
  *out_word = slot(stack, record.offset, GRCORE_CONTINUATION_FIXED_SLOTS + index);
  return GRCORE_OK;
}

GRCORE_Result grcore_continuation_deliver(GRCORE_Stack * stack,
    GRCORE_FrameRef record, GRCORE_CalleeStatus status, uint64_t word) {
  GRCORE_FrameHeader h;
  if (!owned(stack) || record.offset != stack->top ||
      !read_record(stack, record, &h) ||
      (status != GRCORE_CALLEE_RETURNED && status != GRCORE_CALLEE_RAISED) ||
      slot(stack, record.offset, REC_STATUS) != GRCORE_CALLEE_RUNNING) {
    return GRCORE_ERR_INVALID;
  }
  set_slot(stack, record.offset, REC_DELIVERED, word);
  set_slot(stack, record.offset, REC_STATUS, (uint64_t)status);
  return GRCORE_OK;
}

/* Pops the record on top, whose header is `h`, and continues the frame below. */
static GRCORE_Result resume_top(GRCORE_Stack * stack, GRCORE_FrameRef record,
    const GRCORE_FrameHeader * h, GRCORE_FrameRef * out_below) {
  uint32_t step = (uint32_t)slot(stack, record.offset, REC_STEP);
  uint32_t phase = h->continuation;
  bool finish =
      slot(stack, record.offset, REC_CALLBACK) == GRCORE_CONTINUATION_STEP_FINISH;
  if (grcore_stack_pop(stack) != GRCORE_OK) {
    return GRCORE_ERR_INTERNAL;
  }
  /* The continuation resumes the callback's step in the frame below: a guest
   * frame takes the record's step and enters the record's continuation, so a
   * poll in it is told apart from the same-numbered poll before `PENDING`; a
   * record below (a chain) keeps its own step and continuation. In both the
   * callback poll index restarts (AD-23). */
  GRCORE_FrameRef below = {stack->top};
  GRCORE_FrameHeader b;
  if (grcore_stack_read_frame(stack, below, &b)) {
    if (b.kind == GRCORE_FRAME_BOUNDARY) {
      grcore_stack_enter_callback(stack, below, b.step, b.continuation);
    } else if (finish) {
      /* A step's finish (RC-43) runs outside any callback: its polls are the
       * operation's own. */
      grcore_stack_leave_callback(stack, below);
    } else {
      grcore_stack_enter_callback(stack, below, step, phase);
    }
  }
  if (out_below != NULL) {
    *out_below = below;
  }
  return GRCORE_OK;
}

GRCORE_Result grcore_continuation_resume(GRCORE_Stack * stack,
    GRCORE_FrameRef record, GRCORE_FrameRef * out_below) {
  GRCORE_FrameHeader h;
  if (!owned(stack) || record.offset != stack->top ||
      !read_record(stack, record, &h) ||
      slot(stack, record.offset, REC_STATUS) == GRCORE_CALLEE_RUNNING) {
    return GRCORE_ERR_INVALID;
  }
  return resume_top(stack, record, &h, out_below);
}

GRCORE_Result grcore_continuation_finish(GRCORE_Stack * stack,
    GRCORE_CalleeStatus status, uint64_t word, GRCORE_Continuation * out,
    uint64_t * values, size_t value_capacity, GRCORE_FrameRef * out_below) {
  GRCORE_FrameHeader h;
  GRCORE_FrameRef record = {stack == NULL ? 0 : stack->top};
  if (out == NULL || (values == NULL && value_capacity != 0) || !owned(stack) ||
      !read_record(stack, record, &h) ||
      (status != GRCORE_CALLEE_RETURNED && status != GRCORE_CALLEE_RAISED) ||
      slot(stack, record.offset, REC_STATUS) != GRCORE_CALLEE_RUNNING) {
    return GRCORE_ERR_INVALID;
  }
  out->engine = h.engine;
  out->callback = slot(stack, record.offset, REC_CALLBACK);
  out->continuation = slot(stack, record.offset, REC_CONTINUATION);
  out->step = (uint32_t)slot(stack, record.offset, REC_STEP);
  out->status = status;
  out->delivered = word;
  out->value_count = (size_t)slot(stack, record.offset, REC_COUNT);
  /* No more than the frame holds, whatever a restored count says. */
  size_t copied = h.slot_count - GRCORE_CONTINUATION_FIXED_SLOTS;
  if (copied > out->value_count) {
    copied = out->value_count;
  }
  if (copied > value_capacity) {
    copied = value_capacity;
  }
  if (copied != 0) {
    memcpy(values, slots_at(stack, record.offset) + GRCORE_CONTINUATION_FIXED_SLOTS,
        8u * copied);
  }
  return resume_top(stack, record, &h, out_below);
}

GRCORE_FrameRef grcore_stack_guest_frame(const GRCORE_Stack * stack) {
  GRCORE_FrameRef frame = {stack == NULL ? 0 : stack->top};
  GRCORE_FrameHeader h;
  while (frame.offset != 0 && grcore_stack_read_frame(stack, frame, &h) &&
      h.kind == GRCORE_FRAME_BOUNDARY) {
    frame.offset = (size_t)h.prev;
  }
  return frame;
}
