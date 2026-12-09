#!/usr/bin/env python3
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
"""PIC32 DEVCFG HEX record-shape gate (compile-only).

Pins docs/investigations/pic32_devcfg_hex_duplicates_20261127.md and
docs/fixes/2026/fix_pic32_devcfg_hex_records_20261127.md.

A PIC32 build used to emit every DEVCFG word twice at the same address
(the device-file `_FUSES` defaults, then the solved clock/configuration
fuses), each group in descending `_FUSE_BASE` order (BFC, BF8, BF4,
BF0).  The four words are one 128-byte boot-flash row, so a consumer
that programs per record (or starts a row on every non-adjacent
address) ran up to eight configuration program cycles for one row;
first-wins consumers got the erased defaults, and the image was correct
only under last-wins.

The compiler must emit the four config words exactly once, as one
ascending contiguous 16-byte run (which the HEX writer coalesces into a
single record), carrying the final solved values -- or, for an image
without a clock solve, the device defaults in that same canonical shape.

QEMU does not model fuses, so a compile-time record check is the gate.

Usage:  python3 unit-tests/test_pic32_devcfg_hex_records.py [--compiler PATH]
Exit:   0 = all PASS, 1 = failure.
"""
from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_COMPILER = ROOT / "bin" / "beta" / "jalv3-x86-64"
INCLUDE = ";".join([
    str(ROOT / "demo_lib"),
    str(ROOT / "third_party" / "jallib" / "lib"),
    str(ROOT / "sims"),
])

# Physical boot-flash config block: base address and the four dwords in
# ascending address order (little-endian on flash).
CASES = [
    # 32MX270F256B, 40 MHz FRC_SPLL: DEVCFG0..3 solved words.  The clean
    # record is the one quoted in the investigation.
    ("mx_solved", "32mx270f256b",
     ["pragma target clock 40_000_000", "pragma target OSC FRC_SPLL"],
     0x1FC00BF0, (0xFFFFFFFF, 0xFFF9F9D9, 0xFF605F59, 0x7FFFFFFB)),
    # Same part, no clock pragma: the device-file defaults, still one
    # canonical ascending block.
    ("mx_defaults", "32mx270f256b", [],
     0x1FC00BF0, (0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x7FFFFFFF)),
    # 32MZ1024EFH064, 200 MHz FRC_SPLL: the other fuse_base layout
    # (0x...FFC0, DEVCFG3 first) must canonicalise the same way.
    ("mz_solved", "32mz1024efh064",
     ["pragma target clock 200_000_000", "pragma target OSC FRC_SPLL"],
     0x1FC0FFC0, (0x41000000, 0x400131A0, 0x5F744739, 0x403FF753)),
]


def parse_hex(path: pathlib.Path):
    """Return (records, writes).

    records: list of (start_addr, payload_bytes) for type-00 records.
    writes:  dict addr -> number of times the HEX writes that byte.
    """
    records: list[tuple[int, bytes]] = []
    writes: dict[int, int] = {}
    base = 0
    for line in path.read_text().splitlines():
        line = line.strip()
        if not line.startswith(":"):
            continue
        raw = bytes.fromhex(line[1:])
        if len(raw) < 5:
            continue
        count = raw[0]
        addr = (raw[1] << 8) | raw[2]
        rectype = raw[3]
        payload = raw[4:4 + count]
        if rectype == 0:
            start = base + addr
            records.append((start, payload))
            for i, _b in enumerate(payload):
                writes[start + i] = writes.get(start + i, 0) + 1
        elif rectype == 4 and len(payload) >= 2:
            base = ((payload[0] << 8) | payload[1]) << 16
    return records, writes


def expected_block(base: int, words: tuple[int, ...]) -> bytes:
    return b"".join(w.to_bytes(4, "little") for w in words)


def compile_case(compiler: pathlib.Path, tmp: pathlib.Path, name: str,
                 device: str, pragmas: list[str]):
    src = tmp / f"{name}.jal"
    hexf = tmp / f"{name}.hex"
    body = [f"include {device}"]
    body += list(pragmas)
    body += ["var dword i", "forever loop", "   i = i + 1", "end loop", ""]
    src.write_text("\n".join(body))
    proc = subprocess.run(
        [str(compiler), "-s", INCLUDE, "-hex", str(hexf), str(src)],
        cwd=ROOT, capture_output=True, text=True)
    return proc.returncode, proc.stdout + proc.stderr, hexf


