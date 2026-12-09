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
 * A's root source over the guest stack and the activation records (AD-17,
 * AD-18). It is registered with B by the first engine registration, and a
 * collector reaches it only through B's root types.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "guest_internal.h"

#include <stdio.h>
#include <stdlib.h>

/* A chain of compiled frames that cannot be walked has no safe answer here:
 * root enumeration returns no result, and a frame left out is a root missed,
 * which a collector turns into a live object freed (AD-17, AD-28). So it stops
 * the process, saying why. */
static void abort_broken_chain(const char * reason) {
  fprintf(stderr,
      "runtime-core: the chain of compiled frames is broken (%s); a skipped "
      "frame would be a missed root, so root enumeration stops\n",
      reason != NULL ? reason : "unknown");
  abort();
}

/* Steps the walk, aborting on a broken chain. True with a frame. */
static bool next_compiled(GRCORE_CompiledWalk * walk, GRCORE_CompiledFrame * out) {
  GRCORE_CompiledWalkStatus st = grcore_compiled_walk_next(walk, out);
  if (st == GRCORE_CWALK_BROKEN) {
    abort_broken_chain(grcore_compiled_walk_reason(walk));
  }
  return st == GRCORE_CWALK_FRAME;
}

/* The words of a compiled frame the site's stack map names, as addresses the
 * visitor may write through. Nothing else in the frame is reported: a raw word
 * that looks like a reference is not one (AD-27).
 *
 * A derived pointer (AD-12) is an interior pointer the site keeps beside its
 * base. It is not reported: a collector that moves the base would leave it
 * pointing into the old object. So its delta from the base is taken before the
 * base is visited, parked in the derived pointer's own slot (nothing else
 * reads that slot while the walk runs, and no memory is needed for a site with
 * many of them), and the slot is rebuilt as the base's value afterwards plus
 * that delta. The delta comes from the two words as they are, not from the
 * metadata's `delta`, so what the code actually holds is what is preserved.
 * When the visitor does not move anything, the slot is written with the value
 * it already had. */
static void visit_compiled(
    const GRCORE_CompiledFrame * cf, const GRCORE_RootVisitor * visitor) {
  if (visitor->slot == NULL) {
    return;
  }
  const GRCORE_CodeSite * site = cf->site;
  for (size_t i = 0; i < site->derived_count; i++) {
    const GRCORE_DerivedPointer * d = &site->derived[i];
    uint64_t * derived =
        (uint64_t *)(void *)(cf->frame_base + (uintptr_t)(int64_t)d->slot);
    const uint64_t * base =
        (const uint64_t *)(void *)(cf->frame_base + (uintptr_t)(int64_t)d->base_slot);
    *derived -= *base; /* wraps; the sum below wraps back */
  }
  for (size_t i = 0; i < site->live_count; i++) {
    const GRCORE_CodeLocation * loc = &site->live[i];
    /* The validator allows a RAW entry in a stack map; a raw word is never a
     * root (AD-27), so only references are reported. */
    if (loc->kind != GRCORE_LOC_FRAME_SLOT || loc->slot_kind != GRCORE_SLOT_VALUE) {
      continue;
    }
    uint64_t * slot =
        (uint64_t *)(void *)(cf->frame_base + (uintptr_t)(int64_t)loc->value);
    visitor->slot(visitor->user, slot);
  }
  for (size_t i = 0; i < site->derived_count; i++) {
    const GRCORE_DerivedPointer * d = &site->derived[i];
    uint64_t * derived =
        (uint64_t *)(void *)(cf->frame_base + (uintptr_t)(int64_t)d->slot);
    const uint64_t * base =
        (const uint64_t *)(void *)(cf->frame_base + (uintptr_t)(int64_t)d->base_slot);
    *derived += *base;
  }
}

static bool any_compiled_state(const GRCORE_Stack * stack) {
  for (size_t i = 0; i < stack->activation_count; i++) {
    if (stack->activations[i].frame_base != 0) {
      return true;
    }
  }
  return false;
}

/* Reports `whole` as ranges that leave out every compiled frame: a compiled
 * frame is read by its stack map, and a conservative scan of it would report
 * the raw words that look like references. A frame's extent is from its base
 * less the code's frame size up through its two saved words. The walk yields
 * frames from the lowest address up, so one pass over them cuts the range. */
static void visit_range(GRCORE_Context * context, const GRCORE_Stack * stack,
    const GRCORE_ConservativeRange * whole, const GRCORE_RootVisitor * visitor) {
  if (!any_compiled_state(stack)) {
    visitor->range(visitor->user, whole);
    return;
  }
  GRCORE_ConservativeRange piece = *whole;
  uint64_t cur = whole->lo;
  GRCORE_CompiledWalk walk;
  GRCORE_CompiledFrame cf;
  grcore_compiled_walk_begin(context, &walk);
  while (next_compiled(&walk, &cf)) {
    uint64_t lo = cf.frame_base >= cf.meta->frame_bytes
        ? cf.frame_base - cf.meta->frame_bytes
        : 0;
    uint64_t hi = cf.frame_base + 2u * sizeof(uintptr_t);
    if (hi <= cur || lo >= whole->hi) {
      continue;
    }
    if (lo > cur) {
      piece.lo = cur;
      piece.hi = lo;
      visitor->range(visitor->user, &piece);
    }
    cur = hi;
  }
  if (cur < whole->hi) {
    piece.lo = cur;
    piece.hi = whole->hi;
    visitor->range(visitor->user, &piece);
  }
}

