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
 * The wait table's index (wait_internal.h): a region finds the waiters at an
 * offset in it, and a context an asynchronous wait by its token. The caller
 * holds whatever guards the index.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "wait_internal.h"

/* The way down from a link: the key's next bit, lowest first, so that keys
 * counted up from anywhere (tokens, neighbouring words) spread evenly. */
static unsigned next_bit(uint64_t * bits) {
  unsigned bit = (unsigned)(*bits & 1u);
  *bits >>= 1;
  return bit;
}

GRCORE_WaitNode * grcore_wait_index_find(const GRCORE_WaitIndex * index, uint64_t key) {
  uint64_t bits = key;
  const GRCORE_WaitLink * at = index->root;
  while (at != NULL) {
    grcore_wait_point(GRCORE_WAIT_POINT_VISITED, at->node);
    if (at->key == key) {
      return at->node;
    }
    at = at->child[next_bit(&bits)];
  }
  return NULL;
}

GRCORE_WaitNode * grcore_wait_index_add(GRCORE_WaitIndex * index,
    GRCORE_WaitLink * link, GRCORE_WaitNode * node, uint64_t key) {
  uint64_t bits = key;
  GRCORE_WaitLink * parent = NULL;
  GRCORE_WaitLink ** slot = &index->root;
  link->parent = NULL;
  link->child[0] = NULL;
  link->child[1] = NULL;
  link->key = key;
  link->node = node;
  while (*slot != NULL) {
    parent = *slot;
    grcore_wait_point(GRCORE_WAIT_POINT_VISITED, parent->node);
    if (parent->key == key) {
      return parent->node;
    }
    slot = &parent->child[next_bit(&bits)];
  }
  link->parent = parent;
  *slot = link;
  return NULL;
}

/* What points at `link`: its parent's child, or the root. */
static GRCORE_WaitLink ** slot_of(GRCORE_WaitIndex * index, const GRCORE_WaitLink * link) {
  if (link->parent == NULL) {
    return &index->root;
  }
  return &link->parent->child[link->parent->child[1] == link];
}

void grcore_wait_index_replace(
    GRCORE_WaitIndex * index, GRCORE_WaitLink * old, GRCORE_WaitLink * link) {
  *slot_of(index, old) = link;
  link->parent = old->parent;
  for (int i = 0; i < 2; i++) {
    link->child[i] = old->child[i];
    if (link->child[i] != NULL) {
      link->child[i]->parent = link;
    }
  }
  old->parent = NULL;
  old->child[0] = NULL;
  old->child[1] = NULL;
}

void grcore_wait_index_remove(GRCORE_WaitIndex * index, GRCORE_WaitLink * link) {
  /* Any leaf below it may take its place: it has the bits that lead there. */
  GRCORE_WaitLink * leaf = link;
  while (leaf->child[0] != NULL || leaf->child[1] != NULL) {
    leaf = leaf->child[leaf->child[0] == NULL];
    grcore_wait_point(GRCORE_WAIT_POINT_VISITED, leaf->node);
  }
  *slot_of(index, leaf) = NULL;
  leaf->parent = NULL;
  if (leaf != link) {
    grcore_wait_index_replace(index, link, leaf);
  }
}