def check_case(name: str, rc: int, out: str, hexf: pathlib.Path,
               base: int, words: tuple[int, ...]) -> tuple[int, int]:
    passed = 0
    failures = 0

    def ok(msg: str) -> None:
        nonlocal passed
        passed += 1
        print(f"PASS {name}: {msg}")

    def bad(msg: str) -> None:
        nonlocal failures
        failures += 1
        print(f"FAIL {name}: {msg}")

    if rc != 0 or "0 errors" not in out:
        bad(f"compile failed (rc={rc})\n{out}")
        return passed, failures
    if not hexf.is_file():
        bad("no HEX produced")
        return passed, failures

    records, writes = parse_hex(hexf)
    want = expected_block(base, words)
    addrs = [base + 4 * i for i in range(4)]

    # (1) the block is one record: 16 bytes, starting at the block base
    covering = [(a, p) for (a, p) in records if a <= base and base + 16 <= a + len(p)]
    exact = [(a, p) for (a, p) in records if a == base]
    if len(exact) == 1 and len(exact[0][1]) == 16 and exact[0][1] == want:
        ok(f"one ascending :10 record at 0x{base:08X}")
    elif exact:
        got = exact[0][1]
        bad(f"record at 0x{base:08X} is not the clean 16-byte block "
            f"(len={len(got)}, data={got.hex().upper()}, "
            f"want={want.hex().upper()})")
    else:
        # describe what is there: separate per-word records and their order
        seen = [(a, p.hex().upper()) for (a, p) in records
                if any(a <= x < a + len(p) for x in addrs)]
        bad(f"no record starts at 0x{base:08X}; config records: {seen}")
        if covering:
            bad("the block is covered by a record that does not start at "
                "its base (non-contiguous / descending layout)")

    # (2) exactly one record covers each DEVCFG address, and it is the same
    owners = {}
    for i, addr in enumerate(addrs):
        own = [j for j, (a, p) in enumerate(records) if a <= addr < a + len(p)]
        owners[addr] = own
        if len(own) != 1:
            bad(f"DEVCFG address 0x{addr:08X} is covered by {len(own)} "
                f"records (want exactly 1)")
    if all(len(v) == 1 for v in owners.values()) \
            and len({v[0] for v in owners.values()}) == 1:
        ok("one record covers all four DEVCFG addresses")
    elif all(len(v) == 1 for v in owners.values()):
        bad("the four DEVCFG addresses are split across records "
            f"({[v[0] for v in owners.values()]})")

    # (3) no byte anywhere is written twice (the duplicate-address defect)
    dup = sorted(a for a, n in writes.items() if n > 1)
    if dup:
        lo, hi = dup[0], dup[-1]
        bad(f"{len(dup)} byte(s) written more than once "
            f"(0x{lo:08X}..0x{hi:08X})")
    else:
        ok("every HEX byte is written exactly once")

    # (4) values: the solved words (or defaults) are what the block carries
    got_words = []
    for a in addrs:
        chunk = b""
        for off in range(4):
            v = 0xFF
            for (ra, rp) in records:
                if ra <= a + off < ra + len(rp):
                    v = rp[a + off - ra]
            chunk += bytes([v])
        got_words.append(int.from_bytes(chunk, "little"))
    got_words = tuple(got_words)
    if got_words == tuple(words):
        ok("solved DEVCFG words exact "
           + ", ".join(f"0x{w:08X}" for w in got_words))
    else:
        bad("DEVCFG words drift: got "
            + ", ".join(f"0x{w:08X}" for w in got_words) + ", want "
            + ", ".join(f"0x{w:08X}" for w in words))

    return passed, failures


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", default=str(DEFAULT_COMPILER))
    args = ap.parse_args(argv)
    compiler = pathlib.Path(args.compiler)
    if not compiler.is_file():
        print(f"error: compiler not found: {compiler}")
        return 2

    passed = 0
    failures = 0
    with tempfile.TemporaryDirectory(prefix="pic32devcfg.") as td:
        tmp = pathlib.Path(td)
        for name, device, pragmas, base, words in CASES:
            rc, out, hexf = compile_case(compiler, tmp, name, device, pragmas)
            p, f = check_case(name, rc, out, hexf, base, words)
            passed += p
            failures += f

    print(f"{'RESULT: PASS' if not failures else 'RESULT: FAIL'}"
          f" ({passed}/{passed + failures})")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
