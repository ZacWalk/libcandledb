/* candledb.h - libcandledb: an embeddable, append-dominant time-series store for market data.
   SPDX-License-Identifier: MIT

   A record's key is (symbol, time, seq): one skip list of leaf pages per symbol, the records of a leaf sorted by
   (time, seq). seq tells apart events that share a timestamp - several fills under one exchange nanosecond - and is 0
   for series that are unique per timestamp, such as bars. The file is 64 KB pages read through a page cache (no
   mmap), with double-buffered, checksummed meta pages; docs/design.md has the whole design.

   The library makes no system call and calls no allocator of its own. It reaches the file system through a cdb_host
   the caller fills - candledb_os.h fills one from the operating system - and takes memory only from the blocks and the
   dd_allocator the caller passes.

   Concurrency. A cdb_db is used by one thread at a time; give each thread its own, or serialise. Any number of them,
   in one process or several, may share a file: readers take the host's shared lock, writers its exclusive one. A
   blocking scan holds the shared lock for the iterator's life, so writers wait for it; CDB_SCAN_NONBLOCKING drops the
   lock between chunks instead. The file is little-endian, and the library runs only on little-endian processors:
   cdb_db_init refuses another.

   Crash safety. A synced commit is all or nothing: a crash or I/O error during it leaves the commit before or this one,
   whole. An undo journal at the end of the file puts back the pages it changed in place. CDB_WRITE_NOSYNC gives that up
   (docs/design.md, "Durability and crash safety").

   Errors. A fallible call returns a dd_status and, when it fails, fills the dd_error it was given (which may be null)
   with the status and words; where a page or the system's error code is involved, cdb_db_last_error says which. */

#ifndef CANDLEDB_H
#define CANDLEDB_H

#include "dd.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ---- Constants ---------------------------------------------------------------------------------------------- */

enum
{
	CDB_PAGE_SIZE = 65536,       /* every page of the file */
	CDB_MAX_LEVEL = 16,          /* skip-list levels */
	CDB_MAX_VALUE = 65000,       /* the longest value a record holds */
	CDB_META_CAPACITY = 4096,    /* bytes of user metadata, encoded, in the meta page */
	CDB_MAX_META_KEY = 255,      /* the longest user-metadata key */
	CDB_MAX_RECORD_SIZE = 16355, /* the largest record a fixed-width symbol declares: a leaf still holds 4 */
	CDB_MIN_CACHE_PAGES = 16,    /* the least cache a store has */
	CDB_FORMAT_VERSION = 7,      /* the file format; a file of another format is not opened */
	CDB_VERSION = 800            /* the library: MAJOR * 10000 + MINOR * 100 + PATCH */
};

/* The file's reserved pages: the two meta pages, then the symbol directory. */
enum
{
	CDB_META_A_PAGE = 0,
	CDB_META_B_PAGE = 1,
	CDB_SYMDIR_START = 2,
	CDB_SYMDIR_PAGES = 16,
	CDB_RESERVED_PAGES = 18
};

/* The first eight bytes of a database file: the ASCII "SPIKEDB" and, in the low byte, the format version. Another
   value would make every existing file unreadable. */
static const uint64_t CDB_MAGIC = UINT64_C(0x5350494B45444207);

/* No page. */
static const uint32_t CDB_INVALID_PAGE = UINT32_C(0xFFFFFFFF);

/* cdb_batch_put's flags. */
enum
{
	CDB_PUT_OVERWRITE = 1 /* replace an existing record instead of failing */
};

/* cdb_write's flags. */
enum
{
	CDB_WRITE_NOSYNC = 1 /* no journal and no flush; an interruption can lose commits or damage the file */
};

/* A scan's flags. */
enum
{
	CDB_SCAN_NONBLOCKING = 1, /* release the reader lock between chunks: read-committed, not a stable view */
	CDB_SCAN_REVERSE = 2,     /* newest to oldest; single-symbol scans only */
	CDB_SCAN_MERGE = 4        /* one stream of every listed symbol, in (time, seq, symbol) order */
};

/* ---- The host: the file system the store reaches through ------------------------------------------------------ */

typedef enum cdb_open_mode
{
	CDB_OPEN_READ = 0,  /* an existing file, read only: DD_NOT_FOUND when it is missing */
	CDB_OPEN_WRITE = 1, /* read and write; created empty when missing */
	CDB_OPEN_STAGE = 2  /* an empty private staging file beside path; the destination is not opened or changed */
} cdb_open_mode;

