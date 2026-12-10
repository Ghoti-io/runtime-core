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
 * @file hosttype.h
 * @stability stable
 *
 * The engine-neutral header of a host-defined type (AD-29).
 *
 * A host (an embedder, or a native or Wasm module) defines a type of value
 * that guest code can hold: each instance has a fixed number of value slots,
 * which hold guest references and are traced, and a fixed number of raw
 * bytes, which hold plain data and are never traced. What a type *is* is the
 * same whichever engine runs it, and is said here: its name and version, its
 * slot and byte counts, and its declarations (whether it may be used from
 * several threads, whether it is copied or shared when stored, its `user`
 * pointer, its finalizer and the hooks that write its raw bytes into a
 * snapshot). What its instances *do* (its operators, attributes, calls) is
 * each engine's, in an operation table the engine appends after this header.
 *
 * **Weak slots.** A slot is strong unless the header lists it in
 * `weak_slots`. A weak slot does not keep what it names: once nothing else
 * reaches the referent, a collection empties the slot, and a snapshot carries
 * the referent only if something else does. The weak slots live in the
 * instance itself, never in an object of their own. A weak slot holds the same
 * value word a strong slot does, in the engine's own encoding and judged
 * through the engine's value codec, so the header names no codec. Nothing the
 * host supplies runs when a slot is emptied: the header has no clearing
 * callback, and the host learns of it by reading the slot, which reads as
 * empty. An engine that must react (to unlink a table entry, or queue a job
 * for later) does it in a hook of its own that runs no host or guest code.
 * Every engine places an instance's slots by ::grcore_host_type_slot_place,
 * strong slots first and the weak slots after them as one run, so the run is
 * what the engine declares to its collector as the instance's weak range, and
 * two engines agree on where each slot is.
 *
 * **Layout.** An engine's descriptor is this header followed by the engine's
 * table, and the table begins with a `size_t` stating its own size:
 *
 * ```c
 * typedef struct {
 *   GRCORE_HostType header;
 *   size_t table_size;      // sizeof the rest, as the host compiled it
 *   MyEngineAddFn add;
 *   ...
 * } MyEngineHostType;
 * ```
 *
 * An engine finds its table at ::grcore_host_type_table, which is `size`
 * bytes past the header, never at a member offset it was compiled with: a
 * host compiled against an older header, which is smaller, still places the
 * table right after it.
 *
 * **Size.** `size` is `sizeof(GRCORE_HostType)` as the host compiled it. A
 * size below ::GRCORE_HOST_TYPE_MIN_SIZE, or not a multiple of the header's
 * alignment, is refused. A smaller size that covers the minimum reads every
 * member past it as empty. A larger size is accepted only if every byte past
 * what this version knows is zero: a member added later declares something
 * about the type, and a library that cannot read it must refuse the type
 * rather than run it with a declaration ignored.
 */

#ifndef GHOTI_IO_GRCORE_B_HOSTTYPE_H
#define GHOTI_IO_GRCORE_B_HOSTTYPE_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The longest name of a host type, in bytes. */
#define GRCORE_HOST_TYPE_NAME_MAX 64u

/** @brief The most value slots an instance has. */
#define GRCORE_HOST_TYPE_SLOTS_MAX 65535u

/** @brief The most raw bytes an instance has (1 MiB). */
#define GRCORE_HOST_TYPE_BYTES_MAX 1048576u

/** @brief The most operation identifiers ::grcore_host_type_hash covers. */
#define GRCORE_HOST_TYPE_OPS_MAX 1024u

/**
 * @brief The type's operations and `user` may be used from several threads
 *   at once. Without it the type is bound to one context and used only from
 *   that context's owner thread.
 */
#define GRCORE_HOST_TYPE_THREAD_SAFE 0x1u

/**
 * @brief The type is a value type: an instance is copied wherever the
 *   language copies an array or a map. Without it the type is a reference
 *   type (the default), shared when stored, as a function is.
 */
#define GRCORE_HOST_TYPE_VALUE 0x2u

