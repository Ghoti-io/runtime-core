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
 * @file typereg.h
 * @stability stable
 *
 * Sealed, process-level type registries (RC-8, AD-29, AD-22, AD-20).
 *
 * **A registry is a set of host types** (b/hosttype.h), each a descriptor an
 * engine built: the engine-neutral header followed by the engine's operation
 * table. The host fills a registry, seals it, and attaches it to the contexts
 * that use its types. A sealed registry never changes, so it is shared across
 * contexts and threads with no lock. It belongs to no context and is charged
 * to no context's meter: it lives as long as anything holds it, with atomic
 * references.
 *
 * **Identity.** A type is (registry id, registry generation, name,
 * version): ::GRCORE_TypeIdentity. A registry id is unique in the process and
 * never reused. Two registries that both define `point` version 1 define two
 * different types. A registry is *replaced* by its next generation
 * (::grcore_type_registry_next_generation): the same id, the next
 * generation, filled and sealed afresh. Anything keyed by a type's identity,
 * an inline cache or a snapshot reference, then misses rather than finding a
 * type of the old generation. Compare identities with
 * ::grcore_type_identity_equal, never descriptor addresses.
 *
 * **The descriptor is referenced, not copied.** It must stay alive and
 * unchanged while the registry lives. The registry copies the name, and
 * records the table hash (::grcore_host_type_hash) and the registrant
 * `module`, an opaque pointer naming who registered the type.
 *
 * **Contexts.** A context attaches a sealed registry before using its types,
 * on its owner thread. Attaching is refused when a name and version in it
 * already exist in another attached registry with a different table hash
 * (the same name and version must mean the same declared type within a
 * context). A registry holding a type that is not
 * ::GRCORE_HOST_TYPE_THREAD_SAFE is bound to the first context that attaches
 * it until that context is destroyed. An engine *pins* a type's registry
 * when the first instance of a type of it is created in, restored into or
 * materialised into the context's heap. A pinned registry cannot be detached.
 * A destroyed context releases its pins and attachments last, after every
 * slot destructor (and so every finalizer of its heap) has run, so a
 * finalizer may still read its type.
 */

#ifndef GHOTI_IO_GRCORE_B_TYPEREG_H
#define GHOTI_IO_GRCORE_B_TYPEREG_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/hosttype.h>
#include <ghoti.io/runtime-core/core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A registry of host types. */
typedef struct GRCORE_TypeRegistry GRCORE_TypeRegistry;

/** @brief A type in a registry: its descriptor, as the registry holds it. */
typedef struct GRCORE_RegisteredType GRCORE_RegisteredType;

/** @brief What a type is: equal only when every member is. */
typedef struct GRCORE_TypeIdentity {
  uint64_t registry;   ///< The registry's id, unique in the process.
  uint64_t generation; ///< The registry's generation.
  const char * name;   ///< The name, owned by the registry.
  uint32_t version;    ///< The version.
} GRCORE_TypeIdentity;

/**
 * @brief Creates an empty, unsealed registry, generation 1, with one
 *   reference.
 *
 * @param allocator Its allocator, or NULL for the default; it must outlive
 *   the registry.
 * @param out_registry Receives it. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or when the process has
 *   issued every id; ::GRCORE_ERR_OOM.
 */
GRCORE_API GRCORE_Result grcore_type_registry_create(
    const GRCORE_Allocator * allocator, GRCORE_TypeRegistry ** out_registry);

/**
 * @brief Creates the registry that replaces `registry`: the same id and
 *   allocator, the next generation, empty and unsealed, with one reference.
 *   `registry` is unchanged and stays valid for whoever holds it.
 *
 * @param registry The registry it replaces, sealed or not.
 * @param out_registry Receives the replacement. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or a generation at its
 *   maximum; ::GRCORE_ERR_OOM.
 */
GRCORE_API GRCORE_Result grcore_type_registry_next_generation(
    const GRCORE_TypeRegistry * registry, GRCORE_TypeRegistry ** out_registry);

/** @brief Adds a reference. Any thread. ::GRCORE_ERR_INVALID for NULL. */
GRCORE_API GRCORE_Result grcore_type_registry_retain(GRCORE_TypeRegistry * registry);

/** @brief Drops a reference; the last frees it. Any thread. NULL is a no-op. */
GRCORE_API void grcore_type_registry_release(GRCORE_TypeRegistry * registry);

/**
 * @brief Adds a type.
 *
 * @param registry An unsealed registry, used by one thread while it is
 *   filled.
 * @param descriptor The descriptor: a header ::grcore_host_type_check
 *   accepts, followed by the engine's table. Referenced, not copied: alive
 *   and unchanged while the registry lives.
 * @param op_ids The engine's identifiers of the operations the type
 *   implements, as ::grcore_host_type_hash takes them.
 * @param op_count Entries of `op_ids`.
 * @param module Who registers it, opaque; NULL for the host itself.
 * @param out_type Receives the type; may be NULL. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL, a sealed registry, a
 *   header or operation list ::grcore_host_type_hash refuses, or a name and
 *   version already in the registry; ::GRCORE_ERR_OOM.
 */
