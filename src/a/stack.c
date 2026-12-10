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
 * The guest stack (AD-8, AD-17, AD-18).
 *
 * A byte buffer of frames, each a 40-byte header and then 64-bit slots. The
 * first eight bytes are never a frame, so an offset of zero can mean "none".
 * Growth allocates a new buffer, copies and frees the old one; `realloc` is
 * avoided on purpose, because it may grow in place and then a test could not
 * tell a stack that tolerates a move from one that merely was not moved.
 *
 * The buffer has no declared type, so a header is only ever copied in and out
 * with `memcpy`. Slots are read through `uint64_t` pointers into it, which the
 * interface says are dead after a push.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "guest_internal.h"

#include "../b/context_internal.h"

#include <ghoti.io/runtime-core/a/continuation.h>
#include <ghoti.io/runtime-core/b/budget.h>
#include <ghoti.io/runtime-core/b/snapshot.h>

#include <stdint.h>
#include <string.h>

_Static_assert(sizeof(GRCORE_FrameHeader) == GRCORE_FRAME_HEADER,
    "the frame header is 72 bytes");

/* The tag a frame at `offset` carries. It is not a defence against a hostile
 * caller; it makes a reference that was never a frame (an offset into the
 * middle of a slot, a number someone typed) fail with high probability. */
static uint32_t tag_for(uint64_t offset) {
  return (uint32_t)((offset * UINT64_C(0x9E3779B97F4A7C15)) >> 32) ^
      UINT32_C(0xA5C3E1F7);
}

static bool owner_of(const GRCORE_Stack * stack) {
  /* The check every guarded stack call makes first, so it is the inline load
   * and compare rather than a call of grcore_context_is_owner (the same
   * predicate). A stack always has its context. */
  return stack != NULL && grcore_context_owned_inline(stack->context);
}

bool grcore_stack_owned(const GRCORE_Stack * stack) {
  return owner_of(stack);
}

GRCORE_Result grcore_guest_array_reserve_from(GRCORE_Context * context,
    const GRCORE_Allocator * a, void * array, size_t * capacity, size_t count,
    size_t element_size, void ** out_array) {
  if (count < *capacity) {
    *out_array = array;
    return GRCORE_OK;
  }
  size_t grown_capacity = *capacity == 0 ? 8 : *capacity * 2;
  if (grown_capacity > SIZE_MAX / element_size) {
    return GRCORE_ERR_OOM;
  }
  uint64_t refusals = grcore_context_memory_refusals(context);
  void * grown = a->malloc_fn(a->ctx, grown_capacity * element_size);
  if (grown == NULL) {
    return grcore_guest_alloc_failure(context, refusals);
  }
  if (count > 0) {
    memcpy(grown, array, count * element_size);
  }
  a->free_fn(a->ctx, array);
  *out_array = grown;
  *capacity = grown_capacity;
  return GRCORE_OK;
}

GRCORE_Result grcore_guest_array_reserve(GRCORE_Context * context, void * array,
    size_t * capacity, size_t count, size_t element_size, void ** out_array) {
  return grcore_guest_array_reserve_from(context,
      grcore_context_allocator(context), array, capacity, count, element_size,
      out_array);
}

bool grcore_stack_read_frame(const GRCORE_Stack * stack, GRCORE_FrameRef frame,
    GRCORE_FrameHeader * out) {
  if (stack == NULL || stack->buffer == NULL) {
    return false;
  }
  size_t offset = frame.offset;
  if (offset < GRCORE_STACK_BASE || offset % 8 != 0 ||
      offset > stack->used || stack->used - offset < GRCORE_FRAME_HEADER) {
    return false;
  }
  GRCORE_FrameHeader h;
  memcpy(&h, stack->buffer + offset, sizeof h);
  if (h.tag != tag_for(offset) || h.slot_count > GRCORE_FRAME_MAX_SLOTS ||
      h.size != GRCORE_FRAME_HEADER + 8u * h.slot_count ||
      stack->used - offset < h.size || h.engine == 0 ||
      h.engine > stack->engine_count) {
    return false;
  }
  *out = h;
  return true;
}

/* Makes the buffer at least `need` bytes, and moves it when `force_move`.
 * A new buffer is allocated before the old one is freed, so a move always
 * changes the address. Nothing changes on failure. */