/** @brief Every flag this version knows; any other bit is refused. */
#define GRCORE_HOST_TYPE_FLAGS_KNOWN                                         \
  (GRCORE_HOST_TYPE_THREAD_SAFE | GRCORE_HOST_TYPE_VALUE)

typedef struct GRCORE_HostType GRCORE_HostType;

/**
 * @brief Runs when an instance dies.
 *
 * Given the type and the instance's raw bytes, detached from it, never the
 * instance: by the time it runs the instance has no type and no slot, so
 * nothing of it is reachable through the bytes. It runs while the collector
 * sweeps, with no engine API available, so it cannot allocate, reach another
 * guest object or run guest code. It may release host memory the bytes name.
 * `type->user` is the type's `user`.
 *
 * @param type The type.
 * @param bytes The raw bytes, `byte_count` long; writable, and gone when this
 *   returns.
 * @param byte_count The type's raw-byte count.
 */
typedef void (*GRCORE_HostFinalizeFn)(
    const GRCORE_HostType * type, void * bytes, size_t byte_count);

/**
 * @brief Writes an instance's raw bytes into a snapshot, in a form that
 *   names no address of this process.
 *
 * @param type The type.
 * @param bytes The raw bytes, `type->byte_count` long.
 * @param out Where to write; may be NULL when `capacity` is 0.
 * @param capacity The bytes `out` can hold.
 * @param out_length Receives the length of the encoding, also when it did
 *   not fit.
 * @return ::GRCORE_OK; ::GRCORE_ERR_LIMIT when the encoding is longer than
 *   `capacity` (the caller grows `out` to `*out_length` and calls again);
 *   any other result refuses the snapshot.
 */
typedef GRCORE_Result (*GRCORE_HostEncodeFn)(const GRCORE_HostType * type,
    const void * bytes, uint8_t * out, size_t capacity, size_t * out_length);

/**
 * @brief Rebuilds an instance's raw bytes from what ::GRCORE_HostEncodeFn
 *   wrote, in the restoring process.
 *
 * @param type The type the restore resolved by name and version.
 * @param in The encoding.
 * @param length Its length.
 * @param bytes The new instance's raw bytes, `type->byte_count` long,
 *   zeroed.
 * @return ::GRCORE_OK; ::GRCORE_ERR_CORRUPT for an encoding it cannot read;
 *   any result other than ::GRCORE_OK refuses the restore.
 */
typedef GRCORE_Result (*GRCORE_HostDecodeFn)(const GRCORE_HostType * type,
    const uint8_t * in, size_t length, void * bytes);

/**
 * @brief The engine-neutral header of a host-defined type. Size-prefixed; see
 *   the file notes. Immutable once an engine has accepted it.
 */
struct GRCORE_HostType {
  size_t size;           ///< `sizeof(GRCORE_HostType)` as the host compiled it.
  const char * name;     ///< 1 to ::GRCORE_HOST_TYPE_NAME_MAX of `[A-Za-z0-9_]`, not starting with a digit.
  uint32_t version;      ///< With the name, what the type is called.
  uint32_t slot_count;   ///< Value slots per instance, at most ::GRCORE_HOST_TYPE_SLOTS_MAX.
  uint32_t byte_count;   ///< Raw bytes per instance, at most ::GRCORE_HOST_TYPE_BYTES_MAX.
  uint32_t flags;        ///< ::GRCORE_HOST_TYPE_THREAD_SAFE, ::GRCORE_HOST_TYPE_VALUE.
  void * user;           ///< Shared by every instance; immutable once accepted, or synchronised by the host.
  GRCORE_HostFinalizeFn finalizer;  ///< NULL for none.
  GRCORE_HostEncodeFn encode;       ///< The raw bytes' snapshot form; with `decode`, or both NULL.
  GRCORE_HostDecodeFn decode;       ///< Reads what `encode` wrote; with `encode`, or both NULL.
  /** The slot indices that are weak, in strictly increasing order, each below
   *  `slot_count`; NULL for none. Read, not copied: it lives as long as the
   *  header. */
  const uint32_t * weak_slots;
  size_t weak_slot_count;           ///< Entries of `weak_slots`.
};

