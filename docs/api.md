# libcandledb API

Every public function, grouped by what it is for. The doc comment above each
declaration in [src/candledb.h](../src/candledb.h) is its contract; how the
calls work inside is in [design.md](design.md).

## Functions

```c
/* open / close */
CandleDB_Status candledb_open (CandleDB** out, const char* path,
                               uint32_t cache_pages_64k, uint32_t flags);
/* extensible form: struct_size = sizeof(CandleDB_Options), the rest zeroed */
CandleDB_Status candledb_open_ex(CandleDB** out, const char* path,
                                 const CandleDB_Options* opts);
void            candledb_close(CandleDB* db);
/* MAJOR*10000 + MINOR*100 + PATCH, and the on-disk format version (7) */
uint32_t        candledb_version       (void);
uint32_t        candledb_format_version(void);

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

## Return codes and flags

**Return codes:** `CANDLEDB_OK` (0), `CANDLEDB_NOT_FOUND` (-1),
`CANDLEDB_ERROR` (-2), `CANDLEDB_FULL` (-3), `CANDLEDB_CORRUPT` (-4),
`CANDLEDB_INVAL` (-5).

**Open flags:** `CANDLEDB_OPEN_READONLY`.

## Semantics worth noting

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

