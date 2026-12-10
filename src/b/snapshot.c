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
 * Context snapshots (AD-12, AD-19, AD-20): the snapshot object, the walk over
 * a context's keys that makes one, and the restore that applies one.
 *
 * The core knows only keys and bytes. Each key with hooks writes one blob; a
 * restore hands each blob back to the destination's key of the same name.
 * Atomicity is the structure of the restore, not the hooks' care: a CHECK pass
 * that changes nothing, an APPLY pass whose effects an ABANDON settle undoes,
 * a PREPARE pass that proves COMMIT cannot fail, and then COMMIT.
 *
 * A snapshot is its canonical bytes (RC-17, RC-46): a take writes the
 * container, and every restore reads its blobs out of those bytes, so the
 * form a host stores is the form every restore has been through. The layout,
 * all little-endian, with no padding and no host-sized field:
 *
 *     prefix  "GRCSNAP\1" | kind u16 (1) | version u16 (1) |
 *             producer length u8 | producer |
 *             build identity length u8 | build identity
 *     core    flags u8 (bit 0: paused) | pause line u32 | fuel used u64 |
 *             fuel limit u64 | memory limit u64 | guest depth limit u64 |
 *             native depth limit u64
 *     blobs   count u32, then each:
 *             name length u16 | name | identity length u8 | identity |
 *             data length u64 | data
 *
 * and nothing after the last blob.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "context_internal.h"
#include "group_internal.h"

#include <ghoti.io/runtime-core/b/snapshot.h>
#include <ghoti.io/runtime-core/libver.h>
#include <internal/grcore_build_id.h>

#include <limits.h>
#include <stdint.h>
#include <string.h>

#define MAGIC "GRCSNAP\1"
#define MAGIC_SIZE 8
#define KIND_CONTEXT_SNAPSHOT 1
#define FORMAT_VERSION 1
#define PRODUCER "ghoti.io runtime-core " GRCORE_VERSION_STRING
#define FLAG_PAUSED 1u
#define CORE_SECTION (1 + 4 + 8 * 5)
#define NAME_MAX_BYTES UINT16_MAX
#define IDENTITY_MAX_BYTES UINT8_MAX

typedef struct Blob {
  char * name;                   ///< Owned, NUL-terminated.
  const unsigned char * identity; ///< A view into the bytes.
  size_t identity_size;
  const unsigned char * data;    ///< A view into the bytes.
  size_t size;
} Blob;

struct GRCORE_Snapshot {
  GRCORE_Allocator allocator; ///< A copy: the snapshot outlives its caller's.
  size_t refs;                ///< `__atomic` builtins only.
  unsigned char * bytes;      ///< The canonical form, owned.
  size_t byte_count;
  bool paused;
  uint32_t line;              ///< The source's pause line; zero if unknown.
  uint64_t fuel_used;
  uint64_t fuel_limit;
  uint64_t memory_limit;
  uint64_t depth_limit[2];    ///< Guest, native.
  Blob * blobs;
  size_t blob_count;
  size_t total;               ///< Bytes in all the blobs' data.
};

/* One blob while a take writes it. */
typedef struct Draft {
  const char * name;          ///< The key's.
  unsigned char * data;
  size_t size;
  size_t capacity;
  const char * identity;      ///< The key's `snapshot_identity`.
  size_t identity_size;
} Draft;

struct GRCORE_SnapshotWriter {
  const GRCORE_Allocator * allocator;
  Draft * draft;
  size_t * total;             ///< Bytes in every draft so far.
  const char * refusal;       ///< Set by ::grcore_snapshot_writer_refuse.
};

struct GRCORE_SnapshotReader {
  const unsigned char * data;
  size_t size;
  size_t at;
  bool failed;
  const char * reason;        ///< Set by a failed check or a hook.
};

/* ---- little-endian fields ---------------------------------------------- */

static unsigned char * put_u8(unsigned char * p, uint8_t v) {
  p[0] = v;
  return p + 1;
}

static unsigned char * put_u16(unsigned char * p, uint16_t v) {
  p[0] = (unsigned char)v;
  p[1] = (unsigned char)(v >> 8);
  return p + 2;
}

static unsigned char * put_u32(unsigned char * p, uint32_t v) {
  for (int i = 0; i < 4; i++) {
    p[i] = (unsigned char)(v >> (8 * i));
  }
  return p + 4;
}

static unsigned char * put_u64(unsigned char * p, uint64_t v) {
  for (int i = 0; i < 8; i++) {
    p[i] = (unsigned char)(v >> (8 * i));
  }
  return p + 8;
}

static unsigned char * put_bytes(unsigned char * p, const void * data, size_t size) {
  if (size != 0) {
    memcpy(p, data, size);
  }
  return p + size;
}

static uint16_t get_u16(const unsigned char * p) {
  return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}

static uint32_t get_u32(const unsigned char * p) {
  uint32_t v = 0;
  for (int i = 3; i >= 0; i--) {
    v = v << 8 | p[i];
  }
  return v;
}