static GRCORE_Result stack_grow(
    GRCORE_Stack * s, size_t need, bool force_move) {
  if (s->buffer != NULL && need <= s->capacity && !force_move) {
    return GRCORE_OK;
  }
  size_t capacity = s->capacity;
  if (capacity == 0) {
    capacity = GRCORE_STACK_INITIAL_BYTES;
  } else if (need > capacity) {
    if (capacity > SIZE_MAX / 2) {
      return GRCORE_ERR_OOM;
    }
    capacity *= 2;
  }
  while (capacity < need) {
    if (capacity > SIZE_MAX / 2) {
      return GRCORE_ERR_OOM;
    }
    capacity *= 2;
  }
  const GRCORE_Allocator * a = grcore_context_allocator(s->context);
  uint64_t refusals = grcore_context_memory_refusals(s->context);
  unsigned char * grown = a->calloc_fn(a->ctx, 1, capacity);
  if (grown == NULL) {
    return grcore_guest_alloc_failure(s->context, refusals);
  }
  if (s->buffer != NULL) {
    memcpy(grown, s->buffer, s->used);
    a->free_fn(a->ctx, s->buffer);
    s->move_count++;
  }
  s->buffer = grown;
  s->capacity = capacity;
  if (s->used < GRCORE_STACK_BASE) {
    s->used = GRCORE_STACK_BASE;
  }
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_push(GRCORE_Stack * stack, GRCORE_EngineId engine,
    size_t slot_count, GRCORE_FrameRef * out_frame) {
  if (!owner_of(stack) || out_frame == NULL || engine == 0 ||
      engine > stack->engine_count || slot_count > GRCORE_FRAME_MAX_SLOTS) {
    return GRCORE_ERR_INVALID;
  }
  size_t size = GRCORE_FRAME_HEADER + 8u * slot_count;
  GRCORE_Result r = grcore_context_enter_depth(stack->context, GRCORE_DEPTH_GUEST);
  if (r != GRCORE_OK) {
    return r;
  }
  if (size > SIZE_MAX - stack->used) {
    grcore_context_leave_depth(stack->context, GRCORE_DEPTH_GUEST);
    return GRCORE_ERR_OOM;
  }
  r = stack_grow(stack, stack->used + size, stack->always_move);
  if (r != GRCORE_OK) {
    grcore_context_leave_depth(stack->context, GRCORE_DEPTH_GUEST);
    return r;
  }
  size_t offset = stack->used;
  GRCORE_FrameHeader h = {(uint64_t)stack->top, 0, 0, (uint32_t)size,
      (uint32_t)engine, (uint32_t)slot_count, 0, tag_for(offset), 0, 0, 0, 0, 0, 0, 0};
  memcpy(stack->buffer + offset, &h, sizeof h);
  memset(stack->buffer + offset + sizeof h, 0, 8u * slot_count);
  stack->used = offset + size;
  stack->top = offset;
  stack->frame_count++;
  out_frame->offset = offset;
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_pop(GRCORE_Stack * stack) {
  GRCORE_FrameHeader h;
  if (!owner_of(stack) || stack->top == 0 ||
      !grcore_stack_read_frame(stack, (GRCORE_FrameRef){stack->top}, &h)) {
    return GRCORE_ERR_INVALID;
  }
  stack->used = stack->top;
  stack->top = (size_t)h.prev;
  stack->frame_count--;
  grcore_context_leave_depth(stack->context, GRCORE_DEPTH_GUEST);
  return GRCORE_OK;
}

GRCORE_FrameRef grcore_stack_top(const GRCORE_Stack * stack) {
  GRCORE_FrameRef none = {0};
  if (stack == NULL) {
    return none;
  }
  GRCORE_FrameRef top = {stack->top};
  return top;
}

GRCORE_FrameRef grcore_stack_caller(
    const GRCORE_Stack * stack, GRCORE_FrameRef frame) {
  GRCORE_FrameRef none = {0};
  GRCORE_FrameHeader h;
  if (!grcore_stack_read_frame(stack, frame, &h)) {
    return none;
  }
  GRCORE_FrameRef caller = {(size_t)h.prev};
  return caller;
}

bool grcore_stack_frame_valid(
    const GRCORE_Stack * stack, GRCORE_FrameRef frame) {
  GRCORE_FrameHeader h;
  return grcore_stack_read_frame(stack, frame, &h);
}

size_t grcore_stack_frame_count(const GRCORE_Stack * stack) {
  return stack == NULL ? 0 : stack->frame_count;
}

size_t grcore_stack_bytes_used(const GRCORE_Stack * stack) {
  return stack == NULL || stack->buffer == NULL
      ? 0
      : stack->used - GRCORE_STACK_BASE;
}

size_t grcore_stack_bytes_capacity(const GRCORE_Stack * stack) {
  return stack == NULL ? 0 : stack->capacity;
}

uint64_t grcore_stack_move_count(const GRCORE_Stack * stack) {
  return stack == NULL ? 0 : stack->move_count;
}

GRCORE_Result grcore_stack_reserve(GRCORE_Stack * stack, size_t bytes) {
  if (!owner_of(stack)) {
    return GRCORE_ERR_INVALID;
  }
  size_t base = stack->buffer == NULL ? GRCORE_STACK_BASE : stack->used;
  if (bytes > SIZE_MAX - base) {
    return GRCORE_ERR_OOM;
  }
  return stack_grow(stack, base + bytes, false);
}

GRCORE_Result grcore_stack_set_always_move(GRCORE_Stack * stack, bool enabled) {
  if (!owner_of(stack)) {
    return GRCORE_ERR_INVALID;
  }
  stack->always_move = enabled;
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_slot_count(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, size_t * out_count) {
  GRCORE_FrameHeader h;
  if (out_count == NULL || !grcore_stack_read_frame(stack, frame, &h)) {
    return GRCORE_ERR_INVALID;
  }
  *out_count = h.slot_count;
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_slot_get(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, size_t index, uint64_t * out_value) {
  GRCORE_FrameHeader h;
  if (!owner_of(stack) || out_value == NULL ||
      !grcore_stack_read_frame(stack, frame, &h) || index >= h.slot_count) {
    return GRCORE_ERR_INVALID;
  }
  memcpy(out_value, stack->buffer + frame.offset + GRCORE_FRAME_HEADER + 8u * index,
      sizeof *out_value);
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_slot_set(GRCORE_Stack * stack,
    GRCORE_FrameRef frame, size_t index, uint64_t value) {
  GRCORE_FrameHeader h;
  /* A continuation record's slots are written only through its own calls. */
  if (!owner_of(stack) || !grcore_stack_read_frame(stack, frame, &h) ||
      index >= h.slot_count || h.kind != GRCORE_FRAME_GUEST) {
    return GRCORE_ERR_INVALID;
  }
  memcpy(stack->buffer + frame.offset + GRCORE_FRAME_HEADER + 8u * index, &value,
      sizeof value);
  return GRCORE_OK;
}

uint64_t * grcore_stack_slots(GRCORE_Stack * stack, GRCORE_FrameRef frame) {
  GRCORE_FrameHeader h;
  if (!owner_of(stack) || !grcore_stack_read_frame(stack, frame, &h) ||
      h.slot_count == 0 || h.kind != GRCORE_FRAME_GUEST) {
    return NULL;
  }
  /* The buffer is a calloc'd block and every offset is a multiple of eight
   * from its start, so the address is aligned for a uint64_t. */
  return (uint64_t *)(void *)(stack->buffer + frame.offset + GRCORE_FRAME_HEADER);
}

GRCORE_Result grcore_stack_engine(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, GRCORE_EngineId * out_engine) {
  GRCORE_FrameHeader h;
  if (out_engine == NULL || !grcore_stack_read_frame(stack, frame, &h)) {
    return GRCORE_ERR_INVALID;
  }
  *out_engine = h.engine;
  return GRCORE_OK;
}

/* Callback state lives in the header from `step` through `continuation`. */
#define CALLBACK_STATE_AT offsetof(GRCORE_FrameHeader, step)
#define CALLBACK_STATE_BYTES                                                  \
  (offsetof(GRCORE_FrameHeader, continuation) + sizeof(uint32_t) -           \
      CALLBACK_STATE_AT)

/* Records (function, offset) in the frame at `at`, whose header `h` holds.
 * A frame that moves to another position has left any callback it was in, so
 * the step cannot be read against an operation it does not belong to; a poll
 * at the same position keeps it (RC-2, and RC-5's retried step). */
static void move_to(GRCORE_Stack * stack, size_t at,
    const GRCORE_FrameHeader * h, uint64_t function, uint64_t offset) {
  memcpy(stack->buffer + at + offsetof(GRCORE_FrameHeader, function),
      &function, sizeof function);
  memcpy(stack->buffer + at + offsetof(GRCORE_FrameHeader, offset), &offset,
      sizeof offset);
  if (h->in_callback != 0 && (h->function != function || h->offset != offset)) {
    memset(stack->buffer + at + CALLBACK_STATE_AT, 0, CALLBACK_STATE_BYTES);
  }
}

GRCORE_Result grcore_stack_set_poll_position(
    GRCORE_Stack * stack, GRCORE_FrameRef frame, GRCORE_PollIdentity identity) {
  GRCORE_FrameHeader h;
  /* A record's position is the operation it continues, fixed at its push. */
  if (!owner_of(stack) || !grcore_stack_read_frame(stack, frame, &h) ||
      (identity.engine != 0 && identity.engine != h.engine) ||
      h.kind != GRCORE_FRAME_GUEST) {
    return GRCORE_ERR_INVALID;
  }
  move_to(stack, frame.offset, &h, identity.function, identity.offset);
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_set_identity(
    GRCORE_Stack * stack, GRCORE_FrameRef frame, GRCORE_PollIdentity identity) {
  GRCORE_Result r = grcore_stack_set_poll_position(stack, frame, identity);
  if (r != GRCORE_OK) {
    return r;
  }
  uint32_t guest_function = (uint32_t)identity.function;
  memcpy(stack->buffer + frame.offset +
      offsetof(GRCORE_FrameHeader, guest_function), &guest_function,
      sizeof guest_function);
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_set_guest_function(GRCORE_Stack * stack,
    GRCORE_FrameRef frame, uint32_t guest_function) {
  GRCORE_FrameHeader h;
  if (!owner_of(stack) || !grcore_stack_read_frame(stack, frame, &h)) {
    return GRCORE_ERR_INVALID;
  }
  memcpy(stack->buffer + frame.offset +
      offsetof(GRCORE_FrameHeader, guest_function), &guest_function,
      sizeof guest_function);
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_guest_function(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, uint32_t * out_guest_function) {
  GRCORE_FrameHeader h;
  if (out_guest_function == NULL || !grcore_stack_read_frame(stack, frame, &h)) {
    return GRCORE_ERR_INVALID;
  }
  *out_guest_function = h.guest_function;
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_identity(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, GRCORE_PollIdentity * out_identity) {
  GRCORE_FrameHeader h;
  if (out_identity == NULL || !grcore_stack_read_frame(stack, frame, &h)) {
    return GRCORE_ERR_INVALID;
  }
  out_identity->function = h.function;
  out_identity->offset = h.offset;
  out_identity->engine = h.engine;
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_callback_position(const GRCORE_Stack * stack,
    GRCORE_FrameRef frame, GRCORE_CallbackPosition * out_position) {
  GRCORE_FrameHeader h;
  if (out_position == NULL || !grcore_stack_read_frame(stack, frame, &h)) {
    return GRCORE_ERR_INVALID;
  }
  out_position->step = h.step;
  out_position->poll_index = h.callback_poll;
  out_position->in_callback = h.in_callback;
  out_position->continuation = h.continuation;
  return GRCORE_OK;
}

void grcore_stack_enter_callback(GRCORE_Stack * stack, GRCORE_FrameRef frame,
    uint32_t step, uint32_t continuation) {
  GRCORE_FrameHeader h;
  memcpy(&h, stack->buffer + frame.offset, sizeof h);
  h.step = step;
  h.callback_poll = 0;
  h.callback_polls = 0;
  h.in_callback = 1;
  h.continuation = continuation;
  memcpy(stack->buffer + frame.offset + CALLBACK_STATE_AT,
      (const unsigned char *)&h + CALLBACK_STATE_AT, CALLBACK_STATE_BYTES);
}

GRCORE_Result grcore_stack_callback_begin(
    GRCORE_Stack * stack, GRCORE_FrameRef frame, uint32_t step) {
  GRCORE_FrameHeader h;
  /* A record's position is fixed at its push; its continuation is core's. */
  if (!owner_of(stack) || !grcore_stack_read_frame(stack, frame, &h) ||
      h.kind != GRCORE_FRAME_GUEST) {
    return GRCORE_ERR_INVALID;
  }
  grcore_stack_enter_callback(stack, frame, step, 0);
  return GRCORE_OK;
}

GRCORE_Result grcore_stack_callback_end(GRCORE_Stack * stack, GRCORE_FrameRef frame) {
  GRCORE_FrameHeader h;
  if (!owner_of(stack) || !grcore_stack_read_frame(stack, frame, &h) ||
      h.kind != GRCORE_FRAME_GUEST) {
    return GRCORE_ERR_INVALID;
  }
  grcore_stack_leave_callback(stack, frame);
  return GRCORE_OK;
}

void grcore_stack_leave_callback(GRCORE_Stack * stack, GRCORE_FrameRef frame) {
  memset(stack->buffer + frame.offset + CALLBACK_STATE_AT, 0, CALLBACK_STATE_BYTES);
}

void grcore_stack_note_runtime_poll(GRCORE_Context * context) {
  GRCORE_Stack * stack = grcore_context_stack(context);
  if (stack == NULL || stack->top == 0) {
    return;
  }
  GRCORE_FrameHeader h;
  memcpy(&h, stack->buffer + stack->top, sizeof h);
  /* A record on top (a callee with no guest frame is running) keeps the
   * position fixed at its push, as a guest poll leaves it. */
  if (h.in_callback == 0 || h.kind != GRCORE_FRAME_GUEST) {
    return;
  }
  /* The poll being made is the `callback_polls`-th; the count saturates
   * rather than wrap, so a long native never names an earlier poll. */
  h.callback_poll = h.callback_polls;
  if (h.callback_polls != UINT32_MAX) {
    h.callback_polls++;
  }
  memcpy(stack->buffer + stack->top + offsetof(GRCORE_FrameHeader, callback_poll),
      &h.callback_poll, sizeof h.callback_poll);
  memcpy(stack->buffer + stack->top + offsetof(GRCORE_FrameHeader, callback_polls),
      &h.callback_polls, sizeof h.callback_polls);
}

GRCORE_Verdict grcore_stack_poll(
    GRCORE_Context * context, uint64_t function, uint64_t offset) {
  GRCORE_Stack * stack = grcore_context_stack(context);
  if (stack == NULL || stack->top == 0 || !grcore_context_is_owner(context)) {
    return grcore_poll(context, (GRCORE_Location){NULL, 0});
  }
  /* The identity is recorded on every poll, so the frame always says where
   * the engine last polled. */
  GRCORE_FrameRef top = {stack->top};
  /* `top` is a live frame (the stack maintains it), so the words go straight
   * in without the validation the public setter does. The header is read for
   * the callback state, which a move to another position clears. */
  {
    GRCORE_FrameHeader now;
    memcpy(&now, stack->buffer + stack->top, sizeof now);
    /* A record on top (a callee with no guest frame of its own is running)
     * keeps the position of the operation it continues. */
    if (now.kind == GRCORE_FRAME_GUEST) {
      move_to(stack, stack->top, &now, function, offset);
    }
  }
  /* The fast path is grcore_poll's own: one load, nothing else, so the
   * descriptor's `locate` is not called unless a request is pending. */
  if (__builtin_expect(
          __atomic_load_n(&context->request_word, __ATOMIC_RELAXED) == 0, 1)) {
    return GRCORE_VERDICT_CONTINUE;
  }
  GRCORE_Location location = {NULL, 0};
  GRCORE_FrameHeader h;
  if (grcore_stack_read_frame(stack, top, &h)) {
    const GRCORE_EngineDescriptor * d = stack->engines[h.engine - 1];
    if (GRCORE_ENGINE_DESCRIPTOR_HAS(d, locate_scoped) &&
        d->locate_scoped != NULL) {
      location = d->locate_scoped(context, h.engine, function, offset);
    } else if (d->locate != NULL) {
      location = d->locate(context, function, offset);
    }
  }
  return grcore_poll(context, location);
}

GRCORE_Result grcore_context_poll_identity(
    const GRCORE_Context * context, GRCORE_PollIdentity * out_identity) {
  if (context == NULL || out_identity == NULL ||
      !grcore_context_guest_state_readable(context)) {
    return GRCORE_ERR_INVALID;
  }
  const GRCORE_Stack * stack = grcore_context_stack(context);
  if (stack == NULL || stack->top == 0) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_FrameRef top = {stack->top};
  return grcore_stack_identity(stack, top, out_identity);
}

GRCORE_Result grcore_context_poll_callback(
    const GRCORE_Context * context, GRCORE_CallbackPosition * out_position) {
  if (context == NULL || out_position == NULL ||
      !grcore_context_guest_state_readable(context)) {
    return GRCORE_ERR_INVALID;
  }
  const GRCORE_Stack * stack = grcore_context_stack(context);
  if (stack == NULL || stack->top == 0) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_FrameRef top = {stack->top};
  return grcore_stack_callback_position(stack, top, out_position);
}

/* ---- Snapshots (AD-12, AD-19, AD-20) -------------------------------------
 *
 * The stack's blob is its frames, byte for byte, with the engine table by
 * name. Frames are position independent (links are offsets, and the header's
 * tag is a function of the frame's own offset), so the bytes land at the same
 * offsets in the destination and every link stays true. The one thing that is
 * not data is a VALUE slot: it holds a reference into somebody's heap, so it
 * is written as zero, and the keys that own the references (the heap's
 * `settle`) write them back once every key has its frames. RAW slots are
 * written as they are, and the frame header's poll identity with them.
 */

#define GRCORE_GUEST_BLOB_MAGIC UINT64_C(0x3430304B54534752) /* "RGSTK004": 72-byte frame headers with a kind and a continuation */

/* The header on the wire (RC-17): its fields in declaration order,
 * little-endian, 3 of 64 bits and 12 of 32, which is GRCORE_FRAME_HEADER
 * bytes; never the struct's own bytes, whose order is the host's. */
_Static_assert(sizeof(GRCORE_FrameHeader) == GRCORE_FRAME_HEADER,
    "the wire header is the struct's fields with no padding");

static GRCORE_Result write_header(GRCORE_SnapshotWriter * w, const GRCORE_FrameHeader * h) {
  const uint64_t wide[3] = {h->prev, h->function, h->offset};
  const uint32_t narrow[12] = {h->size, h->engine, h->slot_count, h->guest_function,
      h->tag, h->step, h->callback_poll, h->callback_polls, h->in_callback,
      h->continuation, h->kind, h->reserved};
  GRCORE_Result r = GRCORE_OK;
  for (size_t i = 0; r == GRCORE_OK && i < 3; i++) {
    r = grcore_snapshot_writer_u64(w, wide[i]);
  }
  for (size_t i = 0; r == GRCORE_OK && i < 12; i++) {
    r = grcore_snapshot_writer_u32(w, narrow[i]);
  }
  return r;
}

static uint64_t le64(const unsigned char * p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) {
    v = v << 8 | p[i];
  }
  return v;
}

static uint32_t le32(const unsigned char * p) {
  uint32_t v = 0;
  for (int i = 3; i >= 0; i--) {
    v = v << 8 | p[i];
  }
  return v;
}

static void read_header(const unsigned char * p, GRCORE_FrameHeader * h) {
  h->prev = le64(p);
  h->function = le64(p + 8);
  h->offset = le64(p + 16);
  uint32_t * narrow[12] = {&h->size, &h->engine, &h->slot_count, &h->guest_function,
      &h->tag, &h->step, &h->callback_poll, &h->callback_polls, &h->in_callback,
      &h->continuation, &h->kind, &h->reserved};
  for (size_t i = 0; i < 12; i++) {
    *narrow[i] = le32(p + 24 + 4 * i);
  }
}

GRCORE_Result grcore_guest_snapshot(
    GRCORE_Context * context, void * value, GRCORE_SnapshotWriter * writer) {
  (void)context;
  const GRCORE_Stack * stack = value;
  /* AD-20: an activation record is a C segment or a host frame somewhere above
   * the guest frames, and a budget scope is a boundary somebody is inside. A
   * call request lives only until its engine's take, never across a poll. */
  if (stack->activation_count != 0 || stack->scope_count != 0 ||
      stack->request.pending) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result r = grcore_snapshot_writer_u64(writer, GRCORE_GUEST_BLOB_MAGIC);
  if (r == GRCORE_OK) {
    r = grcore_snapshot_writer_u64(writer, stack->engine_count);
  }
  for (size_t i = 0; r == GRCORE_OK && i < stack->engine_count; i++) {
    r = grcore_snapshot_writer_string(writer, stack->engines[i]->name);
  }
  if (r == GRCORE_OK) {
    r = grcore_snapshot_writer_u64(writer, stack->frame_count);
  }
  if (r == GRCORE_OK) {
    r = grcore_snapshot_writer_u64(writer, stack->top);
  }
  if (r == GRCORE_OK) {
    r = grcore_snapshot_writer_u64(writer, stack->used);
  }
  size_t offset = GRCORE_STACK_BASE;
  while (r == GRCORE_OK && offset < stack->used) {
    GRCORE_AbstractFrame frame;
    GRCORE_FrameHeader h;
    if (!grcore_stack_hook_frame(stack, (GRCORE_FrameRef){offset}, 0, &frame, &h)) {
      return GRCORE_ERR_INTERNAL; /* the stack's own invariant */
    }
    r = write_header(writer, &h);
    for (size_t i = 0; r == GRCORE_OK && i < h.slot_count; i++) {
      uint64_t word;
      memcpy(&word, stack->buffer + offset + GRCORE_FRAME_HEADER + 8u * i,
          sizeof word);
      if (grcore_frame_slot_is_value(&h, &frame, i)) {
        word = 0;
      }
      r = grcore_snapshot_writer_u64(writer, word);
    }
    offset += h.size;
  }
  if (r == GRCORE_OK && offset != stack->used) {
    return GRCORE_ERR_INTERNAL;
  }
  return r;
}

typedef struct GuestBlob {
  uint64_t frame_count;
  uint64_t top;
  uint64_t used;
  const unsigned char * bytes; ///< `used - GRCORE_STACK_BASE` bytes of frames.
} GuestBlob;

/* Reads the blob and checks it against the destination's engine table and
 * against itself: every frame well formed, linked to the one before it, tagged
 * for its own offset, and the counts true. A blob that fails the second kind
 * of check is corrupt; one that fails the first is a mismatch. */
static GRCORE_Result guest_parse(const GRCORE_Stack * stack,
    GRCORE_SnapshotReader * reader, GuestBlob * out) {
  uint64_t magic, engines;
  GRCORE_Result r = grcore_snapshot_reader_u64(reader, &magic);
  if (r == GRCORE_OK) {
    r = grcore_snapshot_reader_u64(reader, &engines);
  }
  if (r != GRCORE_OK) {
    return r;
  }
  if (magic != GRCORE_GUEST_BLOB_MAGIC) {
    return GRCORE_ERR_CORRUPT;
  }
  /* The engine table is named in the frame headers by position, so the
   * destination must have the same engines in the same order. */
  bool same = engines == stack->engine_count;
  for (uint64_t i = 0; i < engines; i++) {
    const char * name;
    r = grcore_snapshot_reader_string(reader, &name, NULL);
    if (r != GRCORE_OK) {
      return r;
    }
    if (same && strcmp(name, stack->engines[i]->name) != 0) {
      same = false;
    }
  }
  if (!same) {
    return GRCORE_ERR_INVALID;
  }
  GuestBlob b;
  r = grcore_snapshot_reader_u64(reader, &b.frame_count);
  if (r == GRCORE_OK) {
    r = grcore_snapshot_reader_u64(reader, &b.top);
  }
  if (r == GRCORE_OK) {
    r = grcore_snapshot_reader_u64(reader, &b.used);
  }
  if (r != GRCORE_OK) {
    return r;
  }
  if (b.used < GRCORE_STACK_BASE || b.used > SIZE_MAX / 2) {
    return GRCORE_ERR_CORRUPT;
  }
  const void * view;
  r = grcore_snapshot_reader_view(
      reader, (size_t)(b.used - GRCORE_STACK_BASE), &view);
  if (r != GRCORE_OK) {
    return r;
  }
  b.bytes = view;
  uint64_t offset = GRCORE_STACK_BASE;
  uint64_t previous = 0;
  uint64_t count = 0;
  while (offset < b.used) {
    GRCORE_FrameHeader h;
    if (b.used - offset < GRCORE_FRAME_HEADER) {
      return GRCORE_ERR_CORRUPT;
    }
    read_header(b.bytes + (offset - GRCORE_STACK_BASE), &h);
    if (h.tag != tag_for(offset) || h.prev != previous ||
        h.slot_count > GRCORE_FRAME_MAX_SLOTS ||
        h.size != GRCORE_FRAME_HEADER + 8u * h.slot_count ||
        b.used - offset < h.size || h.engine == 0 || h.engine > engines ||
        h.in_callback > 1 || h.kind > GRCORE_FRAME_BOUNDARY ||
        h.reserved != 0 ||
        (h.in_callback == 0 && (h.step != 0 || h.callback_poll != 0 ||
            h.callback_polls != 0 || h.continuation != 0)) ||
        (h.in_callback != 0 && h.callback_polls != UINT32_MAX &&
            h.callback_poll > h.callback_polls)) {
      return GRCORE_ERR_CORRUPT;
    }
    if (h.kind == GRCORE_FRAME_BOUNDARY) {
      /* A record is read by its fixed layout, so the layout is checked. */
      uint64_t fixed[GRCORE_CONTINUATION_FIXED_SLOTS];
      if (h.slot_count < GRCORE_CONTINUATION_FIXED_SLOTS) {
        return GRCORE_ERR_CORRUPT;
      }
      for (size_t k = 0; k < GRCORE_CONTINUATION_FIXED_SLOTS; k++) {
        fixed[k] = le64(b.bytes + (offset - GRCORE_STACK_BASE) +
            GRCORE_FRAME_HEADER + 8u * k);
      }
      /* The header's position is the one the slots name: a callback's
       * record is inside the record's step, with no poll yet, in the
       * continuation it waits to run; a step-finish record (RC-43) is
       * outside any callback, delivered at its push, with index 0. */
      bool finish = fixed[1] == GRCORE_CONTINUATION_STEP_FINISH;
      if (fixed[0] != GRCORE_CONTINUATION_VERSION ||
          fixed[4] > GRCORE_CALLEE_RAISED ||
          fixed[5] != h.slot_count - GRCORE_CONTINUATION_FIXED_SLOTS ||
          fixed[3] > UINT32_MAX || h.callback_poll != 0 ||
          h.callback_polls != 0) {
        return GRCORE_ERR_CORRUPT;
      }
      if (finish ? (h.in_callback != 0 || fixed[2] != 0 ||
                       fixed[4] == GRCORE_CALLEE_RUNNING)
                 : (h.in_callback != 1 || h.step != fixed[3] ||
                       fixed[2] >= UINT32_MAX ||
                       h.continuation != fixed[2] + 1u)) {
        return GRCORE_ERR_CORRUPT;
      }
    }
    previous = offset;
    offset += h.size;
    count++;
  }
  if (count != b.frame_count || b.top != previous) {
    return GRCORE_ERR_CORRUPT;
  }
  *out = b;
  return GRCORE_OK;
}

GRCORE_Result grcore_guest_restore(GRCORE_Context * context, void * value,
    GRCORE_SnapshotReader * reader, void * env, GRCORE_RestoreMode mode) {
  (void)env;
  GRCORE_Stack * stack = value;
  GuestBlob b;
  GRCORE_Result r = guest_parse(stack, reader, &b);
  if (r != GRCORE_OK) {
    return r;
  }
  /* A fresh stack: no frame, no activation record, no scope. Anything else is
   * a context somebody has already started on. */
  if (stack->frame_count != 0 || stack->activation_count != 0 ||
      stack->scope_count != 0 || stack->top != 0 || stack->request.pending) {
    return GRCORE_ERR_INVALID;
  }
  if (mode == GRCORE_RESTORE_CHECK) {
    return GRCORE_OK;
  }
  /* The depth budget is the destination's: a snapshot deeper than it allows is
   * a limit, and nothing has changed when it is reported. */
  uint64_t entered = 0;
  while (entered < b.frame_count) {
    r = grcore_context_enter_depth(context, GRCORE_DEPTH_GUEST);
    if (r != GRCORE_OK) {
      break;
    }
    entered++;
  }
  if (r == GRCORE_OK) {
    r = stack_grow(stack, (size_t)b.used, false);
  }
  if (r != GRCORE_OK) {
    while (entered > 0) {
      grcore_context_leave_depth(context, GRCORE_DEPTH_GUEST);
      entered--;
    }
    return r;
  }
  /* Each field from its little-endian form into this host's: the header
   * through the struct, each slot as one native word. */
  for (size_t offset = GRCORE_STACK_BASE; offset < (size_t)b.used;) {
    const unsigned char * from = b.bytes + (offset - GRCORE_STACK_BASE);
    GRCORE_FrameHeader h;
    read_header(from, &h);
    memcpy(stack->buffer + offset, &h, sizeof h);
    for (size_t i = 0; i < h.slot_count; i++) {
      uint64_t word = le64(from + GRCORE_FRAME_HEADER + 8u * i);
      memcpy(stack->buffer + offset + GRCORE_FRAME_HEADER + 8u * i, &word, sizeof word);
    }
    offset += h.size;
  }
  stack->used = (size_t)b.used;
  stack->top = (size_t)b.top;
  stack->frame_count = (size_t)b.frame_count;
  return GRCORE_OK;
}

GRCORE_Result grcore_guest_settle(GRCORE_Context * context, void * value,
    void * env, GRCORE_SettleMode mode) {
  (void)env;
  if (mode == GRCORE_SETTLE_ABANDON) {
    GRCORE_Stack * stack = value;
    /* The destination was fresh, so every frame now on it is the snapshot's. */
    for (size_t i = 0; i < stack->frame_count; i++) {
      grcore_context_leave_depth(context, GRCORE_DEPTH_GUEST);
    }
    stack->used = GRCORE_STACK_BASE;
    stack->top = 0;
    stack->frame_count = 0;
  }
  return GRCORE_OK;
}
