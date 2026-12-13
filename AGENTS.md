# libcandledb — agent instructions

[README.md](README.md): what libcandledb is, how to build, test and use it.
[docs/api.md](docs/api.md): every function and the semantics worth knowing.
[docs/design.md](docs/design.md): how it works inside - page formats,
algorithms, transactions, the page cache and locking; read the section for what
you change, and update it rather than restating design here.
[docs/testing.md](docs/testing.md): how it is tested and what is planned. The
doc comments in [src/candledb.h](src/candledb.h) own each function's contract.

## Non-negotiables

- **C11, one file, nothing else.** The implementation is all of
  `src/candledb.c`, over the C library and the OS file APIs; no dependency and
  no C++ in the library. Platform code is guarded with `#ifdef _WIN32` /
  `#ifdef _MSC_VER`, and builds with MSVC on Windows and GCC on Linux, x64 only.
- **The public API holds still.** equity-app and price-app link the target
  `candledb` (alias `libcandledb::candledb`) and include `candledb.h` from
  `src/`. Add; never rename a header, function or target, or change a
  signature.
- **Never set the CRT.** `CMAKE_MSVC_RUNTIME_LIBRARY` is the consumer's choice,
  and the library's warning and code-generation flags stay `PRIVATE`.
- **Changing any on-disk struct changes the format.** There is no migration
  path: bump `CANDLEDB_MAGIC`, update the matching `CDB_STATIC_ASSERT` (the
  build fails until you do), and note it in [docs/design.md](docs/design.md)
  and the README's status note. Little-endian only.
- **Return `CandleDB_Status`**: `CANDLEDB_OK` (0), `CANDLEDB_NOT_FOUND` (-1),
  `CANDLEDB_ERROR` (-2), `CANDLEDB_FULL` (-3), `CANDLEDB_CORRUPT` (-4),
  `CANDLEDB_INVAL` (-5).

## Invariants that break things silently

- **All page access goes through `page_pin` / `page_pin_zero` /
  `page_unpin` / `page_dirty`.** Never touch `db->storage` directly.
- **All OS I/O goes through `io_read` / `io_write` / `io_fsync` /
  `file_lock` / `file_unlock`**, which dispatch via `db->io`. Call the
  `*_os` implementations directly only from the default table itself,
  or fault injection stops working.
- **All data page writes go through `page_write_checked`.** It stamps the
  CRC trailer. A page written with a bare `io_write` fails its own
  checksum the next time it is read, which looks like disk corruption.
- **The last 4 bytes of every page are the checksum.** Sizes and offsets
  are relative to `CDB_PAGE_BODY`, never `CANDLEDB_PAGE_SIZE`. Any layout
  that runs to the end of the page silently eats the CRC.
- **Leaves have two layouts.** `LeafHeader.record_size == 0` is the
  variable-width slot directory; non-zero is a fixed columnar leaf with no
  slots at all. Read through `leaf_find` / `leaf_key_at` / `leaf_val_at`,
  and only call `leaf_slots()` after checking `record_size == 0` —
  otherwise you are reinterpreting the `times[]` column as slots.
- **Every pin needs a matching unpin on every path, including errors.**
  A leaked pin starves the clock sweep and surfaces much later as
  `CANDLEDB_FULL` from an unrelated write. The `candledb_audit` and
  low-memory (`candledb_cache16`, `candledb_cache32`) tests catch these
  early.
- **A pinned pointer is only valid while pinned.** Any intervening pin can
  evict/reuse the slot, so re-pin rather than caching `uint8_t*` across
  calls. Capture the page id *before* advancing a cursor, or the unpin
  will target the wrong page.
- **Mutations must set `page_dirty`** or they are lost at eviction.
- **Writes happen inside a transaction** (`txn_begin` → mutate →
  `txn_commit` / `txn_rollback`) while holding the exclusive file lock;
  reads take the shared lock and call `db_refresh_meta` first.
- **A failed commit unwinds through `txn_discard`, not just
  `cache_discard_dirty`.** The writer mutates the active meta in place, so
  abandoning a transaction must re-read both meta pages from disk;
  `db_refresh_meta` will not do it for you (it short-circuits when the
  on-disk `txn_id` has not moved).
- **A commit is only atomic at the meta flip, not during the flush.**
  Modified pre-existing pages are written in place beforehand, so an
  interrupted commit can publish part of a batch. Do not add tests or docs
  that assert all-or-nothing under a crash until the undo log exists —
  docs/testing.md §6.