static uint64_t get_u64(const unsigned char * p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) {
    v = v << 8 | p[i];
  }
  return v;
}

const char * grcore_build_identity(void) {
  return GRCORE_BUILD_ID;
}

/* ---- the snapshot object ------------------------------------------------ */

static void snapshot_free(GRCORE_Snapshot * s) {
  GRCORE_Allocator a = s->allocator;
  for (size_t i = 0; i < s->blob_count; i++) {
    a.free_fn(a.ctx, s->blobs[i].name);
  }
  a.free_fn(a.ctx, s->blobs);
  a.free_fn(a.ctx, s->bytes);
  a.free_fn(a.ctx, s);
}

GRCORE_Snapshot * grcore_snapshot_retain(GRCORE_Snapshot * snapshot) {
  if (snapshot != NULL) {
    __atomic_add_fetch(&snapshot->refs, 1, __ATOMIC_RELAXED);
  }
  return snapshot;
}

void grcore_snapshot_release(GRCORE_Snapshot * snapshot) {
  if (snapshot == NULL) {
    return;
  }
  if (__atomic_sub_fetch(&snapshot->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    snapshot_free(snapshot);
  }
}

size_t grcore_snapshot_refcount(const GRCORE_Snapshot * snapshot) {
  return snapshot == NULL
      ? 0
      : __atomic_load_n(&snapshot->refs, __ATOMIC_ACQUIRE);
}

size_t grcore_snapshot_size(const GRCORE_Snapshot * snapshot) {
  return snapshot == NULL ? 0 : snapshot->total;
}

bool grcore_snapshot_was_paused(const GRCORE_Snapshot * snapshot) {
  return snapshot != NULL && snapshot->paused;
}

uint64_t grcore_snapshot_fuel_used(const GRCORE_Snapshot * snapshot) {
  return snapshot == NULL ? 0 : snapshot->fuel_used;
}

size_t grcore_snapshot_blob_count(const GRCORE_Snapshot * snapshot) {
  return snapshot == NULL ? 0 : snapshot->blob_count;
}

const char * grcore_snapshot_blob_name(
    const GRCORE_Snapshot * snapshot, size_t index) {
  if (snapshot == NULL || index >= snapshot->blob_count) {
    return NULL;
  }
  return snapshot->blobs[index].name;
}

GRCORE_Result grcore_snapshot_blob(const GRCORE_Snapshot * snapshot,
    const char * name, const void ** out_data, size_t * out_size) {
  if (snapshot == NULL || name == NULL || out_data == NULL ||
      out_size == NULL) {
    return GRCORE_ERR_INVALID;
  }
  for (size_t i = 0; i < snapshot->blob_count; i++) {
    if (strcmp(snapshot->blobs[i].name, name) == 0) {
      *out_data = snapshot->blobs[i].data;
      *out_size = snapshot->blobs[i].size;
      return GRCORE_OK;
    }
  }
  return GRCORE_ERR_INVALID;
}

const void * grcore_snapshot_bytes(const GRCORE_Snapshot * snapshot, size_t * out_size) {
  if (snapshot == NULL || out_size == NULL) {
    return NULL;
  }
  *out_size = snapshot->byte_count;
  return snapshot->bytes;
}

/* ---- reading the container ---------------------------------------------- */

/* Checks `bytes` as a container and fills `s`'s fields and blob table, whose
 * views point into `bytes`. `s->allocator` is set; on failure `s` holds nothing
 * that needs freeing besides what snapshot_free frees. */
static GRCORE_Result parse(GRCORE_Snapshot * s, const unsigned char * b,
    size_t size, const char ** reason) {
  GRCORE_Allocator * a = &s->allocator;
  if (size < MAGIC_SIZE || memcmp(b, MAGIC, MAGIC_SIZE) != 0) {
    *reason = "not a context snapshot";
    return GRCORE_ERR_CORRUPT;
  }
  size_t at = MAGIC_SIZE;
  if (size - at < 5) {
    *reason = "a truncated prefix";
    return GRCORE_ERR_CORRUPT;
  }
  uint16_t kind = get_u16(b + at);
  uint16_t version = get_u16(b + at + 2);
  size_t producer = b[at + 4];
  at += 5;
  if (version == 0) {
    *reason = "format version zero";
    return GRCORE_ERR_CORRUPT;
  }
  if (size - at < producer + 1) {
    *reason = "a truncated prefix";
    return GRCORE_ERR_CORRUPT;
  }
  const unsigned char * producer_bytes = b + at;
  at += producer;
  size_t build = b[at++];
  if (size - at < build) {
    *reason = "a truncated prefix";
    return GRCORE_ERR_CORRUPT;
  }
  const unsigned char * build_bytes = b + at;
  at += build;
  /* The prefix is whole: from here what it says decides whether this build
   * can use the rest at all. */
  if (kind != KIND_CONTEXT_SNAPSHOT) {
    *reason = "another kind of container";
    return GRCORE_ERR_UNSUPPORTED;
  }
  if (version != FORMAT_VERSION) {
    *reason = "a later format version";
    return GRCORE_ERR_UNSUPPORTED;
  }
  if (producer != sizeof PRODUCER - 1 ||
      memcmp(producer_bytes, PRODUCER, producer) != 0) {
    *reason = "another producer";
    return GRCORE_ERR_UNSUPPORTED;
  }
  if (build != sizeof GRCORE_BUILD_ID - 1 ||
      memcmp(build_bytes, GRCORE_BUILD_ID, build) != 0) {
    *reason = "another build of runtime-core";
    return GRCORE_ERR_UNSUPPORTED;
  }
  if (size - at < CORE_SECTION + 4) {
    *reason = "a truncated core section";
    return GRCORE_ERR_CORRUPT;
  }
  uint8_t flags = b[at];
  s->paused = (flags & FLAG_PAUSED) != 0;
  s->line = get_u32(b + at + 1);
  s->fuel_used = get_u64(b + at + 5);
  s->fuel_limit = get_u64(b + at + 13);
  s->memory_limit = get_u64(b + at + 21);
  s->depth_limit[GRCORE_DEPTH_GUEST] = get_u64(b + at + 29);
  s->depth_limit[GRCORE_DEPTH_NATIVE] = get_u64(b + at + 37);
  at += CORE_SECTION;
  if ((flags & ~FLAG_PAUSED) != 0 || s->line > INT_MAX ||
      (!s->paused && s->line != 0)) {
    *reason = "a malformed core section";
    return GRCORE_ERR_CORRUPT;
  }
  uint32_t count = get_u32(b + at);
  at += 4;
  if (count > GRCORE_SNAPSHOT_MAX_BLOBS) {
    *reason = "more blobs than a snapshot holds";
    return GRCORE_ERR_LIMIT;
  }
  /* Each blob takes at least 11 bytes, so a count the rest cannot hold is
   * refused before the table is allocated for it. */
  if (count > (size - at) / 11) {
    *reason = "a blob count past the end";
    return GRCORE_ERR_CORRUPT;
  }
  if (count != 0) {
    s->blobs = a->calloc_fn(a->ctx, count, sizeof *s->blobs);
    if (s->blobs == NULL) {
      return GRCORE_ERR_OOM;
    }
  }
  for (uint32_t i = 0; i < count; i++) {
    if (size - at < 2) {
      *reason = "a truncated blob";
      return GRCORE_ERR_CORRUPT;
    }
    size_t name = get_u16(b + at);
    at += 2;
    if (name == 0 || size - at < name + 1) {
      *reason = name == 0 ? "a blob with no name" : "a truncated blob";
      return GRCORE_ERR_CORRUPT;
    }
    const unsigned char * name_bytes = b + at;
    if (memchr(name_bytes, '\0', name) != NULL) {
      *reason = "a NUL in a blob's name";
      return GRCORE_ERR_CORRUPT;
    }
    at += name;
    size_t identity = b[at++];
    if (size - at < identity || size - at - identity < 8) {
      *reason = "a truncated blob";
      return GRCORE_ERR_CORRUPT;
    }
    const unsigned char * identity_bytes = b + at;
    at += identity;
    uint64_t length = get_u64(b + at);
    at += 8;
    if (length > size - at) {
      *reason = "a blob longer than the bytes";
      return GRCORE_ERR_CORRUPT;
    }
    for (uint32_t j = 0; j < i; j++) {
      if (strlen(s->blobs[j].name) == name &&
          memcmp(s->blobs[j].name, name_bytes, name) == 0) {
        *reason = "two blobs of one name";
        return GRCORE_ERR_CORRUPT;
      }
    }
    Blob * blob = &s->blobs[i];
    blob->name = a->malloc_fn(a->ctx, name + 1);
    if (blob->name == NULL) {
      return GRCORE_ERR_OOM;
    }
    memcpy(blob->name, name_bytes, name);
    blob->name[name] = '\0';
    s->blob_count = i + 1u; /* counted once its name is owned */
    blob->identity = identity_bytes;
    blob->identity_size = identity;
    blob->data = b + at;
    blob->size = (size_t)length;
    s->total += (size_t)length;
    at += (size_t)length;
  }
  if (at != size) {
    *reason = "bytes after the last blob";
    return GRCORE_ERR_CORRUPT;
  }
  return GRCORE_OK;
}

/* Makes a snapshot that owns `bytes` (allocated with `a`), or frees them. */
static GRCORE_Result adopt(const GRCORE_Allocator * a, unsigned char * bytes,
    size_t size, GRCORE_Snapshot ** out, const char ** reason) {
  GRCORE_Snapshot * s = a->calloc_fn(a->ctx, 1, sizeof *s);
  if (s == NULL) {
    a->free_fn(a->ctx, bytes);
    return GRCORE_ERR_OOM;
  }
  s->allocator = *a;
  s->refs = 1;
  s->bytes = bytes;
  s->byte_count = size;
  GRCORE_Result r = parse(s, bytes, size, reason);
  if (r != GRCORE_OK) {
    snapshot_free(s);
    return r;
  }
  *out = s;
  return GRCORE_OK;
}

GRCORE_Result grcore_snapshot_from_bytes(const void * bytes, size_t size,
    const GRCORE_Allocator * allocator, GRCORE_Snapshot ** out_snapshot,
    const char ** out_reason) {
  const char * reason = NULL;
  if (out_reason != NULL) {
    *out_reason = NULL;
  }
  if ((bytes == NULL && size != 0) || out_snapshot == NULL) {
    return GRCORE_ERR_INVALID;
  }
  const GRCORE_Allocator * a =
      allocator != NULL ? allocator : grcore_allocator_default();
  unsigned char * copy = a->malloc_fn(a->ctx, size == 0 ? 1 : size);
  if (copy == NULL) {
    return GRCORE_ERR_OOM;
  }
  if (size != 0) {
    memcpy(copy, bytes, size);
  }
  GRCORE_Result r = adopt(a, copy, size, out_snapshot, &reason);
  if (out_reason != NULL) {
    *out_reason = reason;
  }
  return r;
}

/* ---- the writer --------------------------------------------------------- */

GRCORE_Result grcore_snapshot_writer_write(
    GRCORE_SnapshotWriter * writer, const void * data, size_t size) {
  if (writer == NULL || (data == NULL && size != 0)) {
    return GRCORE_ERR_INVALID;
  }
  if (size == 0) {
    return GRCORE_OK;
  }
  Draft * d = writer->draft;
  const GRCORE_Allocator * a = writer->allocator;
  if (size > GRCORE_SNAPSHOT_MAX_BYTES ||
      *writer->total > GRCORE_SNAPSHOT_MAX_BYTES - size) {
    return GRCORE_ERR_LIMIT;
  }
  if (d->size + size > d->capacity) {
    size_t capacity = d->capacity == 0 ? 256 : d->capacity;
    while (capacity < d->size + size) {
      if (capacity > SIZE_MAX / 2) {
        return GRCORE_ERR_OOM;
      }
      capacity *= 2;
    }
    unsigned char * grown = a->realloc_fn(a->ctx, d->data, capacity);
    if (grown == NULL) {
      return GRCORE_ERR_OOM;
    }
    d->data = grown;
    d->capacity = capacity;
  }
  memcpy(d->data + d->size, data, size);
  d->size += size;
  *writer->total += size;
  return GRCORE_OK;
}

GRCORE_Result grcore_snapshot_writer_u64(
    GRCORE_SnapshotWriter * writer, uint64_t value) {
  unsigned char b[8];
  put_u64(b, value);
  return grcore_snapshot_writer_write(writer, b, sizeof b);
}

GRCORE_Result grcore_snapshot_writer_u32(
    GRCORE_SnapshotWriter * writer, uint32_t value) {
  unsigned char b[4];
  put_u32(b, value);
  return grcore_snapshot_writer_write(writer, b, sizeof b);
}

GRCORE_Result grcore_snapshot_writer_string(
    GRCORE_SnapshotWriter * writer, const char * text) {
  size_t length = text == NULL ? 0 : strlen(text);
  GRCORE_Result r = grcore_snapshot_writer_u64(writer, length);
  if (r != GRCORE_OK) {
    return r;
  }
  /* The terminator is written too, so a reader can hand back a C string. */
  return grcore_snapshot_writer_write(
      writer, text == NULL ? "" : text, length + 1);
}

void grcore_snapshot_writer_refuse(GRCORE_SnapshotWriter * writer, const char * reason) {
  if (writer != NULL) {
    writer->refusal = reason;
  }
}

size_t grcore_snapshot_writer_size(const GRCORE_SnapshotWriter * writer) {
  return writer == NULL ? 0 : writer->draft->size;
}

const GRCORE_Allocator * grcore_snapshot_writer_allocator(
    const GRCORE_SnapshotWriter * writer) {
  return writer == NULL ? NULL : writer->allocator;
}

/* ---- the reader --------------------------------------------------------- */

GRCORE_Result grcore_snapshot_reader_view(
    GRCORE_SnapshotReader * reader, size_t size, const void ** out_data) {
  if (reader == NULL || out_data == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (reader->failed || size > reader->size - reader->at) {
    reader->failed = true;
    reader->reason = "a read past the end of a blob";
    return GRCORE_ERR_CORRUPT;
  }
  *out_data = reader->data + reader->at;
  reader->at += size;
  return GRCORE_OK;
}

GRCORE_Result grcore_snapshot_reader_read(
    GRCORE_SnapshotReader * reader, void * out, size_t size) {
  const void * view;
  if (out == NULL && size != 0) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result r = grcore_snapshot_reader_view(reader, size, &view);
  if (r == GRCORE_OK && size != 0) {
    memcpy(out, view, size);
  }
  return r;
}

GRCORE_Result grcore_snapshot_reader_u64(
    GRCORE_SnapshotReader * reader, uint64_t * out_value) {
  const void * view;
  if (out_value == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result r = grcore_snapshot_reader_view(reader, 8, &view);
  if (r == GRCORE_OK) {
    *out_value = get_u64(view);
  }
  return r;
}

GRCORE_Result grcore_snapshot_reader_u32(
    GRCORE_SnapshotReader * reader, uint32_t * out_value) {
  const void * view;
  if (out_value == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result r = grcore_snapshot_reader_view(reader, 4, &view);
  if (r == GRCORE_OK) {
    *out_value = get_u32(view);
  }
  return r;
}

GRCORE_Result grcore_snapshot_reader_string(GRCORE_SnapshotReader * reader,
    const char ** out_text, size_t * out_length) {
  uint64_t length;
  const void * view;
  if (out_text == NULL) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result r = grcore_snapshot_reader_u64(reader, &length);
  if (r != GRCORE_OK) {
    return r;
  }
  if (length >= reader->size - reader->at) {
    reader->failed = true;
    reader->reason = "a string longer than its blob";
    return GRCORE_ERR_CORRUPT;
  }
  r = grcore_snapshot_reader_view(reader, (size_t)length + 1, &view);
  if (r != GRCORE_OK) {
    return r;
  }
  if (((const char *)view)[length] != '\0' ||
      memchr(view, '\0', (size_t)length) != NULL) {
    reader->failed = true;
    reader->reason = "a malformed string";
    return GRCORE_ERR_CORRUPT;
  }
  *out_text = view;
  if (out_length != NULL) {
    *out_length = (size_t)length;
  }
  return GRCORE_OK;
}

void grcore_snapshot_reader_fail(GRCORE_SnapshotReader * reader, const char * reason) {
  if (reader != NULL) {
    reader->reason = reason;
  }
}

size_t grcore_snapshot_reader_remaining(const GRCORE_SnapshotReader * reader) {
  return reader == NULL || reader->failed ? 0 : reader->size - reader->at;
}

/* ---- the failure record ------------------------------------------------- */

static GRCORE_Result fail(GRCORE_Context * c, GRCORE_Result r,
    const char * key, const char * reason) {
  c->snapshot_failure.result = r;
  c->snapshot_failure.key = key;
  c->snapshot_failure.reason = reason;
  return r;
}

GRCORE_Result grcore_context_snapshot_failure(
    const GRCORE_Context * context, GRCORE_SnapshotFailure * out_failure) {
  if (context == NULL || out_failure == NULL ||
      !grcore_context_owned_by_caller(context)) {
    return GRCORE_ERR_INVALID;
  }
  *out_failure = context->snapshot_failure;
  return GRCORE_OK;
}

/* ---- taking ------------------------------------------------------------- */

static bool hooked(const GRCORE_Key * key) {
  return grcore_key_snapshot(key) != NULL;
}

/* A hooked key's identity: present, not empty, and short enough for its
 * length byte. */
static bool identity_ok(const char * identity) {
  return identity != NULL && identity[0] != '\0' &&
      strlen(identity) <= IDENTITY_MAX_BYTES;
}

static void drafts_free(const GRCORE_Allocator * a, Draft * d, size_t n) {
  for (size_t i = 0; i < n; i++) {
    a->free_fn(a->ctx, d[i].data);
  }
  a->free_fn(a->ctx, d);
}

/* Writes the container for `drafts`; NULL on an allocation failure. */
static unsigned char * encode(const GRCORE_Allocator * a, const GRCORE_Context * c,
    const Draft * d, size_t n, size_t * out_size) {
  size_t size = MAGIC_SIZE + 2 + 2 + 1 + (sizeof PRODUCER - 1) + 1 +
      (sizeof GRCORE_BUILD_ID - 1) + CORE_SECTION + 4;
  for (size_t i = 0; i < n; i++) {
    size_t frame = 2 + strlen(d[i].name) + 1 + d[i].identity_size + 8;
    if (d[i].size > SIZE_MAX - frame || size > SIZE_MAX - frame - d[i].size) {
      return NULL;
    }
    size += frame + d[i].size;
  }
  unsigned char * bytes = a->malloc_fn(a->ctx, size);
  if (bytes == NULL) {
    return NULL;
  }
  bool paused = c->config == GRCORE_CONFIG_PAUSED;
  unsigned char * p = put_bytes(bytes, MAGIC, MAGIC_SIZE);
  p = put_u16(p, KIND_CONTEXT_SNAPSHOT);
  p = put_u16(p, FORMAT_VERSION);
  p = put_u8(p, (uint8_t)(sizeof PRODUCER - 1));
  p = put_bytes(p, PRODUCER, sizeof PRODUCER - 1);
  p = put_u8(p, (uint8_t)(sizeof GRCORE_BUILD_ID - 1));
  p = put_bytes(p, GRCORE_BUILD_ID, sizeof GRCORE_BUILD_ID - 1);
  p = put_u8(p, paused ? FLAG_PAUSED : 0u);
  p = put_u32(p, paused && c->pause_location.line > 0 ? (uint32_t)c->pause_location.line : 0u);
  p = put_u64(p, c->fuel_used);
  p = put_u64(p, c->fuel_limit);
  p = put_u64(p, grcore_context_memory_limit(c));
  p = put_u64(p, c->depth_limit[GRCORE_DEPTH_GUEST]);
  p = put_u64(p, c->depth_limit[GRCORE_DEPTH_NATIVE]);
  p = put_u32(p, (uint32_t)n);
  for (size_t i = 0; i < n; i++) {
    size_t name = strlen(d[i].name);
    p = put_u16(p, (uint16_t)name);
    p = put_bytes(p, d[i].name, name);
    p = put_u8(p, (uint8_t)d[i].identity_size);
    p = put_bytes(p, d[i].identity, d[i].identity_size);
    p = put_u64(p, (uint64_t)d[i].size);
    p = put_bytes(p, d[i].data, d[i].size);
  }
  *out_size = size;
  return bytes;
}

GRCORE_Result grcore_context_snapshot(GRCORE_Context * context,
    const GRCORE_Allocator * allocator, GRCORE_Snapshot ** out_snapshot) {
  if (context == NULL || out_snapshot == NULL ||
      !grcore_context_owned_by_caller(context) || context->tearing_down) {
    return GRCORE_ERR_INVALID;
  }
  fail(context, GRCORE_OK, NULL, NULL);
  if (context->config != GRCORE_CONFIG_PAUSED &&
      context->config != GRCORE_CONFIG_PARKED_OUTSIDE) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "the context is not paused or parked");
  }
  if (context->fuel_scope_count != 0 || context->nested != 0) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "a budget scope or nested activation is open");
  }
  /* A live persistent handle (RC-6) names a value of the heap a restore
   * would replace, so it refuses the snapshot as it refuses a restore; an
   * attached shared region (RC-10) is no one context's state to save. */
  if (context->persistent_live != 0) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "a live persistent handle");
  }
  if (context->nregions != 0) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "an attached shared region");
  }
  if (context->recorder_mode != GRCORE_RECORDER_OFF) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "a recording or a replay");
  }
  if (grcore_wait_outstanding(context)) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "an outstanding wait");
  }
  /* Everything that can be refused for the keys' shape is refused before
   * anything is allocated: an incomplete set of hooks, a key with no name, a
   * name the container cannot hold, more than one registration, two blobs of
   * one name, more blobs than a snapshot holds. */
  size_t n = 0;
  for (size_t i = 0; i < context->registration_count; i++) {
    const GRCORE_Key * k = context->registrations[i].key;
    const char * identity = grcore_key_snapshot_identity(k);
    if (!hooked(k)) {
      if (identity != NULL) {
        return fail(context, GRCORE_ERR_INVALID, k->name, "a key whose state a snapshot needs has no snapshot hooks");
      }
      continue;
    }
    if (grcore_key_restore(k) == NULL || grcore_key_settle(k) == NULL ||
        k->name == NULL || k->name[0] == '\0' ||
        strlen(k->name) > NAME_MAX_BYTES ||
        k->cardinality != GRCORE_CARDINALITY_ONE || !identity_ok(identity)) {
      return fail(context, GRCORE_ERR_INVALID, k->name, "a key whose hooks, name or identity a snapshot cannot hold");
    }
    for (size_t j = 0; j < i; j++) {
      const GRCORE_Key * other = context->registrations[j].key;
      if (hooked(other) && strcmp(other->name, k->name) == 0) {
        return fail(context, GRCORE_ERR_INVALID, k->name, "two keys of one name");
      }
    }
    n++;
  }
  if (n > GRCORE_SNAPSHOT_MAX_BLOBS) {
    return fail(context, GRCORE_ERR_LIMIT, NULL, "more keys than a snapshot holds");
  }
  const GRCORE_Allocator * a =
      allocator != NULL ? allocator : grcore_allocator_default();
  Draft * drafts = NULL;
  if (n != 0) {
    drafts = a->calloc_fn(a->ctx, n, sizeof *drafts);
    if (drafts == NULL) {
      return fail(context, GRCORE_ERR_OOM, NULL, NULL);
    }
  }
  size_t total = 0;
  size_t written = 0;
  for (size_t i = 0; i < context->registration_count; i++) {
    const GRCORE_Key * k = context->registrations[i].key;
    if (!hooked(k)) {
      continue;
    }
    Draft * d = &drafts[written++];
    d->name = k->name;
    d->identity = grcore_key_snapshot_identity(k);
    d->identity_size = strlen(d->identity);
    GRCORE_SnapshotWriter w = {a, d, &total, NULL};
    GRCORE_Result r = grcore_key_snapshot(k)(context, context->registrations[i].value, &w);
    if (r != GRCORE_OK) {
      drafts_free(a, drafts, written);
      return fail(context, r, k->name, w.refusal);
    }
  }
  size_t size = 0;
  unsigned char * bytes = encode(a, context, drafts, n, &size);
  drafts_free(a, drafts, n);
  if (bytes == NULL) {
    return fail(context, GRCORE_ERR_OOM, NULL, NULL);
  }
  const char * reason = NULL;
  GRCORE_Result r = adopt(a, bytes, size, out_snapshot, &reason);
  /* What this build wrote, this build reads: only the table can fail. */
  return r == GRCORE_OK ? GRCORE_OK : fail(context, r, NULL, reason);
}

