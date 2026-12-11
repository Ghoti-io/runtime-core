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

/* Sealed, process-level type registries (RC-8, b/typereg.h). */

#include <ghoti.io/runtime-core/b/typereg.h>

#include "context_internal.h"

#include <string.h>

struct GRCORE_RegisteredType {
  GRCORE_TypeRegistry * registry;
  const GRCORE_HostType * descriptor; ///< The host's; referenced.
  char * name;                        ///< A copy, owned here.
  uint32_t version;
  uint64_t hash;
  const void * module;
};

struct GRCORE_TypeRegistry {
  const GRCORE_Allocator * allocator;
  uint64_t id;
  uint64_t generation;
  GRCORE_ALIGN8 uint64_t refs; ///< Touched only through `__atomic`.
  bool sealed;                 ///< Written once, before any attach; read with acquire.
  bool affine;                 ///< Holds a type that is not thread-safe.
  /** The context an affine registry is bound to; `__atomic` compare-and-swap. */
  GRCORE_Context * bound;
  GRCORE_RegisteredType ** types;
  size_t count;
  size_t cap;
};

/* The process's next registry id: from 1, never reused. */
static GRCORE_ALIGN8 uint64_t next_registry_id = 0;

static bool take_id(uint64_t * out) {
  uint64_t now = __atomic_load_n(&next_registry_id, __ATOMIC_RELAXED);
  do {
    if (now == UINT64_MAX) {
      return false;
    }
  } while (!__atomic_compare_exchange_n(&next_registry_id, &now, now + 1u, 1,
      __ATOMIC_RELAXED, __ATOMIC_RELAXED));
  *out = now + 1u;
  return true;
}

static GRCORE_Result make(const GRCORE_Allocator * a, uint64_t id,
    uint64_t generation, GRCORE_TypeRegistry ** out) {
  GRCORE_TypeRegistry * r = a->malloc_fn(a->ctx, sizeof *r);
  if (r == NULL) {
    return GRCORE_ERR_OOM;
  }
  memset(r, 0, sizeof *r);
  r->allocator = a;
  r->id = id;
  r->generation = generation;
  r->refs = 1;
  *out = r;
  return GRCORE_OK;
}

GRCORE_Result grcore_type_registry_create(
    const GRCORE_Allocator * allocator, GRCORE_TypeRegistry ** out_registry) {
  if (out_registry == NULL) {
    return GRCORE_ERR_INVALID;
  }
  const GRCORE_Allocator * a = allocator != NULL ? allocator : grcore_allocator_default();
  uint64_t id;
  if (!take_id(&id)) {
    return GRCORE_ERR_INVALID;
  }
  /* An id taken for a registry that then fails is simply never used. */
  return make(a, id, 1, out_registry);
}

GRCORE_Result grcore_type_registry_next_generation(
    const GRCORE_TypeRegistry * registry, GRCORE_TypeRegistry ** out_registry) {
  if (registry == NULL || out_registry == NULL ||
      registry->generation == UINT64_MAX) {
    return GRCORE_ERR_INVALID;
  }
  return make(registry->allocator, registry->id, registry->generation + 1u,
      out_registry);
}

GRCORE_Result grcore_type_registry_retain(GRCORE_TypeRegistry * registry) {
  if (registry == NULL) {
    return GRCORE_ERR_INVALID;
  }
  __atomic_add_fetch(&registry->refs, 1u, __ATOMIC_RELAXED);
  return GRCORE_OK;
}

void grcore_type_registry_release(GRCORE_TypeRegistry * registry) {
  if (registry == NULL ||
      __atomic_sub_fetch(&registry->refs, 1u, __ATOMIC_ACQ_REL) != 0) {
    return;
  }
  const GRCORE_Allocator * a = registry->allocator;
  for (size_t i = 0; i < registry->count; i++) {
    a->free_fn(a->ctx, registry->types[i]->name);
    a->free_fn(a->ctx, registry->types[i]);
  }
  a->free_fn(a->ctx, registry->types);
  a->free_fn(a->ctx, registry);
}

static const GRCORE_RegisteredType * find(
    const GRCORE_TypeRegistry * r, const char * name, uint32_t version) {
  for (size_t i = 0; i < r->count; i++) {
    const GRCORE_RegisteredType * t = r->types[i];
    if (t->version == version && strcmp(t->name, name) == 0) {
      return t;
    }
  }
  return NULL;
}