/* A file as the host's open filled it in. reader reads by position, short only at the end of the file; its size
   returns UINT64_MAX on failure. writer writes by position, growing the file; its flush makes writes durable and
   may be null only when no flush is needed (e.g. an in-memory host). The store never calls its resize, which may be
   null. A read-only file has a writer of nulls. handle is the host's own, passed back to its calls below. */
typedef struct cdb_file
{
	dd_file_reader reader;
	dd_file_writer writer;
	void* handle;
} cdb_file;

/* What the store needs of the system, filled by the caller: candledb_os.h fills it from the operating system, and a
   test from memory. Every function is required unless it says otherwise. ctx is passed to each and must outlive every
   store and iterator that uses the table. No function may throw. */
typedef struct cdb_host
{
	/* Opens path, UTF-8, in mode, filling *out, which close is later given back. */
	dd_status (*open)(void* ctx, dd_string path, cdb_open_mode mode, cdb_file* out, dd_error* error);
	/* Closes what open filled in; releases any lock still held on it and removes any remaining staging name. */
	void (*close)(void* ctx, cdb_file* file);
	/* Takes the store's lock on file - shared for readers, exclusive for the writer - waiting until it is held. Every
	   handle on one file, in this process or another, contends for the same lock. */
	dd_status (*lock)(void* ctx, const cdb_file* file, bool exclusive);
	/* Releases what lock took. */
	void (*unlock)(void* ctx, const cdb_file* file);
	/* Atomically publishes a completed CDB_OPEN_STAGE file at path if no entry exists there; DD_EXISTS otherwise.
	   May be null if the host does not offer backups; in that case open need not implement CDB_OPEN_STAGE. */
	dd_status (*publish)(void* ctx, const cdb_file* staged, dd_string path, dd_error* error);
	/* The system's code for the last failure on file - errno, GetLastError() - or 0. May be null. */
	uint32_t (*os_error)(void* ctx, const cdb_file* file);
	/* Waits about ms milliseconds. */
	void (*sleep_ms)(void* ctx, uint32_t ms);
	void* ctx;
} cdb_host;

/* ---- Diagnostics -------------------------------------------------------------------------------------------- */

/* A failure in detail: its status and words, and where the file and the system were involved, which page and the
   system's code. */
typedef struct cdb_diagnostic
{
	dd_error error;
	uint32_t page;     /* the page involved, or CDB_INVALID_PAGE */
	uint32_t os_error; /* the host's os_error for it, or 0 */
} cdb_diagnostic;

/* ---- The store ---------------------------------------------------------------------------------------------- */

typedef struct cdb_db cdb_db;

/* What a store opens. */
typedef struct cdb_config
{
	cdb_host host;        /* copied; its ctx must outlive the store */
	dd_string path;       /* the file, UTF-8; read during the call */
	uint32_t cache_pages; /* the page cache, in 64 KB pages; fewer than CDB_MIN_CACHE_PAGES is raised to it */
	bool readonly;        /* the file must exist, and every write is refused with DD_ACCESS_DENIED */
} cdb_config;

/* The bytes a store's block needs: the handle, its page cache and two pages of its own. */
size_t cdb_db_size(const cdb_config* config);

/* Opens config's file as a store in block - at least cdb_db_size bytes, aligned to 8 - which must outlive it. A
   missing or empty file, or a recognized interrupted initial format, is formatted unless readonly. The selected
   meta page's committed extent must fit in the file. Unrecognized files return DD_MALFORMED and are not changed.
   Open is not a full integrity check; see cdb_verify. A missing file opened readonly is DD_NOT_FOUND.
   DD_TOO_SMALL when the block is too small; DD_UNSUPPORTED on a big-endian processor. On failure nothing is held and
   *out is untouched. */
dd_status cdb_db_init(dd_slice_u8 block, const cdb_config* config, cdb_db** out, dd_error* error);

/* As cdb_db_init, in one block from alloc. */
dd_status cdb_db_create(const cdb_config* config, const dd_allocator* alloc, cdb_db** out, dd_error* error);

/* Closes the store's file, rolling back any transaction in flight; the block is the caller's again. Close every
   iterator first: an iterator borrows its store and holds a lock, and the store does not track them. Null is
   ignored. */
