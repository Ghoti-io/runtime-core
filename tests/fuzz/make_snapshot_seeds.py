#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-only
# Copyright (C) 2026 Corey Pennycuff
"""Writes the seed corpus of the snapshot fuzz harness.

The layout is written out here from the format's description in
src/b/snapshot.c and src/a/stack.c, independently of the C code. A seed whose
first byte is odd is a body: the core section and the blobs, after which the
harness puts a real prefix in front and gives a blob whose identity length is
0xFF this build's identity. An even seed is a whole container, whose producer
and build identity are made up, so it is refused as unsupported once its
structure is accepted.

    python3 tests/fuzz/make_snapshot_seeds.py tests/fuzz/corpus/snapshot
"""

import os
import struct
import sys

GUEST_MAGIC = 0x3430304B54534752  # "RGSTK004"
STACK_BASE = 8
HEADER = 72
CONTINUATION_VERSION = 1
BUILD = 0xFF  # the harness substitutes this build's identity


def tag_for(offset):
    return (((offset * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF) >> 32) ^ 0xA5C3E1F7


def frame(offset, prev, engine, slots, function=7, at=9, kind=0, in_callback=0,
          step=0, continuation=0):
    size = HEADER + 8 * len(slots)
    head = struct.pack("<QQQ", prev, function, at)
    head += struct.pack("<12I", size, engine, len(slots), 0, tag_for(offset), step,
                        0, 0, in_callback, continuation, kind, 0)
    return head + b"".join(struct.pack("<Q", s) for s in slots), size


def guest(frames_spec, engines=(b"fuzz-a", b"fuzz-b")):
    out = struct.pack("<QQ", GUEST_MAGIC, len(engines))
    for name in engines:
        out += struct.pack("<Q", len(name)) + name + b"\0"
    offset, prev, body, top = STACK_BASE, 0, b"", 0
    for spec in frames_spec:
        data, size = frame(offset, prev, **spec)
        body += data
        top, prev = offset, offset
        offset += size
    return out + struct.pack("<QQQ", len(frames_spec), top, offset) + body


def blob(name, data, identity=b"", build=False):
    out = struct.pack("<H", len(name)) + name
    out += bytes([BUILD]) if build else bytes([len(identity)]) + identity
    return out + struct.pack("<Q", len(data)) + data


def core(paused=False, line=0, fuel=0):
    return struct.pack("<BIQQQQQ", 1 if paused else 0, line, fuel,
                       0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF, 64, 0xFFFFFFFFFFFFFFFF)


def values(*xs, text=None):
    out = struct.pack("<I", len(xs)) + b"".join(struct.pack("<Q", x) for x in xs)
    if text is not None:
        out += struct.pack("<Q", len(text)) + text + b"\0"
    return out


def body(blobs, **kw):
    return b"\x01" + core(**kw) + struct.pack("<I", len(blobs)) + b"".join(blobs)


def main(directory):
    os.makedirs(directory, exist_ok=True)
    values_id = b"fuzz.values 1"
    empty_stack = guest([])
    two_frames = guest([dict(engine=1, slots=[1, 2, 3, 4]),
                        dict(engine=2, slots=[5, 6])])
    # A continuation record (kind 1) inside a callback. Its seven fixed slots
    # are the version, the callback id, the continuation it waits to run, the
    # step, the callee state, the count of saved values after the fixed slots
    # and the callee's own slot; one saved value follows.
    record = guest([dict(engine=1, slots=[1, 2]),
                    dict(engine=2, kind=1, in_callback=1, step=3, continuation=1,
                         slots=[CONTINUATION_VERSION, 77, 0, 3, 0, 1, 0, 99])])
    # A step-finish record: no callback, outside any callback, its callee
    # already delivered.
    finish = guest([dict(engine=1, slots=[1]),
                    dict(engine=1, kind=1,
                         slots=[CONTINUATION_VERSION, 0xFFFFFFFFFFFFFFFF, 0, 0, 1, 0, 5])])
    seeds = {
        "body-empty": body([]),
        "body-values": body([blob(b"runtime-core.guest", empty_stack, build=True),
                             blob(b"fuzz.values", values(1, 2, 3, text=b"hi"), values_id)]),
        "body-empty-stack": body([blob(b"runtime-core.guest", empty_stack, build=True),
                                  blob(b"fuzz.values", values(), values_id)]),
        "body-two-frames": body([blob(b"runtime-core.guest", two_frames, build=True),
                                 blob(b"fuzz.values", values(9), values_id)]),
        "body-record": body([blob(b"runtime-core.guest", record, build=True),
                             blob(b"fuzz.values", values(), values_id)]),
        "body-paused": body([blob(b"runtime-core.guest", two_frames, build=True),
                             blob(b"fuzz.values", values(), values_id)],
                            paused=True, line=42, fuel=1000),
        "body-finish": body([blob(b"runtime-core.guest", finish, build=True),
                             blob(b"fuzz.values", values(), values_id)]),
        "body-other-build": body([blob(b"runtime-core.guest", empty_stack, build=True),
                                  blob(b"fuzz.values", values(1), b"fuzz.values 2")]),
        "whole-made-up-build": b"\x00" + b"GRCSNAP\x01" + struct.pack("<HH", 1, 1)
        + bytes([4]) + b"made" + bytes([64]) + b"0" * 64 + core() + struct.pack("<I", 0),
    }
    for name, data in seeds.items():
        with open(os.path.join(directory, name), "wb") as f:
            f.write(data)


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "tests/fuzz/corpus/snapshot")