GRCORE_Result grcore_type_registry_add(GRCORE_TypeRegistry * registry,
    const GRCORE_HostType * descriptor, const uint32_t * op_ids, size_t op_count,
    const void * module, const GRCORE_RegisteredType ** out_type) {
  if (registry == NULL || registry->sealed) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_HostType view;
  uint64_t hash;
  if (grcore_host_type_check(descriptor, &view) != GRCORE_OK ||
      grcore_host_type_hash(descriptor, op_ids, op_count, &hash) != GRCORE_OK ||
      find(registry, view.name, view.version) != NULL) {
    return GRCORE_ERR_INVALID;
  }
  const GRCORE_Allocator * a = registry->allocator;
  if (registry->count == registry->cap) {
    size_t cap = registry->cap == 0 ? 8u : registry->cap * 2u;
    GRCORE_RegisteredType ** grown = cap > SIZE_MAX / sizeof *grown
        ? NULL
        : a->malloc_fn(a->ctx, cap * sizeof *grown);
    if (grown == NULL) {
      return GRCORE_ERR_OOM;
    }
    if (registry->count != 0) {
      memcpy(grown, registry->types, registry->count * sizeof *grown);
    }
    a->free_fn(a->ctx, registry->types);
    registry->types = grown;
    registry->cap = cap;
  }
  size_t length = strlen(view.name);
  GRCORE_RegisteredType * t = a->malloc_fn(a->ctx, sizeof *t);
  char * name = t == NULL ? NULL : a->malloc_fn(a->ctx, length + 1u);
  if (name == NULL) {
    a->free_fn(a->ctx, t);
    return GRCORE_ERR_OOM;
  }
  memcpy(name, view.name, length + 1u);
  t->registry = registry;
  t->descriptor = descriptor;
  t->name = name;
  t->version = view.version;
  t->hash = hash;
  t->module = module;
  registry->types[registry->count++] = t;
  if ((view.flags & GRCORE_HOST_TYPE_THREAD_SAFE) == 0) {
    registry->affine = true;
  }
  if (out_type != NULL) {
    *out_type = t;
  }
  return GRCORE_OK;
}

GRCORE_Result grcore_type_registry_seal(GRCORE_TypeRegistry * registry) {
  if (registry == NULL) {
    return GRCORE_ERR_INVALID;
  }
  /* Everything added is published by the release store; an attach reads
   * the flag with acquire. */
  __atomic_store_n(&registry->sealed, true, __ATOMIC_RELEASE);
  return GRCORE_OK;
}

bool grcore_type_registry_sealed(const GRCORE_TypeRegistry * registry) {
  return registry != NULL && __atomic_load_n(&registry->sealed, __ATOMIC_ACQUIRE);
}

uint64_t grcore_type_registry_id(const GRCORE_TypeRegistry * registry) {
  return registry == NULL ? 0 : registry->id;
}

uint64_t grcore_type_registry_generation(const GRCORE_TypeRegistry * registry) {
  return registry == NULL ? 0 : registry->generation;
}

size_t grcore_type_registry_count(const GRCORE_TypeRegistry * registry) {
  return registry == NULL ? 0 : registry->count;
}

const GRCORE_RegisteredType * grcore_type_registry_find(
    const GRCORE_TypeRegistry * registry, const char * name, uint32_t version) {
  if (registry == NULL || name == NULL) {
    return NULL;
  }
  return find(registry, name, version);
}

GRCORE_Result grcore_registered_type_identity(
    const GRCORE_RegisteredType * type, GRCORE_TypeIdentity * out_identity) {
  if (type == NULL || out_identity == NULL) {
    return GRCORE_ERR_INVALID;
  }
  out_identity->registry = type->registry->id;
  out_identity->generation = type->registry->generation;
  out_identity->name = type->name;
  out_identity->version = type->version;
  return GRCORE_OK;
}

bool grcore_type_identity_equal(
    const GRCORE_TypeIdentity * a, const GRCORE_TypeIdentity * b) {
  return a != NULL && b != NULL && a->registry == b->registry &&
      a->generation == b->generation && a->version == b->version &&
      a->name != NULL && b->name != NULL && strcmp(a->name, b->name) == 0;
}

const GRCORE_HostType * grcore_registered_type_descriptor(
    const GRCORE_RegisteredType * type) {
  return type == NULL ? NULL : type->descriptor;
}

uint64_t grcore_registered_type_hash(const GRCORE_RegisteredType * type) {
  return type == NULL ? 0 : type->hash;
}

const void * grcore_registered_type_module(const GRCORE_RegisteredType * type) {
  return type == NULL ? NULL : type->module;
}

GRCORE_TypeRegistry * grcore_registered_type_registry(
    const GRCORE_RegisteredType * type) {
  return type == NULL ? NULL : type->registry;
}

/* ---- Contexts ------------------------------------------------------------ */

static bool context_ok(const GRCORE_Context * context) {
  return context != NULL && grcore_context_owned_by_caller(context);
}

static GRCORE_ContextRegistry * attached(
    const GRCORE_Context * context, const GRCORE_TypeRegistry * registry) {
  for (size_t i = 0; i < context->ntypereg; i++) {
    if (context->typereg[i].registry == registry) {
      return &context->typereg[i];
    }
  }
  return NULL;
}

/* Whether a name and version of `r` means something else in a registry the
 * context has attached: the same name and version with another table hash. */
static bool conflicts(const GRCORE_Context * context, const GRCORE_TypeRegistry * r) {
  for (size_t i = 0; i < r->count; i++) {
    const GRCORE_RegisteredType * t = r->types[i];
    for (size_t j = 0; j < context->ntypereg; j++) {
      const GRCORE_RegisteredType * other =
          find(context->typereg[j].registry, t->name, t->version);
      if (other != NULL && other->hash != t->hash) {
        return true;
      }
    }
  }
  return false;
}