void cdb_db_close(cdb_db* db);

/* Closes a store cdb_db_create made and gives its block back to alloc. Null is ignored. */
void cdb_db_destroy(cdb_db* db, const dd_allocator* alloc);

/* The library's version and the format it reads and writes: CDB_VERSION and CDB_FORMAT_VERSION as this build has
   them. */
uint32_t cdb_version(void);
uint32_t cdb_format_version(void);

/* The most recent failure of a call on db: its words, and the page and system code where there were ones. */
void cdb_db_last_error(const cdb_db* db, cdb_diagnostic* out);

/* ---- Point lookups ------------------------------------------------------------------------------------------ */

/* Where a lookup's record goes: its value copied into value, and the key it found. */
typedef struct cdb_found
{
	uint64_t time;
	uint32_t seq;
	size_t len; /* the value's length; when the call answers DD_TOO_SMALL, the length it needs */
} cdb_found;

/* The record at exactly (symbol, time, seq): its value into value, which needs at most CDB_MAX_VALUE bytes, and its
   key and length into *out. DD_NOT_FOUND when there is none; DD_TOO_SMALL, with out->len the length it needs and
   value untouched, when value is shorter. */
dd_status cdb_get(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, dd_slice_u8 value, cdb_found* out,
                  dd_error* error);

/* As-of: the latest record at or before time - the highest seq at that time - which is the point-in-time read that
   keeps lookahead out of a backtest. As cdb_get otherwise. */
dd_status cdb_get_le(cdb_db* db, uint64_t symbol, uint64_t time, dd_slice_u8 value, cdb_found* out, dd_error* error);

/* The earliest record at or after time - the lowest seq at that time. As cdb_get otherwise. */
dd_status cdb_get_ge(cdb_db* db, uint64_t symbol, uint64_t time, dd_slice_u8 value, cdb_found* out, dd_error* error);

/* ---- Fixed-width symbols ------------------------------------------------------------------------------------ */

/* Declares that every value of symbol is record_size bytes - a tick, a bar - which gives its leaves a columnar layout
   (times | seqs | payloads) with no slot directory: 10 to 25% more records a page, and one copy a leaf on
   cdb_read_range. Only before the symbol has records; declaring the same size again is harmless, and another size is
   DD_INVALID_ARGUMENT, as is a record_size of 0 or above CDB_MAX_RECORD_SIZE. Once declared, a value of another length
   is refused. */
dd_status cdb_symbol_define(cdb_db* db, uint64_t symbol, uint32_t record_size, dd_error* error);

/* The values of a fixed-width symbol in [time_lo, time_hi], every seq, copied into out as one packed array of
   record_size-byte records, and their number into *count. An empty out counts them. DD_TOO_SMALL, with *count the
   number in range and out untouched, when out cannot hold them all; DD_INVALID_ARGUMENT for a variable-width symbol
   or a reversed range. */
dd_status cdb_read_range(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, dd_slice_u8 out,
                         size_t* count, dd_error* error);

/* ---- Batches ------------------------------------------------------------------------------------------------ */

/* Puts, overwrites and deletes, and user metadata, committed by cdb_write in one transaction: all or nothing. Records
   may be added in any order: the write sorts them by (symbol, time, seq), and entries touching one key apply in the
   order they were added. Within a batch every key must be unique unless CDB_PUT_OVERWRITE is used, or the write fails
   whole with DD_EXISTS. A batch is an instance that grows: within its block's budget, then through its config's
   allocator. cdb_write does not clear it. */
typedef struct cdb_batch cdb_batch;

typedef struct cdb_batch_config
{
	const dd_allocator* alloc; /* where it grows past its block's budget; null: it does not, and an add past the
	                              budget is DD_LIMIT. Must outlive the batch. */
	uint32_t records;          /* puts, deletes and metadata entries the block holds; 0: 64 */
	uint32_t bytes;            /* value and key bytes the block holds; 0: 4096 */
} cdb_batch_config;

/* The bytes a batch's block needs. */
size_t cdb_batch_size(const cdb_batch_config* config);

/* An empty batch in block - at least cdb_batch_size bytes, aligned to 8 - which must outlive it. DD_TOO_SMALL when it
   is too small. */
dd_status cdb_batch_init(dd_slice_u8 block, const cdb_batch_config* config, cdb_batch** out);

