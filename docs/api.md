# libcandledb API

The public calls, grouped by what they are for. The comment above each declaration in
[include/candledb.h](../include/candledb.h), and in [include/candledb_os.h](../include/candledb_os.h) for the
operating system's host, is its contract, beside its exact signature; how the calls work inside is in
[design.md](design.md). The types they share - `dd_status`, `dd_error`, `dd_string`, views and slices,
`dd_allocator`, `dd_file_reader` and `dd_file_writer` - are dd.h's ([include/dd.h](../include/dd.h)).

## The calls

- **The host:** a `cdb_host` is the table the caller fills: `open`, `close`, `lock`, `unlock`, `publish`, `os_error`
  and `sleep_ms`, and their `ctx`; `publish` and `os_error` may be null. `open` fills a `cdb_file` - a reader, a writer
  and the host's handle - in a `cdb_open_mode`: `CDB_OPEN_READ`, `CDB_OPEN_WRITE` or `CDB_OPEN_STAGE`.
- **The operating system's host**, the `candledb_os` target: `cdb_os_host` makes a `cdb_host` over a `cdb_os`, whose
  allocator gives each open file its state; `cdb_os_remove` removes a file.
- **The store:** `cdb_db_size`, `cdb_db_init`, `cdb_db_create`, `cdb_db_close` and `cdb_db_destroy`, over a
  `cdb_config` (its host, path, cache pages and `readonly`); `cdb_version` and `cdb_format_version`;
  `cdb_db_last_error`, the last failure as a `cdb_diagnostic`, with its page and the system's code.
- **Lookups:** `cdb_get` for an exact `(symbol, time, seq)`; `cdb_get_le`, as of a time, the latest record at or
  before it; `cdb_get_ge`, the earliest at or after it. Each copies the value into the caller's slice, and the key and
  length into a `cdb_found`.
- **Fixed-width symbols:** `cdb_symbol_define` gives a symbol one record size before it has records;
  `cdb_read_range` copies a range's values out as one packed array.
- **Batches:** `cdb_batch_size`, `cdb_batch_init`, `cdb_batch_create` and `cdb_batch_destroy`, over a
  `cdb_batch_config`; `cdb_batch_put`, `cdb_batch_del` and `cdb_batch_put_meta` queue; `cdb_batch_count` counts the
  puts and deletes; `cdb_batch_clear` empties a batch and keeps its growth, and `cdb_batch_free` gives the growth back.
- **Writes:** `cdb_write` commits a batch in one transaction; `cdb_sync` flushes; `cdb_get_meta` reads a metadata
  key back.
- **Scans:** `cdb_iter_size`, `cdb_iter_init` and `cdb_iter_create` start a `cdb_scan`; `cdb_iter_next` gives one
  `cdb_record`, and `cdb_iter_next_batch` fills a `cdb_record_slice`; `cdb_iter_seek` moves a single-symbol scan;
  `cdb_iter_status` says why a scan stopped; `cdb_iter_close` and `cdb_iter_destroy` end it.
- **Polling:** `cdb_max_time`, `cdb_min_time` and `cdb_count`, or all three with the leaf count and record size in
  the `cdb_symbol_info` of `cdb_symbol_info_get`; `cdb_max_times` for a watchlist under one lock; `cdb_txn_id`, the
  commit counter, and `cdb_wait_for_txn`, which waits for it to move; `cdb_list_symbols`; `cdb_prefetch`, which warms
  the cache for a range.
- **Retention and copies:** `cdb_truncate_before`, `cdb_delete_range` and `cdb_symbol_drop`, each one transaction;
  `cdb_backup`, which copies the committed file to a new path.
- **Integrity:** `cdb_verify` walks the whole file into a `cdb_verify_report`; `cdb_stats_get` fills a `cdb_stats`
  with this handle's counters.

## Statuses, results and flags

**Statuses** are dd.h's ([the statuses](../../dd/docs/dd-h.md#the-statuses)). Those a caller meets:

