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
 * @file masking.h
 * @stability stable
 *
 * Index masking for bounds-checked access to guest-indexed storage (AD-24 as
 * amended, RC-20).
 *
 * A bounds check can be mispredicted: the processor runs the access with an
 * out-of-range index before the check resolves, and what it loaded can leak
 * through a cache. Masking replaces the index, after the check passed, by one
 * computed without a branch: the index itself when it is in range, and 0 when
 * it is not, so a mispredicted check reads the storage's first element and
 * nothing past it. It is defense in depth, not a side-channel boundary: a
 * context is not one (AD-24).
 *
 * It is a context policy (::grcore_context_index_masking), on unless the
 * host's options switched it off (::grcore_options_set_index_masking), fixed
 * for the context's life. Every engine's C access helper uses these functions,
 * and the compiled tier emits the same sequence, so every tier of every engine
 * masks or none does.
 *
 * A helper, after its bounds check:
 *
 * ```c
 * if (i >= len) return out_of_range(...);
 * x = base[grcore_index_masked(i, len, masking)];
 * ```
 *
 * The length must be below 2^63, which every guest-indexed storage's is; the
 * index may be any value (an index of 2^63 or more, a negative number
 * converted, masks to 0). A
 * mispredicted check on empty storage reads element 0, so storage whose length
 * can be 0 keeps one readable element at its base, or its helper does not
 * index it when empty.
 */
#ifndef GHOTI_IO_GRCORE_B_MASKING_H
#define GHOTI_IO_GRCORE_B_MASKING_H

#include <ghoti.io/runtime-core/macros.h>
#include <ghoti.io/runtime-core/b/context.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The context's index-masking policy: fixed at its creation from its
 *   options (::grcore_options_set_index_masking).
 *
 * An engine's helper reads it once per call (or the engine caches it per
 * context), and the compiled tier reads it when it compiles (RJ-3).
 *
 * @param context The context. Any thread may read it.
 * @return The policy; true for NULL.
 */
GRCORE_API bool grcore_context_index_masking(const GRCORE_Context * context);

/**
 * @brief All ones when `index < length`, else zero, with no comparison and no
 *   branch.
 *
 * With `length` below 2^63, `length - 1 - index` has its top bit clear
 * exactly when `index <= length - 1` and `index` is below 2^63 (for `length`
 * 0 the subtraction wraps and sets it). The `index |` term sets the top bit
 * for every index of 2^63 or more, for which the subtraction alone can come
 * out small (`UINT64_MAX` against a length of 1 gives 1). The top bit of the
 * complement, negated, is the mask.
 * On AArch64 the mask passes through a CSDB barrier, because the compiler may
 * emit it as a conditional select (Arm's guidance for bounds-check bypass).
 *
 * @param index The index; any value.
 * @param length The storage's length; below 2^63.
 * @return `UINT64_MAX` or 0.
 */
static inline uint64_t grcore_index_mask(uint64_t index, uint64_t length) {
  uint64_t t = ~(index | (length - 1u - index));
  uint64_t mask = (uint64_t)0 - (t >> 63);
#if defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
  /* A compiler may turn the arithmetic into a compare and a conditional
   * select, which Arm's guidance does not promise is never predicted; CSDB
   * (hint #20) makes the select's result settle before it is used. Passing
   * the mask through the barrier ties the two together. */
  __asm__ volatile("hint #20" : "+r"(mask));
#endif
  return mask;
}

/**
 * @brief The index to use after a bounds check passed.
 *
 * @param index The index the check accepted.
 * @param length The storage's length.
 * @param masking The context's policy (::grcore_context_index_masking).
 * @return With `masking`, `index` when it is below `length` and 0 otherwise;
 *   without, `index`. No branch either way.
 */
static inline uint64_t grcore_index_masked(
    uint64_t index, uint64_t length, bool masking) {
  /* Off: ((uint64_t)false - 1) is all ones and keeps every bit. */
  return index & (grcore_index_mask(index, length) | ((uint64_t)masking - 1u));
}

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_MASKING_H */