/** @brief The smallest `size` accepted: every member through `user`. */
#define GRCORE_HOST_TYPE_MIN_SIZE                                            \
  (offsetof(GRCORE_HostType, user) + sizeof(((GRCORE_HostType *)0)->user))

/**
 * @brief An initialiser that sets `size` and every count to zero:
 *   `GRCORE_HostType t = GRCORE_HOST_TYPE_INIT("point", 1);` then set the
 *   members the type uses.
 */
#define GRCORE_HOST_TYPE_INIT(name, version)                                 \
  { sizeof(GRCORE_HostType), name, version, 0u, 0u, 0u, NULL, NULL, NULL,    \
    NULL, NULL, 0u }

/**
 * @brief Checks a header and reads it as this version sees it.
 *
 * @param type The header.
 * @param out_view Receives the header with `size` set to
 *   `sizeof(GRCORE_HostType)` and every member `type->size` does not cover
 *   empty; may be NULL to check only. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL, a size outside the
 *   rules in the file notes, a name that is not 1 to
 *   ::GRCORE_HOST_TYPE_NAME_MAX identifier characters or starts with a
 *   digit, a slot or byte count past its maximum, a flag this version does
 *   not know, one of `encode` and `decode` without the other, or a
 *   `weak_slots` list that is NULL with a count, not strictly increasing, or
 *   names an index at or past `slot_count`.
 */
GRCORE_API GRCORE_Result grcore_host_type_check(
    const GRCORE_HostType * type, GRCORE_HostType * out_view);

/**
 * @brief The engine's table: `type->size` bytes past the header.
 *
 * @param type A header ::grcore_host_type_check accepted.
 * @return The address of the table; NULL for NULL.
 */
GRCORE_API const void * grcore_host_type_table(const GRCORE_HostType * type);

/**
 * @brief The type's table hash: what two descriptors of one name and version
 *   must agree on (AD-29).
 *
 * It covers the declared metadata only: the name, the version, the slot and
 * byte counts, the set of operation identifiers the engine says the type
 * implements, `thread_safe`, the copy semantics and which slots are weak (a
 * type with none hashes as it did before weak slots existed). It never covers an
 * address: not `user`, the finalizer, the hooks or a function of the table.
 * It is the same on every target, so a snapshot taken on one may be checked
 * on another, and the order of `op_ids` does not change it.
 *
 * @param type The header.
 * @param op_ids The engine's identifiers of the operations the type
 *   implements, each once, in any order; may be NULL when `op_count` is 0.
 * @param op_count Entries of `op_ids`, at most ::GRCORE_HOST_TYPE_OPS_MAX.
 * @param out_hash Receives the hash. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a header
 *   ::grcore_host_type_check refuses, a NULL `out_hash`, NULL `op_ids` with
 *   a count, more than ::GRCORE_HOST_TYPE_OPS_MAX identifiers, or one listed
 *   twice.
 */
GRCORE_API GRCORE_Result grcore_host_type_hash(const GRCORE_HostType * type,
    const uint32_t * op_ids, size_t op_count, uint64_t * out_hash);

/**
 * @brief Where an instance keeps a slot: the strong slots first, in index
 *   order, then the weak slots, in index order.
 *
 * With `S = slot_count - weak_slot_count` strong slots, a strong slot's place
 * is below `S` and a weak slot's is `S` or more, so the weak slots are the one
 * run of places `S` to `slot_count - 1`. A type with no weak slots places
 * every slot at its index. It costs a search of `weak_slots`; an engine
 * computes the places once, when it accepts the type.
 *
 * @param type The header.
 * @param index A slot index, below `slot_count`.
 * @param out_place Receives the place. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a header
 *   ::grcore_host_type_check refuses, an index at or past `slot_count`, or a
 *   NULL `out_place`.
 */
GRCORE_API GRCORE_Result grcore_host_type_slot_place(
    const GRCORE_HostType * type, uint32_t index, uint32_t * out_place);

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_B_HOSTTYPE_H
