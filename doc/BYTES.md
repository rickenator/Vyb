# Bytes: the construct for binary data (design note, from the VybForge port)

## The problem it removes

The GLM-5.3 port reads raw tensor payloads — 12.6 MB per expert group, ~85 GB per token — and the only byte
container the language offered on that path was `String`. That has three costs, all measured:

- **registry**: every `String` is entered in the runtime's string registry (refcount, tombstones, a global lock, a
  table that grew 262,144 -> 1,048,576 buckets during one 8-step run). A 12.6 MB blob has no string semantics but
  pays that cost on every create/release;
- **leak surface**: the live-string count reached 361,228 in a 4-step run, ~117k of them ~55-char tensor NAMES and
  ~71k absolute PATHS — the dominant growth in the process's RSS;
- **cost of the alternative**: `Vec<Int>` is 8 bytes per element, so a byte buffer in `Vec<Int>` is 8x the memory.

## What already exists in Vyb (no new representation needed)

- **`Vec<UInt8>` is a real 1-byte-per-element container.** Measured: 16,000,000 elements cost +31 MB RSS (data
  16 MB + growth slack), against +32 MB for only 2,000,000 `Vec<Int>` elements.
- **`io.read_bytes(f)` / `io.read_bytes_at(f, off, n)`** return `Vec<UInt8>?` straight from the C runtime
  (`vyb_io_read_bytes_opt` / `vyb_io_read_bytes_at_opt`), explicitly so "raw binary (incl. NULs / high-bit bytes)
  round-trips without ever passing through a String" (issue #213).
- **`addr(v)` on a borrowed Vec yields its data pointer** — `native/tensor/tensor.vyb:bulk_htod` proves the layout
  and the pattern: a Vec is `{data ptr, size, cap}`, so `addr(v)` names the header, `at(hdr)` reads the first word
  (the element buffer), and one `cuMemcpyHtoD_v2(base, dp, n)` uploads the whole thing.

So the byte path for both file reads and GPU uploads works TODAY. `Bytes` is a NAME for `Vec<UInt8>`, not a new
runtime representation.

## The two gaps that stop it being a first-class convenience

1. **A type alias is not exported across modules.** `type<Vec<UInt8>> Bytes;` parses and works inside a module, but
   `import bytes::{Bytes}` fails with `Imported symbol 'Bytes' is not exported`. The import splice and export filter
   in `src/module_registry.cpp` (`declarationName` already knows `TypeAliasDeclaration`) carry functions and
   variables, not aliases. Fixing that makes `Bytes` usable as a shared, named type across the stdlib.
2. **`UInt8` has no `.to_string()`** (and no printing path): a byte value can be pushed and read as `Int` but not
   printed directly ("Failed to evaluate object for to_string method call").

## Recommended use until (1) lands

Write `Vec<UInt8>` explicitly, read with `io.read_bytes_at`, upload with `addr(v)` + `cuMemcpyHtoD_v2(base, dp, n)`.
That is what the port should migrate to for every tensor payload; the alias is cosmetic on top of it.

## Measurements that motivated this (VybForge doc/TOKEN-BUDGET.md)

- live strings 132 -> 312,728 over 4 decode steps with the expert slab OFF (so not the fill path);
- prefix histogram of the live set: `model.language_m` 116,913 / `/srv/models/glm5` 70,870 / >96 other prefixes
  167,963, including a clean 42-per-step family whose first bytes are raw binary (one per layer);
- the runtime's large-block pool is NOT the grower: `retained_pool` stayed at 0-4 MB throughout.