/* Binds an affine registry to the context, or finds it bound to it. */
static bool bind_to_context(GRCORE_TypeRegistry * r, GRCORE_Context * context) {
  if (!r->affine) {
    return true;
  }
  GRCORE_Context * expected = NULL;
  return __atomic_compare_exchange_n(&r->bound, &expected, context, 0,
             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
      expected == context;
}

static void unbind_from_context(GRCORE_TypeRegistry * r, GRCORE_Context * context) {
  GRCORE_Context * expected = context;
  (void)__atomic_compare_exchange_n(&r->bound, &expected, NULL, 0,
      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

GRCORE_Result grcore_context_registry_attach(
    GRCORE_Context * context, GRCORE_TypeRegistry * registry) {
  if (!context_ok(context) || context->tearing_down ||
      !grcore_type_registry_sealed(registry)) {
    return GRCORE_ERR_INVALID;
  }
  if (attached(context, registry) != NULL) {
    return GRCORE_OK;
  }
  if (conflicts(context, registry)) {
    return GRCORE_ERR_INVALID;
  }
  if (context->ntypereg == context->typereg_cap) {
    size_t cap = context->typereg_cap == 0 ? 4u : context->typereg_cap * 2u;
    const GRCORE_Allocator * a = &context->counting.allocator;
    uint64_t before = grcore_counting_refusals(&context->counting);
    GRCORE_ContextRegistry * grown = cap > SIZE_MAX / sizeof *grown
        ? NULL
        : a->malloc_fn(a->ctx, cap * sizeof *grown);
    if (grown == NULL) {
      return grcore_counting_refusals(&context->counting) > before
          ? GRCORE_ERR_LIMIT
          : GRCORE_ERR_OOM;
    }
    if (context->ntypereg != 0) {
      memcpy(grown, context->typereg, context->ntypereg * sizeof *grown);
    }
    a->free_fn(a->ctx, context->typereg);
    context->typereg = grown;
    context->typereg_cap = cap;
  }
  /* Bound last, once nothing else can refuse, so a refused attach never
   * leaves the registry bound. */
  if (!bind_to_context(registry, context)) {
    return GRCORE_ERR_INVALID;
  }
  (void)grcore_type_registry_retain(registry);
  context->typereg[context->ntypereg].registry = registry;
  context->typereg[context->ntypereg].pinned = false;
  context->ntypereg++;
  return GRCORE_OK;
}

GRCORE_Result grcore_context_registry_detach(
    GRCORE_Context * context, GRCORE_TypeRegistry * registry) {
  if (!context_ok(context) || context->tearing_down || registry == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_ContextRegistry * entry = attached(context, registry);
  if (entry == NULL || entry->pinned) {
    return GRCORE_ERR_INVALID;
  }
  /* Attach order is kept: find searches in it. */
  size_t at = (size_t)(entry - context->typereg);
  memmove(entry, entry + 1, (context->ntypereg - at - 1u) * sizeof *entry);
  context->ntypereg--;
  unbind_from_context(registry, context);
  grcore_type_registry_release(registry);
  return GRCORE_OK;
}

GRCORE_Result grcore_context_registry_pin(
    GRCORE_Context * context, const GRCORE_RegisteredType * type) {
  if (!context_ok(context) || type == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_ContextRegistry * entry = attached(context, type->registry);
  if (entry == NULL) {
    return GRCORE_ERR_INVALID;
  }
  entry->pinned = true;
  return GRCORE_OK;
}

bool grcore_context_registry_pinned(
    const GRCORE_Context * context, const GRCORE_TypeRegistry * registry) {
  if (context == NULL || registry == NULL) {
    return false;
  }
  const GRCORE_ContextRegistry * entry = attached(context, registry);
  return entry != NULL && entry->pinned;
}

size_t grcore_context_registry_count(const GRCORE_Context * context) {
  return context == NULL ? 0 : context->ntypereg;
}

const GRCORE_RegisteredType * grcore_context_registry_find(
    const GRCORE_Context * context, const char * name, uint32_t version) {
  if (context == NULL || name == NULL) {
    return NULL;
  }
  for (size_t i = 0; i < context->ntypereg; i++) {
    const GRCORE_RegisteredType * t = find(context->typereg[i].registry, name, version);
    if (t != NULL) {
      return t;
    }
  }
  return NULL;
}

void grcore_context_registries_free(GRCORE_Context * context) {
  for (size_t i = context->ntypereg; i-- > 0;) {
    unbind_from_context(context->typereg[i].registry, context);
    grcore_type_registry_release(context->typereg[i].registry);
  }
  context->ntypereg = 0;
  const GRCORE_Allocator * a = &context->counting.allocator;
  a->free_fn(a->ctx, context->typereg);
  context->typereg = NULL;
  context->typereg_cap = 0;
}
