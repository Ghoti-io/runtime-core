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

#include <ghoti.io/runtime-core/b/hosttype.h>

#include <string.h>

static bool name_ok(const char * name) {
  if (name == NULL || name[0] == '\0' || (name[0] >= '0' && name[0] <= '9')) {
    return false;
  }
  size_t n = 0;
  for (; name[n] != '\0'; n++) {
    if (n == GRCORE_HOST_TYPE_NAME_MAX) {
      return false;
    }
    char c = name[n];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_';
    if (!ok) {
      return false;
    }
  }
  return true;
}

GRCORE_Result grcore_host_type_check(
    const GRCORE_HostType * type, GRCORE_HostType * out_view) {
  if (type == NULL || type->size < GRCORE_HOST_TYPE_MIN_SIZE ||
      type->size % _Alignof(GRCORE_HostType) != 0) {
    return GRCORE_ERR_INVALID;
  }
  /* A larger header than this version knows is read only if what it adds is
   * empty: an unknown member is a declaration this library cannot honor. */
  if (type->size > sizeof(GRCORE_HostType)) {
    const unsigned char * extra =
        (const unsigned char *)type + sizeof(GRCORE_HostType);
    for (size_t i = 0; i < type->size - sizeof(GRCORE_HostType); i++) {
      if (extra[i] != 0) {
        return GRCORE_ERR_INVALID;
      }
    }
  }
  GRCORE_HostType view;
  memset(&view, 0, sizeof view);
  memcpy(&view, type,
      type->size < sizeof(GRCORE_HostType) ? type->size : sizeof(GRCORE_HostType));
  view.size = sizeof(GRCORE_HostType);
  if (!name_ok(view.name) || view.slot_count > GRCORE_HOST_TYPE_SLOTS_MAX ||
      view.byte_count > GRCORE_HOST_TYPE_BYTES_MAX ||
      (view.flags & ~(uint32_t)GRCORE_HOST_TYPE_FLAGS_KNOWN) != 0 ||
      (view.encode == NULL) != (view.decode == NULL)) {
    return GRCORE_ERR_INVALID;
  }
  if (out_view != NULL) {
    *out_view = view;
  }
  return GRCORE_OK;
}

const void * grcore_host_type_table(const GRCORE_HostType * type) {
  if (type == NULL) {
    return NULL;
  }
  return (const unsigned char *)type + type->size;
}

/* FNV-1a over a byte string, then a splitmix64 finish. The input is a fixed
 * encoding of the covered fields (little-endian integers, the name's length
 * before its bytes), so the result does not depend on the target. */
#define FNV_OFFSET 0xcbf29ce484222325ull
#define FNV_PRIME 0x100000001b3ull

static uint64_t fnv_bytes(uint64_t h, const void * p, size_t n) {
  const unsigned char * b = p;
  for (size_t i = 0; i < n; i++) {
    h ^= b[i];
    h *= FNV_PRIME;
  }
  return h;
}

static uint64_t fnv_u32(uint64_t h, uint32_t v) {
  unsigned char b[4] = {(unsigned char)v, (unsigned char)(v >> 8),
      (unsigned char)(v >> 16), (unsigned char)(v >> 24)};
  return fnv_bytes(h, b, sizeof b);
}

static uint64_t fnv_u64(uint64_t h, uint64_t v) {
  h = fnv_u32(h, (uint32_t)v);
  return fnv_u32(h, (uint32_t)(v >> 32));
}

static uint64_t mix64(uint64_t z) {
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}

GRCORE_Result grcore_host_type_hash(const GRCORE_HostType * type,
    const uint32_t * op_ids, size_t op_count, uint64_t * out_hash) {
  GRCORE_HostType view;
  if (out_hash == NULL || grcore_host_type_check(type, &view) != GRCORE_OK ||
      (op_ids == NULL && op_count != 0) || op_count > GRCORE_HOST_TYPE_OPS_MAX) {
    return GRCORE_ERR_INVALID;
  }
  /* The operations are a set: each identifier contributes a mixed term to a
   * sum, which no order changes. A repeated identifier is refused, not
   * folded, so that a table listing one twice is not silently another set. */
  uint64_t ops = 0;
  for (size_t i = 0; i < op_count; i++) {
    for (size_t j = 0; j < i; j++) {
      if (op_ids[j] == op_ids[i]) {
        return GRCORE_ERR_INVALID;
      }
    }
    ops += mix64(0x6f70u ^ ((uint64_t)op_ids[i] << 16));
  }
  static const char domain[] = "ghoti.io host type 1";
  size_t name_length = strlen(view.name);
  uint64_t h = FNV_OFFSET;
  h = fnv_bytes(h, domain, sizeof domain - 1);
  h = fnv_u32(h, (uint32_t)name_length);
  h = fnv_bytes(h, view.name, name_length);
  h = fnv_u32(h, view.version);
  h = fnv_u32(h, view.slot_count);
  h = fnv_u32(h, view.byte_count);
  h = fnv_u32(h, view.flags & (uint32_t)GRCORE_HOST_TYPE_FLAGS_KNOWN);
  h = fnv_u32(h, (uint32_t)op_count);
  h = fnv_u64(h, ops);
  *out_hash = mix64(h);
  return GRCORE_OK;
}
