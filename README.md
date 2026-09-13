# libcandledb

[![CI](https://github.com/ZacWalk/libcandledb/actions/workflows/ci.yml/badge.svg)](https://github.com/ZacWalk/libcandledb/actions/workflows/ci.yml)

![Architecture, drawn for v5 under the former name SpikeDB](spikedb-diagram.png)

A single-file, embeddable, append-dominant time-series store for financial
market data. Composite primary key `(symbol_u64, time_u64, seq_u32)`,
sorted by `(time, seq)` within each `symbol`. Designed for one ingester
process and many concurrent reader processes (bots, training jobs,
dashboards).

> Status: pre-1.0. The API is stable in shape; the on-disk format (v7) may
> still change until 1.0, and a file written in another format version is not
> readable.

---

## Why libcandledb?

Financial tick / candle data has a very specific shape that general-purpose
KV stores handle poorly:

- **Two-part composite key.** Every record is `(symbol, time)` and the
  natural query is "give me all of `BTCUSDT` between `t0` and `t1`."
- **Timestamps are not unique.** One aggressive order prints several
  fills under a single exchange nanosecond, so the key carries a `seq`
  tiebreaker rather than forcing the ingester to fudge timestamps.
- **Point-in-time reads.** "What was the last trade as of `T`?" is the
  basis of every feature pipeline and mark-to-market, and doing it wrong
  is how lookahead bias gets into a backtest.
- **Append-dominant, mostly time-ordered.** Live ticks arrive nearly sorted
  but can occasionally land out of order (network reordering, late fills).
- **One writer, many readers.** A single ingester writes; many bots and
  training pipelines stream the same data concurrently from other
  processes — sometimes hours-long range scans.
- **"Anything new since X?"** Every bot polls "what is the latest tick I
  have?" thousands of times per second. This must be effectively free.
- **Data gets corrected.** Exchanges bust trades and vendors restate
  bars, so the store needs overwrite and delete — and an ingest cursor
  that commits atomically with the data, or a restart leaves a gap.
- **Massive files.** Per-symbol per-year tick volumes run
  into hundreds of GB. Memory-mapping is not an option — it would either
  thrash the page cache or limit the file to RAM.

**Initial use case:** ingest live exchange tick streams into a single file,
train models off the same file across multiple processes, then run live
strategies against a continuously-updated copy in production.

---

## Quick example

```c
#include "candledb.h"

CandleDB* db;
candledb_open(&db, "ticks.spdb", /* cache pages 64 KB */ 1024, 0);

/* Ingest a batch of ticks atomically */
CandleDB_Batch* b = candledb_batch_create();
for (int i = 0; i < n_ticks; i++) {
    candledb_batch_put(b, ticks[i].symbol, ticks[i].time_ns,
                       &ticks[i].payload, sizeof(ticks[i].payload));
}
candledb_write(db, b);   /* one transaction; a rejected batch writes nothing */
candledb_batch_destroy(b);

/* "Anything new since I last looked?" — the symbol's cached root page */
uint64_t latest;
candledb_max_time(db, BTCUSDT, &latest);

/* Point-in-time: what was the last trade as of the bar close? */
void* v; size_t vlen; uint64_t as_of_t;
if (candledb_get_le(db, BTCUSDT, bar_close_ns, &as_of_t, NULL, &v, &vlen) == CANDLEDB_OK) {
    mark_to_market(v, vlen);
    candledb_free(v);
}

/* Stream the latest 60 seconds */
CandleDB_Iter* it = candledb_scan(db, BTCUSDT,
                                  latest - 60ULL * 1000000000ULL, latest);
uint64_t t;
const void* val;
size_t len;
while (candledb_iter_next(it, &t, &val, &len)) {
    process_tick(t, val, len);
}
candledb_iter_close(it);

candledb_close(db);
```

---

## Design in one page

```
              ┌───────────── file ─────────────┐
              │  Pages 0..1   Meta A / Meta B  │  double-buffered, CRC32
              │  Pages 2..17  Symbol directory │  open-addressing hash → SymbolRoot
              │  Pages 18..   Skip-list nodes  │
              │               + Leaf pages     │
              │               + Free-list      │
              └────────────────────────────────┘
```

- **64 KB pages** everywhere, with an explicit page cache over
  `pread` / `ReadFile`. **No `mmap`**, so files can grow far beyond RAM.
- **One skip list per symbol**, indexing *leaf pages* rather than
  individual records. Leaves also form a doubly-linked list in time order,
  so a range scan is one `O(log N)` descent followed by a sequential walk.
- **Leaf page** = header + `(time, seq)`-sorted slot directory growing up +
  value heap growing down. Values live in the leaf; the maximum value is
  65000 B.
- **Per-symbol root page** caches `min_time` / `max_time` / `record_count`,
  so "what is the latest tick?" is a single warm cache hit.
- **Merged replay** across a watchlist is a heap over per-symbol cursors,
  so a backtest gets one globally time-ordered event stream without
  running N iterators.
- **Double-buffered, CRC-checked meta pages** publish a commit with a
  single atomic pointer flip. The flush that precedes the flip is not yet
  atomic, so a commit interrupted *mid-flush* can publish part of its
  batch: see the crash-safety caveat under [Status](#status).
- **Every page is checksummed** (CRC-32C in a 4-byte trailer), so a torn
  or bit-rotted page is rejected on read instead of returning a wrong
  price. `candledb_verify` walks the whole file for structural damage.
- **Multi-process safe** via an OS file range lock — shared for readers,
  exclusive for writers. Scans read a chunk at a time and can drop the
  lock in between, so an hours-long reader does not stall the ingester.

Full details — on-disk structures, algorithms, transaction and cache
internals, rationale, and known gaps — are in
**[docs/design.md](docs/design.md)**.

---

## API

Every call returns a `CandleDB_Status` or says in its header comment how it
reports failure, and [src/candledb.h](src/candledb.h) documents each one's
contract. The groups:

| Calls | For |
|---|---|
| `candledb_open`, `_open_ex`, `_close` | A handle on a file, created and formatted when missing; read-only on request |
| `candledb_batch_*`, `candledb_write`, `_write_ex`, `_sync` | Atomic batches of puts, overwrites, deletes and an ingest cursor, committed together |
| `candledb_get`, `_get_seq`, `_get_le`, `_get_ge`, `_get_meta` | Point, `seq` and as-of lookups, and the committed cursor |
| `candledb_scan`, `_scan_ex`, `_scan_multi`, `candledb_iter_*` | Range scans forwards or backwards, blocking or not, and merged replay of a watchlist |
| `candledb_max_time`, `_min_time`, `_count`, `_symbol_info`, `_max_times`, `_txn_id`, `_list_symbols`, `_wait_for_txn` | Polling: the latest tick, the counts, and whether anything has committed since last time |
| `candledb_symbol_define`, `_read_range` | Fixed-width symbols: columnar leaves read with one copy per leaf |
| `candledb_truncate_before`, `_delete_range`, `_symbol_drop` | Retention and corrections |
| `candledb_prefetch`, `_backup`, `_verify`, `_stats`, `_last_error`, `_strerror` | Operations and diagnostics |

[docs/api.md](docs/api.md) lists every signature and the semantics worth
knowing before the first call: key uniqueness, batch reuse, iterator
lifetimes, locking, path encoding and the value-size limit.

---

## Using it

libcandledb is `src/candledb.c` and `src/candledb.h`, C11 over the C library
and the OS file APIs, for x64 Windows (MSVC) and Linux (GCC).
`src/candledb_internal.h` exists only for the test suite. With CMake:

```cmake
include(FetchContent)
FetchContent_Declare(libcandledb
    GIT_REPOSITORY https://github.com/ZacWalk/libcandledb.git
    GIT_TAG        <commit>)
FetchContent_MakeAvailable(libcandledb)
target_link_libraries(app PRIVATE libcandledb::candledb)   # or plain candledb
```

The target puts `src/` on the include path. Its warning and code-generation
flags (it is compiled for AVX2) are its own, not its consumers', and the CRT is
the consumer's choice. Its tests build only when it is the top-level project.

---

## Building and testing

The repo's `dd` wrappers (`.\dd.ps1` on Windows, `./dd` on Linux) drive CMake
and CTest through `CMakePresets.json`. They need CMake 3.21+, Ninja and either
Visual Studio's x64 C++ tools, which `dd.ps1` finds and loads itself, or GCC and
G++ (`sudo apt-get install g++ cmake ninja-build`):

```pwsh
.\dd.ps1 build       # Debug and Release (./dd build on Linux)
.\dd.ps1 test        # both, then every test in each
.\dd.ps1 test-debug -L lowmem   # one configuration; CTest arguments pass through
.\dd.ps1 asan        # Debug under AddressSanitizer, and UBSan on Linux
.\dd.ps1 fmt         # clang-format src/ and tests/ (clang-format on the PATH)
```

Builds land in `build/x64-windows/` or `build/x64-linux/` (`debug`, `release`,
`asan`). CTest runs the 68 tests of [src/test_candledb.c](src/test_candledb.c)
as built, under a page-cache audit (label `audit`) and with 16- and 32-page
caches that expose a leaked pin (label `lowmem`), and
[tests/cxx_api.cpp](tests/cxx_api.cpp) reads the header as the C++23
applications do. CI runs `test` and `asan` on Windows and Ubuntu for every push
and pull request. [docs/testing.md](docs/testing.md) says what each pass
catches.

---

## Performance

100k records of 64 B each (single-process, warm cache, 32 MB cache pool):

| Platform                | Ingest        | Scan (warm)   | Pages used |
|-------------------------|---------------|---------------|------------|
| Windows MSVC AVX2       | ~2.0 M rec/s  | ~80 M rec/s   | 149        |
| WSL GCC AVX2 (`/mnt/c`) | ~530 K rec/s  | ~38 M rec/s   | 149        |

`candledb_max_time` is a single cached page read once the per-symbol root
page is warm. Sorted ingest takes a tail-append fast path that skips the
skip-list descent entirely — on this benchmark that is 406k page pins
instead of 1.98M.

---

## Status

All of the above is implemented and covered by the test suite. Known gaps
(read-ahead, snapshot isolation, compaction, direct I/O) are listed in
[docs/design.md](docs/design.md). Note in particular that
`CANDLEDB_SCAN_NONBLOCKING` gives read-committed scans, not snapshots.

**Crash safety is not yet complete.** A commit publishes atomically via the
meta flip, but the flush that precedes the flip writes modified *pre-existing*
pages in place, so a crash or I/O error mid-commit can publish part of a batch
and leave a file that `candledb_verify` reports as damaged
([docs/design.md](docs/design.md#where-this-is-not-yet-true) has the
details). Closing this needs an undo log and therefore a format change; it is
the top item in [docs/testing.md](docs/testing.md) §6. Until then, treat
libcandledb as a store whose system of record is upstream (the exchange, the
vendor file) and use the transactional ingest cursor
(`candledb_batch_put_meta`) to resume after a restart.

---

## Documentation

- [docs/api.md](docs/api.md) - every function, the return codes and flags, and
  the semantics worth knowing before the first call.
- [docs/design.md](docs/design.md) - the file layout, on-disk structures,
  algorithms, transactions, page cache, locking, limits and known gaps.
- [docs/testing.md](docs/testing.md) - how the engine is tested and what is
  planned.
- [AGENTS.md](AGENTS.md) - rules for contributors and coding agents.

## Licence

MIT; see [LICENSE](LICENSE).
