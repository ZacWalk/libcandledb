/* cdb_test.h - what libcandledb's suites share: a file system in memory that fills a cdb_host, with fault injection,
   and helpers over the API. Test code: it may use the test runner's stdio.
   SPDX-License-Identifier: MIT */

#ifndef CDB_TEST_H
#define CDB_TEST_H

#include "candledb.h"

#include "dd_test.h"

/* The page cache of each store a test opens: 512 pages (32 MiB) unless --cache asks for fewer, so a low-memory pass
   flushes out a leaked pin, which surfaces as DD_LIMIT once the clock sweep runs out of victims. */
extern uint32_t cdb_test_cache_pages;

/* ---- A file system in memory -------------------------------------------------------------------------------- */

enum
{
	CDB_MEM_FILES = 8,
	CDB_MEM_HANDLES = 16,
	CDB_MEM_NAME = 128
};

/* Which host call a fault fails. */
typedef enum cdb_mem_op
{
	CDB_MEM_NONE = 0,
	CDB_MEM_SIZE,
	CDB_MEM_READ,
	CDB_MEM_WRITE,
	CDB_MEM_FLUSH,
	CDB_MEM_LOCK,
	CDB_MEM_PUBLISH
} cdb_mem_op;

typedef struct cdb_mem_file
{
	char name[CDB_MEM_NAME];
	size_t name_len;
	uint8_t* bytes; /* from the file system's allocator */
	size_t len;
	size_t cap;
	uint8_t* durable; /* with cdb_mem_fs_track: the bytes as of the last flush */
	size_t durable_len;
	size_t durable_cap;
	uint32_t shared;    /* shared locks held, over every handle */
	uint32_t exclusive; /* exclusive locks held: 0 or 1 */
	bool used;
} cdb_mem_file;

struct cdb_mem_fs;

typedef struct cdb_mem_handle
{
	struct cdb_mem_fs* fs;
	size_t file;
	bool open;
	bool writable;
	uint32_t shared_held;
	bool exclusive_held;
} cdb_mem_handle;

/* A file system for one test: its files live in memory from alloc until cdb_mem_fs_free. Its locks never wait: a
   request that would wait forever - the suites are single-threaded - fails with DD_TIMEOUT and counts a conflict. */
typedef struct cdb_mem_fs
{
	const dd_allocator* alloc;
	cdb_mem_file files[CDB_MEM_FILES];
	cdb_mem_handle handles[CDB_MEM_HANDLES];
	cdb_mem_op fault;
	uint64_t fault_at; /* the call of that kind to fail, from 1 */
	uint64_t fault_calls;
	bool fault_fired;
	uint32_t os_error; /* what os_error answers after a fault fired */
	uint64_t reads;
	uint64_t writes;
	uint64_t flushes;
	uint64_t locks;
	uint64_t unlocks;
	uint64_t opens;
	uint64_t closes;
	uint64_t sleeps_ms;
	uint64_t kill_at;    /* the write or flush the process dies at, from 1; 0: none */
	uint64_t kill_calls; /* the writes and flushes since cdb_mem_fs_kill */
	uint32_t conflicts;
	bool tracked;
	bool killed;       /* the process has died: every call fails */
	bool fault_landed; /* a write a fault fails reaches the file all the same */
} cdb_mem_fs;

void cdb_mem_fs_init(cdb_mem_fs* fs, const dd_allocator* alloc);
void cdb_mem_fs_free(cdb_mem_fs* fs);
cdb_host cdb_mem_host(cdb_mem_fs* fs);

/* Fails the nth call of op from now (CDB_MEM_NONE: none). */
void cdb_mem_fs_fault(cdb_mem_fs* fs, cdb_mem_op op, uint64_t nth);

/* From now on each flush records the file as it is, for cdb_mem_fs_crash; the files as they are count as flushed. */
void cdb_mem_fs_track(cdb_mem_fs* fs);

/* The process dies at the nth write or flush from now (0: none): that call and every later one fails. */
void cdb_mem_fs_kill(cdb_mem_fs* fs, uint64_t nth);

/* What the storage holds after a power cut, chosen by seed: 0 keeps every write, 1 only what was flushed, and any
   other keeps or loses each page, or each sector of it, and the file's growth, at random. Calls succeed again. */
void cdb_mem_fs_crash(cdb_mem_fs* fs, uint64_t seed);

/* A file's bytes, to read or damage; empty when there is none. Valid until the file next grows. */
dd_slice_u8 cdb_mem_fs_bytes(cdb_mem_fs* fs, const char* name);

/* Whether the file exists, and its length (0 when it does not). */
bool cdb_mem_fs_exists(const cdb_mem_fs* fs, const char* name);
size_t cdb_mem_fs_size(const cdb_mem_fs* fs, const char* name);

/* Makes name hold exactly bytes; false when the allocator refused. */
bool cdb_mem_fs_put(cdb_mem_fs* fs, const char* name, dd_view_u8 bytes);

/* Cuts name to its first len bytes. */
void cdb_mem_fs_cut(cdb_mem_fs* fs, const char* name, size_t len);

