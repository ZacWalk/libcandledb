# libcandledb

[![CI](https://github.com/ZacWalk/libcandledb/actions/workflows/ci.yml/badge.svg)](https://github.com/ZacWalk/libcandledb/actions/workflows/ci.yml)

An embeddable C17 time-series store for market ticks and candles. One ingester writes to a single file while other
processes query or replay it. Records are keyed by `(symbol, time, seq)`; `seq` distinguishes trades at the same
timestamp. The page cache uses caller-provided memory and reads 64 KiB pages without mapping the file, so the database
can grow beyond RAM. The file format is little-endian and uses CRC-32C checksums.

## Status

**Pre-1.0, file format v7.** This build reads and writes v7 only. A batch rejected before commit leaves committed data
unchanged, but **v7 is not crash-atomic**: a crash or I/O failure during commit can leave partial changes even if the
file opens and `cdb_verify` passes. Keep the upstream source or a trusted backup. After an interrupted commit, restore
or rebuild before trusting the data or resuming from the stored ingest cursor.

`cdb_backup` stages and flushes a copy before publishing it at a new path. If the destination exists, it returns
`DD_EXISTS` without replacing it. Backup does not verify the source. See
[durability and crash safety](docs/design.md#durability-and-crash-safety) for details.

## Quickstart

The [C17 example](examples/quickstart.c) supplies an allocator, writes three trades (two at the same timestamp),
looks up the last trade as of that timestamp, and scans a time window. Run it from this checkout:

```powershell
.\dd.ps1 test-debug -R candledb-quickstart -V
```

On Linux, run `./dd test-debug -R candledb-quickstart -V`. The test uses a disposable database. If you run
`candledb_quickstart` directly, give it a dedicated sample path: it overwrites its sample keys on reruns.

## Embedding

Use a checkout that provides the `cdb_*` API and these two CMake targets:

```cmake
add_subdirectory(path/to/libcandledb candledb)
target_link_libraries(app PRIVATE libcandledb::candledb libcandledb::candledb_os)
```

`candledb` is the engine; it makes no system calls and uses the caller's memory blocks or allocator. `candledb_os`
supplies the Windows or POSIX file host. Link just the engine if you provide your own `cdb_host`.

The [API reference](docs/api.md) covers exact and as-of lookups, fixed-width reads, merged replay, and batched writes.
Use one handle per thread or serialize access to a shared handle. A blocking scan holds a shared lock until closed.
`CDB_SCAN_NONBLOCKING` releases it between chunks; that mode is read-committed, not a snapshot.

## Building and testing

The headless build uses CMake 3.21+ and Ninja, with Visual Studio's x64 C/C++ tools on Windows or GCC and G++ on Linux.
Use `.\dd.ps1` on Windows or `./dd` on Linux:

| Command | What it runs |
| --- | --- |
| `build` | Debug and Release builds |
| `test` | Debug and Release suites, including the quickstart, cache audit, and small-cache runs |
| `asan` | AddressSanitizer; also UndefinedBehaviorSanitizer on Linux |

CI runs `test` and `asan` on Windows and Ubuntu. For performance figures from your own build, run
`test-release -R candledb-basic -V` and look for `basic.large_dataset`.

## Documentation

- [Public header](include/candledb.h) and [OS host](include/candledb_os.h) — function contracts.
- [Design](docs/design.md) — on-disk format, indexing, caching, and locking.
- [Tests](docs/design.md#tests) — the suites, fault injection, and what the crash tests prove.

MIT licensed; see [LICENSE](LICENSE).