- **Dirty spill safety:** only cache slots marked `fresh` (page allocated
  by the current transaction) may be written to disk mid-transaction.
  Spilling a pre-existing page would destroy the copy that rollback and
  readers on the older meta still need. See §6 of the design doc before
  touching `cache_evict` / `cache_flush_all` / `cache_discard_dirty`.
- **Deleting a symbol directory slot leaves a tombstone.** Zeroing it
  would cut the probe chain of any symbol that collided with it.
- **An iterator borrows its handle and holds a file lock.** It must be
  closed before `candledb_close`; the library does not track open
  iterators and will not save a caller who gets the order wrong.
- A `CandleDB*` handle is single-threaded by contract. Do not add locking
  inside the handle to "fix" a threading bug in a caller.

## Layout

| Path | Holds |
|---|---|
| `src/candledb.c` | The implementation, all of it |
| `src/candledb.h` | The public header and every function's contract |
| `src/candledb_internal.h` | Test-only hooks: the injectable I/O table, the CRC probe, the structural audit |
| `src/test_candledb.c` | The C suite, on its own small harness; `--cache PAGES` for the low-memory passes |
| `tests/cxx_api.cpp` | The header read by C++23, as the applications read it, and their round trip |
| `tests/ubsan-failure.c`, `tests/ubsan-failure.cmake` | The probe that proves a UBSan finding fails the Linux `asan` build |
| `cmake/` | The shared dependency loader and an empty pin list: libcandledb depends on nothing |
| `docs/` | The API, the design and the testing plan |
| `tmp/` | Scratch for direct runs of the suite (ignored); CTest's runs keep theirs in the build tree |

## Verifying a change

Build and test as [README.md](README.md#building-and-testing) shows, and read
the counts (`Results: 68/68 passed`), not just the exit code. Done means:

- `.\dd.ps1 test` passes on Windows, Debug and Release, with no warning at
  MSVC's `/W4`, and `./dd test` passes on Linux with no warning from GCC's
  `-Wall -Wextra` - from Windows, in WSL:
  `wsl -d Ubuntu --cd /mnt/c/code/apps/libcandledb -- sh -c './dd test'`.
- After touching leaf layout, pin handling, the transaction paths or anything
  cast out of a page, `.\dd.ps1 asan` and `./dd asan` pass too.
- With a Debug build present, the Clang Static Analyzer and clang-tidy (with
  `.clang-tidy`) report nothing; from `C:\code\apps`:
  `pwsh -NoProfile -File tools\analyze.ps1 -Project libcandledb -ClangTidy "<VS>\VC\Tools\Llvm\x64\bin\clang-tidy.exe"`,
  then the same with `-Tidy`. A deliberate exception is a
  `NOLINT(check): reason` comment.

equity-app and price-app build a sibling `../libcandledb` checkout in place of
their pin where their dependency declaration names it, so their tests can
exercise your working tree.

## Tests

`src/test_candledb.c` uses a tiny built-in harness — do not add a test
framework.

- Declare with `TEST(test_my_thing) { ... }`, assert with
  `CHECK(cond, fmt, ...)` (fails and returns), finish with `PASS()`.
- Call `cleanup()` before/after so `tmp/test_candledb.dat` does not leak
  between tests. A `CHECK` failure returns immediately, so a failing test
  leaks its handle and every later test then runs against stale data —
  `cleanup()` warns when it cannot delete the file. Fix the *first*
  failure before believing any that follow it.
- Register the test by adding `run_test_my_thing();` to `main`, in order.
- Each handle's cache is `TEST_CACHE` pages: 512 (32 MiB) by default, 16
  and 32 in the low-memory passes.
- Fault injection: install `g_fault_ops` with `candledb_internal_set_io`
  and `fault_arm(FAULT_WRITE, n)`. Start every fault scenario from
  `fresh_db_with(...)` — an aborted commit can leave the file damaged, and
  a damaged file answers the next question about the wrong thing.
- Any behavior change needs a test; crash-safety, fault-injection and
  cache-spill paths already have dedicated tests to model after.

## Style

`.\dd.ps1 fmt` applies `.clang-format` (tabs, Allman braces, 120 columns) to
`src/` and `tests/`; it needs clang-format on the PATH - Visual Studio ships one
in `VC\Tools\Llvm\x64\bin`. Public symbols are `candledb_` / `CandleDB_`,
internal statics `snake_case` with no prefix, macros and constants `CANDLEDB_`
or `CDB_` in `UPPER_SNAKE_CASE`. On-disk structs live inside
`#pragma pack(push, 1)`. Comments only where code needs explaining; new files
carry `SPDX-License-Identifier: MIT`.