/* Flips a bit of the file at page, offset: a page whose checksum is now stale. */
bool cdb_mem_fs_damage(cdb_mem_fs* fs, const char* name, uint32_t page, uint32_t offset);

/* How many locks are held on the file, over every handle: 0 when every call has let go of them. */
uint32_t cdb_mem_fs_locks_held(const cdb_mem_fs* fs, const char* name);

/* ---- Helpers over the API ----------------------------------------------------------------------------------- */

/* The file a fixture's store opens. */
static const char cdb_test_db[] = "test.dat";

/* A test's file system, with a store open on cdb_test_db. */
typedef struct cdb_fixture
{
	cdb_mem_fs fs;
	cdb_db* db;
} cdb_fixture;

/* Makes the file system and opens the store, writable, with cache_pages (0: cdb_test_cache_pages). False, with the
   test failed, when it cannot. */
bool cdb_fixture_open(dd_test* t, cdb_fixture* f, uint32_t cache_pages);

/* Closes the store and opens the file again. False, with the test failed, when it cannot. */
bool cdb_fixture_reopen(dd_test* t, cdb_fixture* f, uint32_t cache_pages, bool readonly);

/* Closes the store and frees the file system. */
void cdb_fixture_close(dd_test* t, cdb_fixture* f);

/* A store on fs's name, from the test's tally: null, with the test failed, when it cannot be had. */
cdb_db* cdb_test_open(dd_test* t, cdb_mem_fs* fs, const char* name, uint32_t cache_pages, bool readonly);

/* The status opening a store gives; on success the store is closed again. */
dd_status cdb_test_open_status(dd_test* t, cdb_mem_fs* fs, const char* name, uint32_t cache_pages, bool readonly);

/* Closes a store cdb_test_open made. Null is ignored. */
void cdb_test_close(dd_test* t, cdb_db* db);

/* A batch growing through the test's tally. Null, with the test failed, when it cannot be had. */
cdb_batch* cdb_test_batch(dd_test* t);
void cdb_test_batch_free(dd_test* t, cdb_batch* batch);

/* Queues a put of len bytes at value. */
dd_status cdb_test_put(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, const void* value, size_t len);

/* Queues an overwriting put. */
dd_status cdb_test_put_over(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, const void* value,
                            size_t len);

/* Queues a put of the text of a NUL-terminated string. */
dd_status cdb_test_put_text(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, const char* text);

/* Commits the batch, synchronously. */
dd_status cdb_test_write(cdb_db* db, cdb_batch* batch);

/* Writes [from, to) of symbol as 16-byte records, one batch. */
dd_status cdb_test_seed(dd_test* t, cdb_db* db, uint64_t symbol, uint64_t from, uint64_t to);

/* The value at (symbol, time, seq) into a buffer of CDB_MAX_VALUE bytes the helper keeps, valid until its next call:
   whether it is there. */
bool cdb_test_get(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, dd_view_u8* out);

/* The status cdb_get gives for (symbol, time, seq) with room for any value. */
dd_status cdb_test_lookup(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq);

/* Whether the record at (symbol, time, seq) holds exactly text. */
bool cdb_test_value_is(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, const char* text);

/* An iterator over a single-symbol scan, from the test's tally; null, with the test failed, when it cannot start. */
cdb_iter* cdb_test_scan(dd_test* t, cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, uint32_t flags);

/* A merged scan of symbols. */
cdb_iter* cdb_test_scan_merge(dd_test* t, cdb_db* db, const uint64_t* symbols, size_t count, uint64_t time_lo,
                              uint64_t time_hi, uint32_t flags);

void cdb_test_iter_free(dd_test* t, cdb_iter* it);

/* The records a blocking scan of symbol's range yields; SIZE_MAX when it cannot start, or does not end cleanly. */
size_t cdb_test_scan_count(dd_test* t, cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi);

/* symbol's count as another, read-only handle on the same file sees it; UINT64_MAX when it cannot. */
uint64_t cdb_test_disk_count(dd_test* t, cdb_mem_fs* fs, const char* name, uint64_t symbol);

/* The status of the last failure on db. */
dd_status cdb_test_last_status(const cdb_db* db);

/* A view and a slice of uint64_t, which dd.h has no maker for. */
dd_view_u64 cdb_test_u64s(const uint64_t* p, size_t len);
dd_slice_u64 cdb_test_u64s_out(uint64_t* p, size_t len);

/* The suites. */
extern const dd_test_suite cdb_basic_suite;
extern const dd_test_suite cdb_retention_suite;
extern const dd_test_suite cdb_spill_suite;
extern const dd_test_suite cdb_keys_suite;
extern const dd_test_suite cdb_scan_suite;
extern const dd_test_suite cdb_fixed_suite;
extern const dd_test_suite cdb_integrity_suite;
extern const dd_test_suite cdb_api_suite;
extern const dd_test_suite cdb_fault_suite;
extern const dd_test_suite cdb_crash_suite;
extern const dd_test_suite cdb_memory_suite;
extern const dd_test_suite cdb_host_suite;
extern const dd_test_suite cdb_os_suite;

#endif