| Status | When |
| --- | --- |
| `DD_NOT_FOUND` | no such record, metadata key or symbol; a missing file, opened read-only or removed |
| `DD_EXISTS` | a key put twice, or already stored, without `CDB_PUT_OVERWRITE`; a backup's destination |
| `DD_INVALID_ARGUMENT` | a null, a reversed range, a malformed scan, a value too long or not its symbol's width |
| `DD_TOO_SMALL` | a buffer too short, with the length or count it needs written; a block too small or unaligned |
| `DD_TOO_LARGE` | a cache, batch, scan or staging path too large to size; a file offset beyond `INT64_MAX`; a path the system refuses for its length |
| `DD_LIMIT` | a budget spent: a batch's block, the metadata, the directory, the page ids, the cache (verify needs a free slot), the disk |
| `DD_ACCESS_DENIED` | a write to a read-only store; an exclusive call under this handle's blocking scan; the system |
| `DD_MALFORMED` | a page that fails its checksum or a check; a file that is not a store of this format |
| `DD_IO` | the host's read, write, flush or lock failed |
| `DD_NO_MEMORY` | an allocator refused |
| `DD_UNSUPPORTED` | a backup through a host without `publish`, or to a staged file it cannot write |
| `DD_TIMEOUT` | `cdb_wait_for_txn` saw no commit in time |
| `DD_IS_DIRECTORY` | an open of a path that names a folder, on either host |