GRCORE_API GRCORE_Result grcore_type_registry_add(GRCORE_TypeRegistry * registry,
    const GRCORE_HostType * descriptor, const uint32_t * op_ids, size_t op_count,
    const void * module, const GRCORE_RegisteredType ** out_type);

/**
 * @brief Seals the registry: no type is added after this. Sealing twice
 *   succeeds.
 *
 * @param registry The registry.
 * @return ::GRCORE_OK or ::GRCORE_ERR_INVALID for NULL.
 */
GRCORE_API GRCORE_Result grcore_type_registry_seal(GRCORE_TypeRegistry * registry);

/** @brief Whether the registry is sealed; false for NULL. */
GRCORE_API bool grcore_type_registry_sealed(const GRCORE_TypeRegistry * registry);

/** @brief The registry's id; 0 for NULL. */
GRCORE_API uint64_t grcore_type_registry_id(const GRCORE_TypeRegistry * registry);

/** @brief The registry's generation; 0 for NULL. */
GRCORE_API uint64_t grcore_type_registry_generation(const GRCORE_TypeRegistry * registry);

/** @brief How many types the registry holds; 0 for NULL. */
GRCORE_API size_t grcore_type_registry_count(const GRCORE_TypeRegistry * registry);

/**
 * @brief Finds a type by name and version.
 *
 * @return The type, or NULL for none and for NULL arguments.
 */
GRCORE_API const GRCORE_RegisteredType * grcore_type_registry_find(
    const GRCORE_TypeRegistry * registry, const char * name, uint32_t version);

/**
 * @brief A type's identity.
 *
 * @param type The type.
 * @param out_identity Receives it; the name lives as long as the registry.
 * @return ::GRCORE_OK or ::GRCORE_ERR_INVALID for NULL.
 */
GRCORE_API GRCORE_Result grcore_registered_type_identity(
    const GRCORE_RegisteredType * type, GRCORE_TypeIdentity * out_identity);

/**
 * @brief Whether two identities name the same type: every member equal, the
 *   names by their bytes. False if either is NULL.
 */
GRCORE_API bool grcore_type_identity_equal(
    const GRCORE_TypeIdentity * a, const GRCORE_TypeIdentity * b);

/** @brief The type's descriptor; NULL for NULL. */
GRCORE_API const GRCORE_HostType * grcore_registered_type_descriptor(
    const GRCORE_RegisteredType * type);

/** @brief The type's table hash (::grcore_host_type_hash); 0 for NULL. */
GRCORE_API uint64_t grcore_registered_type_hash(const GRCORE_RegisteredType * type);

/** @brief Who registered the type; NULL for NULL. */
GRCORE_API const void * grcore_registered_type_module(const GRCORE_RegisteredType * type);

/** @brief The registry the type is in; NULL for NULL. */
GRCORE_API GRCORE_TypeRegistry * grcore_registered_type_registry(
    const GRCORE_RegisteredType * type);

/**
 * @brief Attaches a sealed registry to the context, taking a reference.
 *   Attaching one already attached succeeds and changes nothing.
 *
 * @param context The context, on its owner thread.
 * @param registry A sealed registry.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL, a non-owner thread, an
 *   unsealed registry, a name and version that another attached registry
 *   defines with a different table hash, or a registry bound to another
 *   context (it holds a type that is not thread-safe); ::GRCORE_ERR_LIMIT or
 *   ::GRCORE_ERR_OOM when the context's list cannot grow.
 */
GRCORE_API GRCORE_Result grcore_context_registry_attach(
    GRCORE_Context * context, GRCORE_TypeRegistry * registry);

/**
 * @brief Detaches a registry no instance pins, giving back its reference.
 *
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a non-owner thread,
 *   a registry not attached, or one pinned.
 */
GRCORE_API GRCORE_Result grcore_context_registry_detach(
    GRCORE_Context * context, GRCORE_TypeRegistry * registry);

/**
 * @brief Pins the registry of `type` for the context's life: the engine's
 *   call when an instance of a type of it first enters the context's heap.
 *   Pinning twice is one pin.
 *
 * @param context The context, on its owner thread.
 * @param type A type of an attached registry.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a non-owner thread,
 *   or a registry not attached.
 */
GRCORE_API GRCORE_Result grcore_context_registry_pin(
    GRCORE_Context * context, const GRCORE_RegisteredType * type);

/** @brief Whether the context pins the registry; false for NULL. */
GRCORE_API bool grcore_context_registry_pinned(
    const GRCORE_Context * context, const GRCORE_TypeRegistry * registry);

/** @brief How many registries the context has attached; 0 for NULL. */
GRCORE_API size_t grcore_context_registry_count(const GRCORE_Context * context);

/**
 * @brief Finds a type by name and version in the context's attached
 *   registries, in the order they were attached: how a restore resolves a
 *   snapshot's type.
 *
 * @return The type, or NULL for none and for NULL arguments.
 */
GRCORE_API const GRCORE_RegisteredType * grcore_context_registry_find(
    const GRCORE_Context * context, const char * name, uint32_t version);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_TYPEREG_H */