/* An empty batch in one block from alloc. */
dd_status cdb_batch_create(const cdb_batch_config* config, const dd_allocator* alloc, cdb_batch** out);

/* Empties the batch, keeping what it has grown into for the next. */
void cdb_batch_clear(cdb_batch* batch);

/* Empties the batch and gives back what it grew into through its config's allocator. */
void cdb_batch_free(cdb_batch* batch);

/* Frees a batch cdb_batch_create made and gives its block back to alloc. Null is ignored. */
void cdb_batch_destroy(cdb_batch* batch, const dd_allocator* alloc);

/* The puts and deletes queued, not counting metadata. */
size_t cdb_batch_count(const cdb_batch* batch);

/* Queues a put of (symbol, time, seq) with value, copied, of at most CDB_MAX_VALUE bytes. flags: CDB_PUT_OVERWRITE
   replaces an existing record instead of failing the write - for restatements, busted trades and idempotent
   replay into a known-good store. */
dd_status cdb_batch_put(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, dd_view_u8 value,
                        uint32_t flags);

/* Queues a delete; deleting a key that is not there is not an error. */
dd_status cdb_batch_del(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq);

/* Queues user metadata - the ingest position: an exchange sequence, a Kafka offset - written in the same transaction
   as the data, so after an interrupted commit it matches the records the store holds, unless CDB_WRITE_NOSYNC was used.
   key is 1 to CDB_MAX_META_KEY bytes; value replaces the key's, and an empty value erases it. The encoded set must fit
   CDB_META_CAPACITY bytes, which cdb_write enforces with DD_LIMIT. */
dd_status cdb_batch_put_meta(cdb_batch* batch, dd_string key, dd_view_u8 value);

/* Commits batch under the exclusive lock. A pre-commit rejection (e.g. duplicate key, wrong fixed width or an
   exhausted cache) leaves the committed state unchanged. After a crash or I/O failure during the commit the store holds
   the commit before or this one, whole; when the call failed, cdb_txn_id says which. With CDB_WRITE_NOSYNC, an
   interruption before the next cdb_sync can lose commits or damage the file.
   A batch with nothing in it is DD_OK and writes nothing. */
dd_status cdb_write(cdb_db* db, cdb_batch* batch, uint32_t flags, dd_error* error);

/* Flushes completed writes under the exclusive lock. Repairs nothing. */
dd_status cdb_sync(cdb_db* db, dd_error* error);

/* A key cdb_batch_put_meta wrote: its value into value and its length into *len. DD_NOT_FOUND when absent;
   DD_TOO_SMALL, with *len the length it needs and value untouched, when value is shorter. */
dd_status cdb_get_meta(cdb_db* db, dd_string key, dd_slice_u8 value, size_t* len, dd_error* error);

/* ---- Scans -------------------------------------------------------------------------------------------------- */

/* What a scan reads: the records of its symbols in [time_lo, time_hi], both ends included, every seq. Without
   CDB_SCAN_MERGE it lists exactly one symbol, and yields (time, seq) order, reversed by CDB_SCAN_REVERSE. With it, the
   records of every listed symbol come as one stream in (time, seq, symbol) order - a backtest's replay - which never
   moves backwards: after a commit seen mid-scan, every cursor resumes from the last key the merge gave. Duplicate
   symbols are not filtered. */
typedef struct cdb_scan
{
	dd_view_u64 symbols; /* read during the call: the iterator keeps a copy */
	uint64_t time_lo;
	uint64_t time_hi;
	uint32_t flags;
} cdb_scan;

/* One record as a scan gives it. value lies in the iterator's buffer and is valid until the next call on it. */
typedef struct cdb_record
{
	uint64_t symbol;
	uint64_t time;
	dd_view_u8 value;
	uint32_t seq;
} cdb_record;

typedef struct cdb_record_slice
{
	cdb_record* p;
	size_t len;
} cdb_record_slice;

typedef struct cdb_iter cdb_iter;

/* The bytes an iterator's block needs for scan: its chunk buffer and, merging, a cursor a symbol. 0 for a null scan
   or one whose size does not fit a size_t. */
size_t cdb_iter_size(const cdb_scan* scan);