/* ---- restoring ---------------------------------------------------------- */

static const GRCORE_Registration * find_by_name(
    const GRCORE_Context * c, const char * name) {
  for (size_t i = 0; i < c->registration_count; i++) {
    const GRCORE_Key * k = c->registrations[i].key;
    /* A nameless hooked key matches nothing; the validation in restore refuses
     * it, so it must not reach strcmp. */
    if (hooked(k) && k->name != NULL && strcmp(k->name, name) == 0) {
      return &c->registrations[i];
    }
  }
  return NULL;
}

bool grcore_restore_env_valid(const GRCORE_RestoreEnv * env) {
  /* See grcore_key_valid: judged by `size` alone. */
  return env != NULL && env->size >= GRCORE_RESTORE_ENV_MIN_SIZE &&
      env->size % _Alignof(GRCORE_RestoreEnv) == 0;
}

/* A member after `lookup` is read only where the environment's size covers it;
 * an absent one is NULL. */
static GRCORE_EntryFn env_entry(const GRCORE_RestoreEnv * env) {
  return env != NULL && GRCORE_RESTORE_ENV_HAS(env, entry) ? env->entry : NULL;
}
static void * env_entry_state(const GRCORE_RestoreEnv * env) {
  return env != NULL && GRCORE_RESTORE_ENV_HAS(env, entry_state)
      ? env->entry_state
      : NULL;
}
static const char * env_pause_file(const GRCORE_RestoreEnv * env) {
  return env != NULL && GRCORE_RESTORE_ENV_HAS(env, pause_file)
      ? env->pause_file
      : NULL;
}