/* Puts the codec of `d`'s value words in force, for the slots about to be
 * reported. Registration accepted the codec, so this cannot be refused. */
static void use_codec(GRCORE_Context * context, const GRCORE_EngineDescriptor * d) {
  (void)grcore_context_set_root_codec(context, grcore_engine_codec(d));
}

/* A compiled frame, in its own engine's encoding. */
static void visit_engine_compiled(GRCORE_Context * context,
    const GRCORE_Stack * stack, const GRCORE_CompiledFrame * cf,
    const GRCORE_RootVisitor * visitor) {
  use_codec(context, stack->engines[cf->engine - 1]);
  visit_compiled(cf, visitor);
}

/* Every VALUE slot of every frame, innermost frame first, as an address the
 * visitor may write through; the engine's `roots` hook after each frame's
 * slots; then one conservative range per activation that recorded a C
 * segment, with the decoder of the engine the activation names. Engine zero
 * has no decoder of its own, so its words are read as the addresses they are.
 *
 * Compiled frames (AD-28) are reported precisely, by their stack maps, in
 * place among the guest frames. Every guest call pushes the callee's guest
 * frame, so a compiled frame normally has one (`grcore_compiled_guest_index`):
 * the two are one frame, read through the stack map, and the guest frame's own
 * slots, which are stale until a rebuild, are not reported (its engine `roots`
 * hook still is, since what it reports is not a slot). A compiled frame with no
 * guest frame to pair with comes before the guest frames that were on the stack
 * when its record was entered. A range leaves out the compiled frames it
 * contains. A broken chain aborts.
 * Nothing here pushes or polls, so the buffer does not move. */
static void guest_enumerate(
    GRCORE_Context * context, void * value, const GRCORE_RootVisitor * visitor) {
  GRCORE_Stack * stack = value;
  const GRCORE_ValueCodec * found = grcore_context_root_codec(context);
  size_t depth = 0;
  size_t remaining = stack->frame_count;
  GRCORE_FrameRef ref = {stack->top};
  GRCORE_CompiledWalk walk;
  GRCORE_CompiledFrame cf;
  grcore_compiled_walk_begin(context, &walk);
  bool have = next_compiled(&walk, &cf);
  while (true) {
    GRCORE_AbstractFrame frame;
    GRCORE_FrameHeader h;
    bool have_guest = ref.offset != 0 &&
        grcore_stack_hook_frame(stack, ref, depth, &frame, &h);
    /* A compiled frame that has a guest frame (every guest call pushes one) is
     * one frame, read through its stack map: the guest frame's own slots are
     * stale until a rebuild, and are not reported (AD-28). */
    bool paired = false;
    while (have) {
      size_t index;
      bool can_pair = grcore_compiled_guest_index(&cf, &index);
      if (have_guest && can_pair && index == remaining - 1 &&
          h.kind == GRCORE_FRAME_GUEST && h.engine == cf.engine &&
          h.guest_function == cf.site->guest_function) {
        visit_engine_compiled(context, stack, &cf, visitor);
        have = next_compiled(&walk, &cf);
        paired = true;
        break;
      }
      if (have_guest && can_pair && remaining - 1 > index) {
        break; /* a guest frame above this compiled frame's own */
      }
      if (!have_guest || cf.base_frames >= remaining) {
        visit_engine_compiled(context, stack, &cf, visitor);
        have = next_compiled(&walk, &cf);
        continue;
      }
      break;
    }
    if (!have_guest) {
      break;
    }
    const GRCORE_EngineDescriptor * d = frame.descriptor;
    use_codec(context, d);
    if (!paired && visitor->slot != NULL) {
      for (size_t i = 0; i < h.slot_count; i++) {
        if (grcore_frame_slot_is_value(&h, &frame, i)) {
          uint64_t * slot = (uint64_t *)(void *)(stack->buffer + ref.offset +
              GRCORE_FRAME_HEADER + 8u * i);
          visitor->slot(visitor->user, slot);
        }
      }
    }
    /* The engine's own roots for the frame (an open upvalue, a side table) are
     * the frame's whether or not its slots are stale. */
    if (h.kind == GRCORE_FRAME_GUEST && grcore_engine_roots(d) != NULL) {
      grcore_engine_roots(d)(context, &frame, visitor);
    }
    ref.offset = (size_t)h.prev;
    depth++;
    if (remaining > 0) {
      remaining--;
    }
  }
  while (have) {
    visit_engine_compiled(context, stack, &cf, visitor);
    have = next_compiled(&walk, &cf);
  }
  grcore_call_request_roots(context, stack, visitor);
  (void)grcore_context_set_root_codec(context, found);
  if (visitor->range == NULL) {
    return;
  }
  for (size_t i = stack->activation_count; i > 0; i--) {
    const GRCORE_ActivationRecord * rec = &stack->activations[i - 1];
    if (rec->hi <= rec->lo) {
      continue;
    }
    GRCORE_ConservativeRange range;
    range.lo = rec->lo;
    range.hi = rec->hi;
    if (rec->engine == 0) {
      range.mask = UINT64_MAX;
      range.shift = 0;
      range.base = 0;
    } else {
      const GRCORE_ConservativeDecoder * dec =
          &stack->engines[rec->engine - 1]->decoder;
      range.mask = dec->mask;
      range.shift = dec->shift;
      range.base = dec->base;
    }
    visit_range(context, stack, &range, visitor);
  }
}

const GRCORE_RootSource grcore_guest_root_source =
    GRCORE_ROOT_SOURCE_INIT("runtime-core.guest", guest_enumerate);
