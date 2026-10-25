# libcandledb

[![CI](https://github.com/ZacWalk/libcandledb/actions/workflows/ci.yml/badge.svg)](https://github.com/ZacWalk/libcandledb/actions/workflows/ci.yml)

![Architecture, drawn for v5 under the former name SpikeDB](spikedb-diagram.png)

A single-file, embeddable, append-dominant time-series store for financial
market data. Composite primary key `(symbol_u64, time_u64, seq_u32)`,
sorted by `(time, seq)` within each `symbol`. Designed for one ingester
process and many concurrent reader processes (bots, training jobs,
dashboards).

> Status: pre-1.0. API stable in shape; on-disk format may still change
> until v1.0. **v7 added a per-page checksum trailer, optional fixed-width
> leaves and a wider leaf header; v6 added `seq` to the primary key. Older
> files are not readable.**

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
candledb_write(db, b);   /* atomic; either all commit or none */
candledb_batch_destroy(b);

/* "Anything new since I last looked?" — single page read, no I/O */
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
  single atomic pointer flip, so a crash never yields a half-written
  index. See the crash-safety caveat under [Status](#status): a commit
  interrupted *mid-flush* is not yet atomic.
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

```c
/* open / close */
CandleDB_Status candledb_open (CandleDB** out, const char* path,
                               uint32_t cache_pages_64k, uint32_t flags);
void            candledb_close(CandleDB* db);

/* point lookup */
CandleDB_Status candledb_get    (CandleDB* db, uint64_t symbol, uint64_t time,
                                 void** value_out, size_t* len_out);
CandleDB_Status candledb_get_seq(CandleDB* db, uint64_t symbol, uint64_t time,
                                 uint32_t seq,
                                 void** value_out, size_t* len_out);
/* as-of: latest record at or before `time`; get_ge is the mirror image */
CandleDB_Status candledb_get_le (CandleDB* db, uint64_t symbol, uint64_t time,
                                 uint64_t* time_out, uint32_t* seq_out,
                                 void** value_out, size_t* len_out);
CandleDB_Status candledb_get_ge (CandleDB* db, uint64_t symbol, uint64_t time,
                                 uint64_t* time_out, uint32_t* seq_out,
                                 void** value_out, size_t* len_out);
void            candledb_free   (void* ptr);

/* atomic batch */
CandleDB_Batch* candledb_batch_create (void);
void            candledb_batch_destroy(CandleDB_Batch* b);
void            candledb_batch_clear  (CandleDB_Batch* b);
size_t          candledb_batch_count  (const CandleDB_Batch* b);
CandleDB_Status candledb_batch_put    (CandleDB_Batch* b,
                                       uint64_t symbol, uint64_t time,
                                       const void* value, size_t len);
CandleDB_Status candledb_batch_put_seq(CandleDB_Batch* b,
                                       uint64_t symbol, uint64_t time,
                                       uint32_t seq,
                                       const void* value, size_t len);
/* CANDLEDB_PUT_OVERWRITE replaces instead of rejecting (restatements,
   busted trades, idempotent replay) */
CandleDB_Status candledb_batch_put_ex (CandleDB_Batch* b,
                                       uint64_t symbol, uint64_t time,
                                       uint32_t seq,
                                       const void* value, size_t len,
                                       uint32_t flags);
CandleDB_Status candledb_batch_del    (CandleDB_Batch* b, uint64_t symbol,
                                       uint64_t time, uint32_t seq);
/* ingest cursor, committed in the same transaction as the data */
CandleDB_Status candledb_batch_put_meta(CandleDB_Batch* b, const char* key,
                                        const void* value, size_t len);
CandleDB_Status candledb_get_meta      (CandleDB* db, const char* key,
                                        void** value_out, size_t* len_out);
CandleDB_Status candledb_write        (CandleDB* db, CandleDB_Batch* b);
/* CANDLEDB_WRITE_NOSYNC: ordered and atomic, durable to the OS not the platter */
CandleDB_Status candledb_write_ex     (CandleDB* db, CandleDB_Batch* b,
                                       uint32_t flags);

/* range scan */
CandleDB_Iter*  candledb_scan         (CandleDB* db, uint64_t symbol,
                                       uint64_t time_lo, uint64_t time_hi);
/* CANDLEDB_SCAN_NONBLOCKING: drop the reader lock between chunks so a long
   scan never stalls the ingester (read-committed instead of stable)
   CANDLEDB_SCAN_REVERSE: newest to oldest, for "the last N ticks" */
CandleDB_Iter*  candledb_scan_ex      (CandleDB* db, uint64_t symbol,
                                       uint64_t time_lo, uint64_t time_hi,
                                       uint32_t flags);
bool            candledb_iter_next    (CandleDB_Iter* it, uint64_t* time_out,
                                       const void** value_out, size_t* len_out);
bool            candledb_iter_next_seq(CandleDB_Iter* it, uint64_t* time_out,
                                       uint32_t* seq_out,
                                       const void** value_out, size_t* len_out);
/* bulk form for replay loops */
size_t          candledb_iter_next_batch(CandleDB_Iter* it,
                                         CandleDB_Rec* out, size_t max);
/* why iteration stopped: OK = end of range, else the page/I-O error */
CandleDB_Status candledb_iter_status  (const CandleDB_Iter* it);
void            candledb_iter_close   (CandleDB_Iter* it);
CandleDB_Status candledb_iter_seek    (CandleDB_Iter* it, uint64_t time,
                                       uint32_t seq);

/* merged replay: several symbols as one time-ordered stream */
CandleDB_Iter*  candledb_scan_multi     (CandleDB* db,
                                         const uint64_t* symbols, size_t count,
                                         uint64_t time_lo, uint64_t time_hi,
                                         uint32_t flags);
bool            candledb_iter_next_multi(CandleDB_Iter* it, uint64_t* symbol_out,
                                         uint64_t* time_out, uint32_t* seq_out,
                                         const void** value_out, size_t* len_out);

/* hot polling helpers (single cached page read each) */
CandleDB_Status candledb_max_time(CandleDB* db, uint64_t symbol, uint64_t* out);
CandleDB_Status candledb_min_time(CandleDB* db, uint64_t symbol, uint64_t* out);
CandleDB_Status candledb_count   (CandleDB* db, uint64_t symbol, uint64_t* out);
/* all of the above in one lock acquisition */
CandleDB_Status candledb_symbol_info(CandleDB* db, uint64_t symbol,
                                     CandleDB_SymbolInfo* out);
/* whole watchlist in one lock acquisition */
CandleDB_Status candledb_max_times  (CandleDB* db, const uint64_t* symbols,
                                     uint64_t* times_out, size_t count);
/* global change token: skip all per-symbol work when nothing committed */
CandleDB_Status candledb_txn_id     (CandleDB* db, uint64_t* out);
CandleDB_Status candledb_list_symbols(CandleDB* db, uint64_t* out, size_t cap,
                                      size_t* count_out);

/* retention and corrections */
CandleDB_Status candledb_truncate_before(CandleDB* db, uint64_t symbol,
                                         uint64_t time_exclusive);
CandleDB_Status candledb_delete_range   (CandleDB* db, uint64_t symbol,
                                         uint64_t time_lo, uint64_t time_hi);
CandleDB_Status candledb_symbol_drop    (CandleDB* db, uint64_t symbol);

/* fixed-width symbols: columnar leaves, one memcpy per leaf on read */
CandleDB_Status candledb_symbol_define(CandleDB* db, uint64_t symbol,
                                       uint32_t record_size);
CandleDB_Status candledb_read_range   (CandleDB* db, uint64_t symbol,
                                       uint64_t time_lo, uint64_t time_hi,
                                       void* dst, size_t dst_records,
                                       size_t* count_out);

/* operations */
CandleDB_Status candledb_wait_for_txn(CandleDB* db, uint64_t last_seen,
                                      uint32_t timeout_ms, uint64_t* out);
CandleDB_Status candledb_prefetch    (CandleDB* db, uint64_t symbol,
                                      uint64_t time_lo, uint64_t time_hi);
CandleDB_Status candledb_backup      (CandleDB* db, const char* dest_path);
CandleDB_Status candledb_sync        (CandleDB* db);

/* diagnostics */
const char* candledb_strerror  (CandleDB_Status status);
void        candledb_last_error(CandleDB* db, CandleDB_Error* out);
void        candledb_stats     (CandleDB* db, CandleDB_Stats* out);
/* full structural check: leaf chains, ordering, counters, index, free list */
CandleDB_Status candledb_verify (CandleDB* db, CandleDB_VerifyReport* out);
```

**Return codes:** `CANDLEDB_OK` (0), `CANDLEDB_NOT_FOUND` (-1),
`CANDLEDB_ERROR` (-2), `CANDLEDB_FULL` (-3), `CANDLEDB_CORRUPT` (-4),
`CANDLEDB_INVAL` (-5).

**Open flags:** `CANDLEDB_OPEN_READONLY`.

**Semantics worth noting:**

- `(symbol, time, seq)` is unique. Inserting the same triple twice
  is rejected with `CANDLEDB_INVAL`; the entire offending batch is rolled
  back atomically. `candledb_batch_put` / `candledb_get` imply `seq = 0`.
  Use `candledb_batch_put_ex` with `CANDLEDB_PUT_OVERWRITE` for
  corrections and for idempotent replay after an ambiguous crash.
- Deleting a key that is not present is a no-op, not an error.
- Entries in one batch that touch the same key apply in submission
  order, so with `CANDLEDB_PUT_OVERWRITE` the last one wins.
- `candledb_batch_put` accepts entries in any order. The engine sorts
  them by `(symbol, time, seq)` before applying.
- `candledb_write` does not clear the batch — call `candledb_batch_clear`
  before reusing it.
- The pointer returned in `*value_out` from `candledb_iter_next` is owned
  by the iterator and is valid only until the next `iter_next` /
  `iter_close` call. `candledb_get` returns a `malloc`'d buffer that the
  caller must release with `candledb_free`.
- `candledb_scan` holds the shared reader lock for the iterator's whole
  lifetime, so it blocks writers until closed — use it only for short
  scans. `candledb_scan_ex` with `CANDLEDB_SCAN_NONBLOCKING` releases the
  lock between chunks; the scan is then read-committed rather than a
  stable snapshot.
- An iterator that hits a page it cannot read (failed checksum, I/O
  error) stops there, so after `candledb_iter_next` returns false check
  `candledb_iter_status`: `CANDLEDB_OK` means the range really ended.
- A scan returns NULL only when it cannot start, and `candledb_last_error`
  says why: `CANDLEDB_INVAL` for a reversed range (`time_lo > time_hi`),
  refused as `read_range` and `delete_range` refuse it, otherwise the
  lock, meta page or allocation failure. A range with no records is an
  empty iterator, not NULL.
- Paths are UTF-8 on every platform. Opening an existing file that is not
  a libcandledb database (too short, or no valid meta page) returns
  `CANDLEDB_CORRUPT` and leaves it untouched; only a missing or empty file
  is formatted. `candledb_backup` refuses the database's own file.
- Maximum value length is 65000 bytes (a value must fit in a leaf with
  room for at least its own slot directory entry).
- Close every iterator before the handle it came from. An iterator
  borrows the `CandleDB*` and holds a file lock; the library does not
  track open iterators, so closing the handle first is undefined
  behavior.
- A `CandleDB*` handle is not thread-safe; use one handle per thread.
  Multiple handles and multiple processes on the same file are safe.

---

## Building

Single-file C11 implementation; the only dependencies are libc and the
OS file APIs. The build is CMake + Ninja, driven by the unmodified
[dd v0.2.3](https://github.com/ZacWalk/dd/tree/v0.2.3) runtime.
Use PowerShell 7.4+, CMake 3.24+, Ninja and an x64 MSVC or GCC toolchain:

```powershell
./dd.ps1 dep install --non-interactive
./dd.ps1 doctor --non-interactive
./dd.ps1 build          # build Release and Debug
./dd.ps1 test           # full C suite + adoption checks, Release and Debug
./dd.ps1 run            # build Release and run test_candledb
./dd.ps1 build debug --app candledb
./dd.ps1 test --app candledb   # test the library (not an executable)
./dd.ps1 check --arch AVX512 --config Debug --yes
./dd.ps1 audit --yes    # structural audit hook + full suite
./dd.ps1 asan --yes     # ASan; also UBSan with GCC
./dd.ps1 lowmem --yes   # full suite with 16- and 32-page caches
./dd.ps1 all --yes      # check, audit, lowmem and asan
./dd.ps1 all --dry-run  # inspect variants without building or running
./dd.ps1 clean both --dry-run
./dd.ps1 help
```

The same entry point runs on Linux and in WSL under `pwsh`. dd discovers
the Windows MSVC environment and toolchain; `./dd.ps1 doctor` diagnoses
missing prerequisites without installing anything. Bare `./dd.ps1` shows
help. `run` and `launch` reject the library target; `test_candledb` is the
default runnable CLI and still contains all 68 tests.

CI runs on Windows and Linux for pushes, pull requests and manual dispatch.
It validates dependency declarations, checks the toolchain, then builds/tests
Release and Debug before the audit, low-memory and sanitizer passes. Linux
installs `g++ cmake ninja-build` (dd requires G++ even for this C library).
Checkout credentials are not retained. Failure artifacts contain only build
logs and test reports, never databases; CI scopes `TEMP`, `TMP` and `TMPDIR`
to the checkout's `tmp/`.

Migration from the old driver: `-Arch` and `-Config` are now `--arch` and
`--config` on the project commands (`check`, `audit`, `asan`, `lowmem`,
`all`). They default to AVX2 and Release. AVX512 execution requires a
capable CPU; CI runs AVX2. Built-in `build` takes `debug`, `release` or
`both`; built-in `test` always runs both configurations. The legacy quick
hint is available as `--quick true` on project commands, but never skips
tests. Project commands write disposable build/test data, so unattended
execution requires `--yes`; `--dry-run` does not write it.

Native builds retain the CMake target/output names in
`build/<platform>/<configuration>/`: `candledb.lib` on MSVC,
`libcandledb.a` on GCC, and `test_candledb[.exe]`. Verification variants
use `build/<platform>/variants/<pass>-<arch>/<configuration>/`.
CTest writes scratch files beneath each build's `tmp/`; direct `dd run`
uses the repository's `tmp/`. Do not run two direct suites concurrently
in the same working directory.

`clean both --yes` removes only dd-verified normal build directories,
not variant directories, old `win-*`/`lin-*` builds, or repository scratch
files. Review `--dry-run` before cleanup.

### Adoption contract

[dd.psd1](dd.psd1) owns target/command metadata;
[CMakePresets.json](CMakePresets.json) owns native and variant presets.
There are no external dependencies; CMake retains dependency ownership.
[scripts/verify.ps1](scripts/verify.ps1) consumes dd's JSON project-command
protocol and reuses the pinned runtime's configure/build/CTest functions.
It supplies variant options through process-local preset environment
variables and uses separate dd state keys, never rewriting the manifest,
presets or standard build state. Standard presets explicitly reset variant
options, so a previous audit, AVX512 or sanitizer run cannot leak into them.

[tests/dd-adoption.ps1](tests/dd-adoption.ps1) checks the library/CLI
contract, command validation, non-mutating dry-runs and every vendored
SHA-256 (including templates). [docs/dd-upstream.json](docs/dd-upstream.json)
records the full commit behind the release tag. When updating dd, export
`dd.ps1` and `.dd/` from the reviewed tag, regenerate every fingerprint,
update the test's expected release and validate on Windows and Linux.
Keep the `-text` rules in [.gitattributes](.gitattributes): fingerprints
must also pass from a fresh checkout. Do not edit vendored code in place.

To build against the library directly, `src/candledb.c` plus `src/candledb.h`
is the whole of it — `candledb_internal.h` exists only for the test suite.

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
meta flip, but the page writes that precede the flip go to *pre-existing*
pages in place. If the process dies, or an I/O error occurs, after some of
those writes have landed and before the flip, the file can be left
internally inconsistent — `candledb_verify` will report it. The next
successful commit does not reliably repair it: it allocates from the
older meta, so it can hand out pages the lost commit had already linked
in (measured: a symbol the lost commit added ended up sharing its root
page with the next symbol written, and read that symbol's records). A
batch is not all-or-nothing under a power cut. Closing this needs an
undo/redo log and therefore a format
change; it is the top item in [docs/testing.md](docs/testing.md) §6.
Until then, treat libcandledb as a store whose system of record is upstream
(the exchange, the vendor file) and use the transactional ingest cursor
(`candledb_batch_put_meta`) to resume after a restart.
