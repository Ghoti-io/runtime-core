#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-only
# Copyright (C) 2026 Corey Pennycuff
"""Writes the seed corpus of the replay_log fuzz harness.

The layout is written out here from the format's description in
src/b/recorder.c, independently of the C code. A seed whose first byte is odd
is records only (the harness supplies a real prefix and stamp); an even one is
a whole log, whose stamp is made up and so is refused as another build once
its structure is accepted.

    python3 tests/fuzz/make_replay_log_seeds.py tests/fuzz/corpus/replay_log
"""

import os
import struct
import sys

STAMP, REQUEST, HOST, ENGINE = 1, 2, 3, 4
INTERRUPT = 1 << 2
TERMINATE = 1 << 0
TIME = 1 << 1


def record(kind, payload, version=1, length=None):
    n = len(payload) if length is None else length
    return struct.pack("<BBI", kind, version, n) + payload


def position(fuel, function=0, offset=0, engine=0):
    return struct.pack("<QQQI", fuel, function, offset, engine)


def request(fuel, word, overflow=()):
    return record(REQUEST, position(fuel) + struct.pack("<QI", word, len(overflow)) +
                  b"".join(struct.pack("<Q", w) for w in overflow))


def host(fuel, tag, data):
    return record(HOST, position(fuel) + struct.pack("<I", tag) + data)


def engine(fuel, name, data):
    return record(ENGINE, position(fuel) + bytes([len(name)]) + name + data)


def prefix(kind=1, version=1, producer=b"seed"):
    return b"GRCLOG\0\1" + struct.pack("<HHB", kind, version, len(producer)) + producer


def stamp(engine_name=b"fuzz", identity=b"", build=b"0" * 64):
    return record(STAMP, struct.pack("<HHH", 0, 0, 0) + bytes([len(build)]) + build +
                  bytes([len(engine_name)]) + engine_name +
                  struct.pack("<H", len(identity)) + identity)


# The walk charges 1 + step % 3 fuel per step, so its fuel after step s is the
# sum of those; the eighth steps (7, 15, ...) read a host result with tag
# step % 4 and an engine record under "fuzz.key".
def fuel_after(step):
    return sum(1 + s % 3 for s in range(step + 1))


SEEDS = {
    # Records only.
    "r-empty": b"\x01",
    "r-interrupt": b"\x01" + request(fuel_after(3), INTERRUPT),
    "r-terminate": b"\x01" + request(fuel_after(5), TERMINATE),
    "r-two-requests": b"\x01" + request(fuel_after(2), TIME) + request(fuel_after(4), INTERRUPT),
    "r-overflow": b"\x01" + request(fuel_after(1), 1 << 63 | 1 << 9, (0, 1 << 3)),
    "r-host-engine": b"\x01" + host(fuel_after(7), 3, b"\x2a" * 8) +
                     engine(fuel_after(7), b"fuzz.key", b"abc"),
    "r-wrong-tag": b"\x01" + host(fuel_after(7), 1, b""),
    "r-passed": b"\x01" + request(0, INTERRUPT),
    "r-unknown-type": b"\x01" + record(9, b"x"),
    "r-newer-record": b"\x01" + record(REQUEST, b"", version=2),
    "r-truncated": b"\x01" + request(fuel_after(3), INTERRUPT)[:-3],
    "r-long-length": b"\x01" + record(HOST, position(1) + b"\0\0\0\0", length=1 << 30),
    "r-second-stamp": b"\x01" + stamp(),
    "r-many-words": b"\x01" + request(fuel_after(0), 0, tuple(range(1, 80))),
    # Whole logs.
    "w-empty": b"\x00",
    "w-magic": b"\x00GRCLOX\0\1",
    "w-made-up-build": b"\x00" + prefix() + stamp() + request(3, INTERRUPT),
    "w-other-kind": b"\x00" + prefix(kind=2) + stamp(),
    "w-newer": b"\x00" + prefix(version=9) + stamp(),
    "w-zero-version": b"\x00" + prefix(version=0) + stamp(),
    "w-no-stamp": b"\x00" + prefix() + request(3, INTERRUPT),
    "w-short-prefix": b"\x00" + prefix()[:11],
    "w-bad-stamp": b"\x00" + prefix() + record(STAMP, b"\0" * 7),
}


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "tests/fuzz/corpus/replay_log"
    os.makedirs(out, exist_ok=True)
    for name, data in SEEDS.items():
        with open(os.path.join(out, name), "wb") as f:
            f.write(data)
    print(f"{len(SEEDS)} seeds in {out}")


if __name__ == "__main__":
    main()