static void * environment(const GRCORE_RestoreEnv * env, const char * name) {
  return env != NULL && env->lookup != NULL ? env->lookup(env->user, name)
                                            : NULL;
}

static GRCORE_Result run_restore(GRCORE_Context * c, const GRCORE_Snapshot * s,
    size_t index, const GRCORE_RestoreEnv * env, GRCORE_RestoreMode mode) {
  const Blob * b = &s->blobs[index];
  const GRCORE_Registration * reg = find_by_name(c, b->name);
  GRCORE_SnapshotReader reader = {b->data, b->size, 0, false, NULL};
  GRCORE_Result r = grcore_key_restore(reg->key)(c, reg->value, &reader,
      environment(env, b->name), mode);
  /* A hook that read past its blob and returned something else still read
   * bytes that break the format. */
  if (r != GRCORE_OK) {
    fail(c, r, reg->key->name, reader.reason);
  }
  return r;
}

/* Undoes the APPLY of the first `applied` blobs, newest first. */
static void abandon(GRCORE_Context * c, const GRCORE_Snapshot * s,
    size_t applied, const GRCORE_RestoreEnv * env) {
  while (applied > 0) {
    const Blob * b = &s->blobs[--applied];
    const GRCORE_Registration * reg = find_by_name(c, b->name);
    (void)grcore_key_settle(reg->key)(
        c, reg->value, environment(env, b->name), GRCORE_SETTLE_ABANDON);
  }
}