**Results** go into the caller's memory: a value into a `dd_slice_u8`, with a `cdb_found` giving its key and length;
`cdb_read_range`'s records and `cdb_list_symbols`'s ids into the caller's slice, which counts them when it is empty. A
scan's `cdb_record`s point into the iterator's block until its next call. The store, a batch and an iterator are each
one block ([memory](../../dd/docs/memory.md#instances-one-block)): `_size` says how large, `_init` lays it out in the
caller's memory, and `_create` and `_destroy` take it from an allocator and give it back.

**Flags:** `CDB_PUT_OVERWRITE` for `cdb_batch_put`; `CDB_WRITE_NOSYNC` for `cdb_write`; `CDB_SCAN_NONBLOCKING`,
`CDB_SCAN_REVERSE` and `CDB_SCAN_MERGE` in a `cdb_scan`. `cdb_config.readonly` opens a store read-only. The limits -
`CDB_MAX_VALUE`, `CDB_MAX_RECORD_SIZE`, `CDB_MAX_META_KEY`, `CDB_META_CAPACITY` and `CDB_MIN_CACHE_PAGES` - are in the
header's first enum.

## Behaviour worth knowing

- **Keys are unique.** A put of a `(symbol, time, seq)` already stored, or put twice in one batch, fails the whole
  write with `DD_EXISTS`; `CDB_PUT_OVERWRITE` replaces instead, for corrections and idempotent replay. Events that
  share a timestamp take distinct seqs; a series unique per timestamp, such as bars, uses 0.
- **A batch applies in key order.** `cdb_write` sorts the entries by `(symbol, time, seq)`, metadata after the data,
  and entries on one key apply in the order added, so the last overwrite wins. Deleting a key that is not there is not
  an error. `cdb_write` does not clear the batch: call `cdb_batch_clear` before reusing it.
- **A batch's memory:** with no allocator in its config, a batch holds what its block holds and refuses more with
  `DD_LIMIT`; with one, it grows through it. The batch calls take no `dd_error`: their status is the whole answer.
- **Values are copied or borrowed.** A lookup copies into the caller's buffer, and `DD_TOO_SMALL` gives the length it
  needs. A scan's record points into the iterator's block until the next call on it.
- **A blocking scan holds the shared lock** until `cdb_iter_close`, so writers wait for it, and an exclusive call on
  the same handle (a write, `cdb_sync`, a retention call) fails with `DD_ACCESS_DENIED` rather than wait on itself;
  reads on that handle share the lock. `CDB_SCAN_NONBLOCKING` drops it between chunks: read-committed, not a stable
  view ([scans](design.md#scans)).
- **A scan that cannot start fails; one that cannot go on stops.** `cdb_iter_init` refuses a reversed range, a scan
  without `CDB_SCAN_MERGE` that does not list one symbol, and `CDB_SCAN_REVERSE` with `CDB_SCAN_MERGE`; it fails for
  a block too small, or when the lock or the meta pages fail. A page that fails after that stops the walk: when
  `cdb_iter_next` returns false, `cdb_iter_status` says whether the range ended (`DD_OK`) or what failed. An empty
  range, or a symbol never written, is an iterator that yields nothing. A merged scan does not filter duplicate
  symbols.
- **A seek is clamped to the range.** `cdb_iter_seek` on a single-symbol scan before `time_lo` in a forward scan resumes
  at `(time_lo, 0)`, and past `time_hi` in a reverse scan at `(time_hi, UINT32_MAX)`, so no record outside the range is
  yielded; a target past the far end yields nothing, with `cdb_iter_status` `DD_OK`. A merged scan does not seek.
- **Open** loads the file under the shared lock when read-only, the exclusive one when writable, and keeps no lock.
  A writable open formats a missing or empty file, or one an interrupted format left; any other file it does not
  recognise is `DD_MALFORMED` and unchanged, as is a file shorter than its committed extent. Open is not a full check:
  `cdb_verify` is.
- **Every read rereads the meta pages.** Each call takes the shared lock and reads both meta pages from the file, so
  it sees the latest commit; the polling calls then read the directory and the symbol's root page through the cache,
  and `cdb_txn_id` reads nothing more.
- **`cdb_wait_for_txn`** polls with a backoff through the host's `sleep_ms`; its timeout counts the sleeps it asked
  for, not the time that passed.
- **`cdb_prefetch` is a hint:** a page it cannot read ends it, and it still returns `DD_OK`.
- **`cdb_backup`** copies the committed pages under the shared lock into a file staged beside the destination,
  flushes it, releases the lock, and publishes it only at a new path: `DD_EXISTS`, with nothing changed, when anything
  is there, the source included. It neither verifies nor repairs the source. A host without `publish` has no backups;
  one with it opens `CDB_OPEN_STAGE` as a private file, publishes without replacing, and removes leftover staging in
  `close` ([the host](design.md#the-host)).
- **A synced commit is all or nothing.** A failure before it starts, such as a duplicate key, a wrong width or a full
  cache, leaves the committed state unchanged. After a crash or I/O failure during it, the store holds the commit before
  or this one, whole, with the ingest cursor to match: reread the cursor and resume from it
  ([what a reader may see](design.md#durability-and-crash-safety)). `CDB_WRITE_NOSYNC` gives that up until a `cdb_sync`:
  an interruption can then lose commits or damage the file.
- **Close every iterator before its store:** an iterator borrows the `cdb_db`, a blocking one holds its lock, and
  closing the store does not look for them.
- **One thread at a time** on a `cdb_db`; any number of handles, in one process or several, share a file through the
  host's lock ([threads](design.md#threads)).

## Where this lives

- [include/candledb.h](../include/candledb.h): every call's contract, and the constants, flags and types.
- [include/candledb_os.h](../include/candledb_os.h): `cdb_os`, `cdb_os_host` and `cdb_os_remove`.
- [src/candledb.c](../src/candledb.c): each public call checks its arguments and runs a static worker, such as
  `batch_write` for `cdb_write`, `iter_start` for a scan and `backup`; `note` records a failure, and `finish` copies it
  into the caller's `dd_error`. `file_lock` refuses an exclusive call under a blocking scan, and `write_begin` a write
  to a read-only store.
- [src/cdb_os_win.c](../src/cdb_os_win.c) and [src/cdb_os_posix.c](../src/cdb_os_posix.c): the operating system's
  host; `os_status` maps the system's errors to statuses.