/* Starts scan on db in block - at least cdb_iter_size bytes, aligned to 8 - which must outlive it. The iterator
   borrows db and must be closed before it. A range with nothing in it, or a symbol never written, is an iterator
   that yields nothing. DD_INVALID_ARGUMENT for a reversed range (time_lo > time_hi: CDB_SCAN_REVERSE reverses the
   walk, not the arguments), for a scan without CDB_SCAN_MERGE that does not list one symbol, or for
   CDB_SCAN_REVERSE with CDB_SCAN_MERGE; DD_TOO_SMALL for too small or misaligned a block; DD_TOO_LARGE when
   cdb_iter_size answers 0; and the lock's or the meta pages' failure. A page that fails while the scan finds its
   start stops the walk as a later failure does: cdb_iter_next yields nothing and cdb_iter_status says why. Without
   CDB_SCAN_NONBLOCKING the shared lock is held until cdb_iter_close: a long blocking scan stalls other writers and
   prevents exclusive operations on db (DD_ACCESS_DENIED). With it, the scan reads a chunk at a time and drops the
   lock between: read-committed, never repeating a record, seeing what is committed ahead of it and not what lands
   behind it; once the range is done it stays done. */
dd_status cdb_iter_init(dd_slice_u8 block, cdb_db* db, const cdb_scan* scan, cdb_iter** out, dd_error* error);

/* As cdb_iter_init, in one block from alloc. */
dd_status cdb_iter_create(cdb_db* db, const cdb_scan* scan, const dd_allocator* alloc, cdb_iter** out, dd_error* error);

/* The next record into *out; false at the end of the range, or when the walk failed: cdb_iter_status says which. */
bool cdb_iter_next(cdb_iter* it, cdb_record* out);

/* Fills out with up to out.len records and returns how many; 0 at the end (or a failure, as cdb_iter_next). A short
   count only means the chunk ran out: call again until it returns 0. The values stay valid until the next call. */
size_t cdb_iter_next_batch(cdb_iter* it, cdb_record_slice out);

/* Moves a single-symbol iterator to (time, seq), resuming there in its direction and dropping what it buffered. A target
   before the range's start in that direction resumes at the start instead - (time_lo, 0) going forward, and
   (time_hi, UINT32_MAX) in reverse - so the walk never yields a record outside [time_lo, time_hi]; a target past the far
   end yields nothing. It starts a new walk, so it clears the iterator's status, including a failure the last walk ended
   with; a seek that fails (the lock, or a page as the walk finds its start) leaves the new walk ended, with
   cdb_iter_status saying why. DD_INVALID_ARGUMENT for a merged scan, which is left as it was. */
dd_status cdb_iter_seek(cdb_iter* it, uint64_t time, uint32_t seq, dd_error* error);

/* Why the walk stopped: DD_OK while the range is unfinished or really ended; otherwise the page that failed its
   checksum (DD_MALFORMED), the I/O or lock failure (DD_IO) - the records before it were delivered, none after.
   out, which may be null, gets the detail. */
dd_status cdb_iter_status(const cdb_iter* it, cdb_diagnostic* out);

/* Releases the iterator's lock; its block is the caller's again. Null is ignored. */
void cdb_iter_close(cdb_iter* it);

/* Closes an iterator cdb_iter_create made and gives its block back to alloc. Null is ignored. */
void cdb_iter_destroy(cdb_iter* it, const dd_allocator* alloc);

/* ---- Polling ------------------------------------------------------------------------------------------------ */

/* The latest time of symbol, its earliest, and its record count. Each call takes the shared lock, rereads both meta
   pages from the file, and reads the directory and the symbol's root page through the cache. max and min answer
   DD_NOT_FOUND for a symbol with no records; count answers 0 for one never written. Each writes 0 to *out on
   failure. */
dd_status cdb_max_time(cdb_db* db, uint64_t symbol, uint64_t* out, dd_error* error);
dd_status cdb_min_time(cdb_db* db, uint64_t symbol, uint64_t* out, dd_error* error);
dd_status cdb_count(cdb_db* db, uint64_t symbol, uint64_t* out, dd_error* error);

/* All of the above in one call, from one read of the symbol's root page. record_count 0 means the symbol exists and
   is empty; DD_NOT_FOUND means it was never written. *out is zeroed on failure. */
typedef struct cdb_symbol_info
{
	uint64_t min_time; /* 0 when empty */
	uint64_t max_time; /* 0 when empty */
	uint64_t record_count;
	uint64_t leaf_count;
	uint32_t record_size; /* 0: variable-width */
} cdb_symbol_info;