GRCORE_Result grcore_context_restore(GRCORE_Context * context,
    const GRCORE_Snapshot * snapshot, const GRCORE_RestoreEnv * env) {
  if (context == NULL || snapshot == NULL ||
      !grcore_context_owned_by_caller(context) || context->tearing_down) {
    return GRCORE_ERR_INVALID;
  }
  fail(context, GRCORE_OK, NULL, NULL);
  if (context->config != GRCORE_CONFIG_PARKED_OUTSIDE ||
      context->fuel_scope_count != 0 || context->nested != 0 ||
      (env != NULL && !grcore_restore_env_valid(env)) ||
      (snapshot->paused && env_entry(env) == NULL) ||
      /* A restore replaces the heap, and the values the group's handle table
       * roots for this context would name nothing in the new one. */
      grcore_handles_owned_count(&context->group->handles, context) != 0 ||
      /* And for the same reason what its own persistent table holds (RC-6);
       * shared memory (RC-10) is no one context's state to replace. */
      context->persistent_live != 0 || context->nregions != 0 ||
      context->recorder_mode != GRCORE_RECORDER_OFF || grcore_wait_outstanding(context)) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "the destination is not a fresh context");
  }
  /* The key set must be the snapshot's, exactly: a blob with no key on this
   * side has nowhere to go, and a key with hooks and no blob would be left as
   * a fresh one in a context that is otherwise not. */
  for (size_t i = 0; i < snapshot->blob_count; i++) {
    if (find_by_name(context, snapshot->blobs[i].name) == NULL) {
      return fail(context, GRCORE_ERR_INVALID, NULL, "a blob with no key in the destination");
    }
  }
  size_t destination_hooked = 0;
  for (size_t i = 0; i < context->registration_count; i++) {
    const GRCORE_Key * k = context->registrations[i].key;
    if (!hooked(k)) {
      if (grcore_key_snapshot_identity(k) != NULL) {
        return fail(context, GRCORE_ERR_INVALID, k->name, "a key whose state a snapshot needs has no snapshot hooks");
      }
      continue;
    }
    if (grcore_key_restore(k) == NULL || grcore_key_settle(k) == NULL ||
        k->name == NULL || k->cardinality != GRCORE_CARDINALITY_ONE ||
        !identity_ok(grcore_key_snapshot_identity(k))) {
      return fail(context, GRCORE_ERR_INVALID, k->name, "a key whose hooks or identity are incomplete");
    }
    destination_hooked++;
  }
  if (destination_hooked != snapshot->blob_count) {
    return fail(context, GRCORE_ERR_INVALID, NULL, "a destination key with no blob");
  }
  /* Every blob's writer is its destination key's (RC-46), checked before
   * any hook reads a byte of another build's blob. */
  for (size_t i = 0; i < snapshot->blob_count; i++) {
    const Blob * b = &snapshot->blobs[i];
    const GRCORE_Key * k = find_by_name(context, b->name)->key;
    const char * identity = grcore_key_snapshot_identity(k);
    if (strlen(identity) != b->identity_size ||
        memcmp(identity, b->identity, b->identity_size) != 0) {
      return fail(context, GRCORE_ERR_UNSUPPORTED, k->name,
          "a blob written by another build of its key");
    }
  }
  GRCORE_Result r = GRCORE_OK;
  for (size_t i = 0; i < snapshot->blob_count && r == GRCORE_OK; i++) {
    r = run_restore(context, snapshot, i, env, GRCORE_RESTORE_CHECK);
  }
  if (r != GRCORE_OK) {
    return r;
  }
  size_t applied = 0;
  while (applied < snapshot->blob_count && r == GRCORE_OK) {
    r = run_restore(context, snapshot, applied, env, GRCORE_RESTORE_APPLY);
    if (r == GRCORE_OK) {
      applied++;
    }
  }
  if (r != GRCORE_OK) {
    abandon(context, snapshot, applied, env);
    return r;
  }
  /* The destination's registration order, only so that the passes are
   * deterministic: every APPLY has run, so no key may depend on which of the
   * others is settled first. */
  for (size_t i = 0; i < context->registration_count && r == GRCORE_OK; i++) {
    const GRCORE_Registration * reg = &context->registrations[i];
    if (hooked(reg->key)) {
      r = grcore_key_settle(reg->key)(context, reg->value,
          environment(env, reg->key->name), GRCORE_SETTLE_PREPARE);
      if (r != GRCORE_OK) {
        fail(context, r, reg->key->name, NULL);
      }
    }
  }
  if (r != GRCORE_OK) {
    abandon(context, snapshot, applied, env);
    return r;
  }
  for (size_t i = 0; i < context->registration_count; i++) {
    const GRCORE_Registration * reg = &context->registrations[i];
    if (hooked(reg->key)) {
      (void)grcore_key_settle(reg->key)(context, reg->value,
          environment(env, reg->key->name), GRCORE_SETTLE_COMMIT);
    }
  }
  /* The fuel the source had used goes on (E-M7-2), so a deterministic run
   * counts as if it had not stopped; the limits are the destination's, as for
   * a fresh run. No verdict comes with it: the keys that paused the
   * destination's last life and the unwind it ended on are not the restored
   * context's, which "reports none". */
  context->fuel_used = snapshot->fuel_used;
  context->verdict_key_count = 0;
  context->unwind_result = GRCORE_OK;
  context->unwind_reason = GRCORE_UNWIND_NONE;
  context->scoped_unwind = 0;
  if (snapshot->paused) {
    context->entry = env_entry(env);
    context->entry_state = env_entry_state(env);
    context->pause_location.file = env_pause_file(env);
    context->pause_location.line = (int)snapshot->line;
    context->last_verdict = GRCORE_VERDICT_PAUSE;
    context->config = GRCORE_CONFIG_PAUSED;
  }
  grcore_context_refresh_derived(context);
  return GRCORE_OK;
}
