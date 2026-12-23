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
 * @file shared.h
 * @stability stable
 *
 * The one path to the bytes of a shared region (AD-7, RC-11).
 *
 * A region's bytes may be read and written by several threads at once, so no
 * engine, host function or library touches them with a plain C access, which
 * would be a data race and undefined. Every access goes through this module:
 *
 * - **Plain accesses** of a guest language (a typed-array element read or
 *   write, a Wasm `i32.load` on shared memory) are relaxed and element-wise:
 *   another thread sees an aligned element's old value or its new one, never a
 *   mix of the two, and nothing else is ordered. That is ECMA-262 clause 29's
 *   "Unordered" access and the WebAssembly threads proposal's non-atomic one.
 * - **Bulk copies and fills** (`TypedArray.prototype.set`, `copyWithin`,
 *   `fill`, `memory.copy`, `memory.fill`) are the same relaxed accesses one
 *   element at a time, so a copy never tears an element either.
 * - **Atomics** (`Atomics.add` and the rest, Wasm's atomic instructions) are
 *   sequentially consistent and also never tear.
 *
 * The operations are cutil's fixed-width atomics, which need the 1, 2 and
 * 4-byte ones to be lock-free on the target. Where the 8-byte ones are not
 * (32-bit PowerPC), cutil serves them under a lock: they are atomic against
 * each other and not against a narrower access to the same bytes. An address
 * must be aligned to its element's width; the caller has
 * already checked it against the region's length (::grcore_region_length,
 * read with acquire ordering) and against the alignment its language
 * requires. Neither is checked here: this is the interpreter's hot path, and
 * a JIT emits the same instructions with the same orderings.
 */

#ifndef GHOTI_IO_GRCORE_B_SHARED_H
#define GHOTI_IO_GRCORE_B_SHARED_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Reads an element of shared memory, relaxed and whole.
 *
 * Exists for widths 8, 16, 32 and 64: `grcore_shared_load_u8` and the rest.
 *
 * @param address The element, aligned to its width.
 * @return Its value.
 */
GRCORE_API uint8_t grcore_shared_load_u8(const uint8_t * address);
GRCORE_API uint16_t grcore_shared_load_u16(const uint16_t * address);
GRCORE_API uint32_t grcore_shared_load_u32(const uint32_t * address);
GRCORE_API uint64_t grcore_shared_load_u64(const uint64_t * address);

/**
 * @brief Writes an element of shared memory, relaxed and whole.
 *
 * Exists for widths 8, 16, 32 and 64.
 *
 * @param address The element, aligned to its width.
 * @param value The value.
 */
GRCORE_API void grcore_shared_store_u8(uint8_t * address, uint8_t value);
GRCORE_API void grcore_shared_store_u16(uint16_t * address, uint16_t value);
GRCORE_API void grcore_shared_store_u32(uint32_t * address, uint32_t value);
GRCORE_API void grcore_shared_store_u64(uint64_t * address, uint64_t value);

/**
 * @brief Copies `count` elements of `element` bytes, each read and written
 *   whole and relaxed.
 *
 * The ranges may overlap, with `memmove`'s result: when `destination` is
 * above `source` the elements are copied from the last down, otherwise from
 * the first up. Either side may be unshared memory; one that is shared must
 * go through here.
 *
 * @param destination The first destination element, aligned to `element`.
 * @param source The first source element, aligned to `element`.
 * @param count The number of elements; zero copies nothing.
 * @param element The element width in bytes: 1, 2, 4 or 8.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for another width, a NULL or
 *   misaligned address with a non-zero count, or a byte length that
 *   overflows. Nothing is copied when it is refused.
 */
GRCORE_API GRCORE_Result grcore_shared_copy(void * destination,
    const void * source, size_t count, size_t element);

/**
 * @brief Writes one value into `count` elements of `element` bytes, each
 *   whole and relaxed.
 *
 * @param destination The first element, aligned to `element`.
 * @param value The value; its low `element` bytes are written.
 * @param count The number of elements; zero writes nothing.
 * @param element The element width in bytes: 1, 2, 4 or 8.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for another width, or a NULL or
 *   misaligned address with a non-zero count. Nothing is written when it is
 *   refused.
 */
GRCORE_API GRCORE_Result grcore_shared_fill(void * destination, uint64_t value,
    size_t count, size_t element);


/*
 * Atomics: sequentially consistent operations on one element (ECMA-262's
 * `Atomics` and the WebAssembly threads proposal's atomic instructions). Every
 * one of them is ordered with every other one, on every thread, in one total
 * order, and each reads and writes its element whole. Each read-modify-write
 * returns the value the element held before it; arithmetic wraps. Waiting on
 * an element is not here: that is the group's wait table.
 */

#define GRCORE_SHARED_DECLARE_ATOMICS(W) \
  GRCORE_API uint##W##_t grcore_shared_atomic_load_u##W(const uint##W##_t * address); \
  GRCORE_API void grcore_shared_atomic_store_u##W(uint##W##_t * address, uint##W##_t value); \
  GRCORE_API uint##W##_t grcore_shared_atomic_exchange_u##W(uint##W##_t * address, uint##W##_t value); \
  GRCORE_API uint##W##_t grcore_shared_atomic_add_u##W(uint##W##_t * address, uint##W##_t operand); \
  GRCORE_API uint##W##_t grcore_shared_atomic_sub_u##W(uint##W##_t * address, uint##W##_t operand); \
  GRCORE_API uint##W##_t grcore_shared_atomic_and_u##W(uint##W##_t * address, uint##W##_t operand); \
  GRCORE_API uint##W##_t grcore_shared_atomic_or_u##W(uint##W##_t * address, uint##W##_t operand); \
  GRCORE_API uint##W##_t grcore_shared_atomic_xor_u##W(uint##W##_t * address, uint##W##_t operand); \
  GRCORE_API uint##W##_t grcore_shared_atomic_compare_exchange_u##W(uint##W##_t * address, \
      uint##W##_t expected, uint##W##_t replacement);

/**
 * @brief The sequentially consistent operations, at widths 8, 16, 32 and 64.
 *
 * `grcore_shared_atomic_load_u32(address)` and the rest. Each address is
 * aligned to its width and inside the region, as the caller has checked.
 * `compare_exchange` writes `replacement` only if the element held
 * `expected`, and returns what the element held either way: the caller
 * compares it with `expected` to learn which happened, which is the value
 * both `Atomics.compareExchange` and Wasm's `cmpxchg` return.
 */
GRCORE_SHARED_DECLARE_ATOMICS(8)
GRCORE_SHARED_DECLARE_ATOMICS(16)
GRCORE_SHARED_DECLARE_ATOMICS(32)
GRCORE_SHARED_DECLARE_ATOMICS(64)

#undef GRCORE_SHARED_DECLARE_ATOMICS

/**
 * @brief Whether an atomic operation of `width` bytes is lock-free.
 *
 * True for 1, 2 and 4 on every target this library builds for (it does not
 * build elsewhere), and for 8 where the target has the instructions. Where it
 * has not (32-bit PowerPC) the 8-byte operations work and shared memory is
 * offered all the same, under cutil's lock, and the answer for 8 is false.
 * False for any other width. This is the answer `Atomics.isLockFree` gives.
 *
 * @param width The width in bytes.
 * @return Whether operations of that width take no lock.
 */
GRCORE_API bool grcore_shared_is_lock_free(size_t width);

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_B_SHARED_H