dd_status cdb_symbol_info_get(cdb_db* db, uint64_t symbol, cdb_symbol_info* out, dd_error* error);

/* The latest time of each of symbols into times, which is as long, under one lock; 0 for a symbol absent or empty. */
dd_status cdb_max_times(cdb_db* db, dd_view_u64 symbols, dd_slice_u64 times, dd_error* error);

/* The commit counter: a poller that keeps it skips all work while nothing has committed. It rereads both meta pages
   and nothing more. */
dd_status cdb_txn_id(cdb_db* db, uint64_t* out, dd_error* error);

/* The symbols in the file into out, and their number into *count. DD_TOO_SMALL, with *count set and out untouched,
   when out is shorter; an empty out counts them. */
dd_status cdb_list_symbols(cdb_db* db, dd_slice_u64 out, size_t* count, dd_error* error);

/* Waits until the commit counter differs from last_seen, writing it to *out, or until about timeout_ms have passed
   (0 polls once): DD_TIMEOUT then, with *out the counter as it stands. An adaptive backoff through the host's
   sleep_ms, not a system wait. */
dd_status cdb_wait_for_txn(cdb_db* db, uint64_t last_seen, uint32_t timeout_ms, uint64_t* out, dd_error* error);

/* Warms the cache for symbol's [time_lo, time_hi], stopping once it has touched as much as the cache holds. A hint:
   a page it cannot read ends it, and it still returns DD_OK, with the failure in cdb_db_last_error. Only a bad
   argument or the lock's or the meta pages' failure is returned. */
dd_status cdb_prefetch(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, dd_error* error);

/* ---- Retention, corrections and copies ---------------------------------------------------------------------- */

/* Drops, in one transaction, every record of symbol before time_exclusive: whole leaves below the cutoff are freed,
   and the leaf that straddles it is cut. */
dd_status cdb_truncate_before(cdb_db* db, uint64_t symbol, uint64_t time_exclusive, dd_error* error);

/* Drops, in one transaction, every record of symbol in [time_lo, time_hi], every seq; emptied leaves are freed. */
dd_status cdb_delete_range(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, dd_error* error);

/* Removes symbol entirely - records, leaves, index nodes and its directory entry - in one transaction. DD_NOT_FOUND
   when it was never written. */
dd_status cdb_symbol_drop(cdb_db* db, uint64_t symbol, dd_error* error);

/* Copies the committed file image under the shared lock and publishes it at a new UTF-8 path after flushing the
   staged copy. DD_EXISTS if the destination already exists, including the source itself; it is never replaced.
   DD_UNSUPPORTED if the host does not support publishing. This does not verify or repair the source. */
dd_status cdb_backup(cdb_db* db, dd_string path, dd_error* error);

/* ---- Integrity and statistics ------------------------------------------------------------------------------- */

/* What cdb_verify found walking the whole file - every symbol's directory slot, leaf chain, ordering, value extents
   (in range and not overlapping), counters, the index in step with the leaf chain, and the free list - and that every
   data page has exactly one owner. */
typedef struct cdb_verify_report
{
	uint64_t symbols;
	uint64_t leaves;
	uint64_t records;
	uint64_t free_pages;
	uint64_t errors;
	char first_error[192]; /* the first problem, NUL-terminated; empty when there is none */
} cdb_verify_report;

/* Checks the file is sound, writing *out: DD_OK when it is, DD_MALFORMED when errors is not 0, and DD_LIMIT when pinned
   or dirty cache slots leave none free to map the file's pages - it never passes unchecked. Ordinary reads already
   refuse a page that fails its checksum; this answers "is the file trustworthy?" before a training run or an archive. */
dd_status cdb_verify(cdb_db* db, cdb_verify_report* out, dd_error* error);

/* Counters for diagnostics, as this handle sees them, unsynchronised. */
typedef struct cdb_stats
{
	uint64_t total_pages;
	uint64_t free_pages;
	uint64_t txn_id;
	uint64_t cache_hits;
	uint64_t cache_misses;
	uint64_t cache_spills; /* dirty pages written early, mid-transaction, to free the cache */
	uint64_t symbol_count;
	uint32_t cache_capacity;
	uint32_t cache_used;
} cdb_stats;

void cdb_stats_get(cdb_db* db, cdb_stats* out);

#ifdef __cplusplus
}
#endif

#endif
