/* crash_tests.c - the process dying, or the power, at every write and flush of a commit: the store that opens after it
   holds the commit before or the one interrupted, whole (docs/design.md#durability-and-crash-safety).
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

enum
{
	VALUE = 800,
	BIG = 1,
	FIXED = 2,
	SMALL = 3,
	ADDED = 4,
	DEFINED = 5,
	DROPPED = 9,
	BIG_RECORDS = 375,
	MAX_CALLS = 400, /* more writes and flushes than any commit here makes */
	SMALL_CACHE = CDB_MIN_CACHE_PAGES,
	LARGE_CACHE = 64
};

/* The commits the suite interrupts. */
typedef enum crash_op
{
	OP_BATCH = 0,
	OP_BULK, /* more new pages than a small cache holds */
	OP_TRUNCATE,
	OP_DELETE_RANGE,
	OP_DROP,
	OP_DEFINE,
	OP_COUNT,
	OP_FOLLOW_UP /* the small commit made after a recovery */
} crash_op;

/* A store every run starts from, and what it holds before and after a commit. */
typedef struct crash_rig
{
	cdb_mem_fs base; /* the file as set up; never written after */
	uint64_t before;
	uint64_t after;
	uint64_t calls; /* the writes and flushes the commit makes */
	uint32_t cache;
	crash_op op;
} crash_rig;

static uint64_t mix(uint64_t h, const void* p, size_t len)
{
	const uint8_t* b = (const uint8_t*)p;
	size_t i = 0;
	for (; i + 8 <= len; i += 8)
	{
		uint64_t word;
		memcpy(&word, b + i, sizeof word);
		h = (h ^ word) * UINT64_C(0x100000001B3);
		h ^= h >> 32;
	}
	for (; i < len; ++i)
	{
		h = (h ^ b[i]) * UINT64_C(0x100000001B3);
	}
	return h;
}

static uint64_t mix_u64(uint64_t h, uint64_t v)
{
	return mix(h, &v, sizeof v);
}

/* A hash of everything the store holds: its symbols, their records and the user metadata. 0, with the test failed,
   when it cannot all be read. */
static uint64_t digest(dd_test* t, cdb_db* db)
{
	uint64_t symbols[8];
	uint8_t cursor[64];
	uint64_t h = UINT64_C(0xCBF29CE484222325);
	size_t count = 0;
	size_t len = 0;
	size_t i;
	if (!DD_EXPECT_OK(t, cdb_list_symbols(db, cdb_test_u64s_out(symbols, 8), &count, NULL)))
	{
		return 0;
	}
	for (i = 0; i < count; ++i)
	{
		cdb_symbol_info info;
		cdb_record r;
		cdb_iter* it;
		uint64_t seen = 0;
		dd_status s;
		if (!DD_EXPECT_OK(t, cdb_symbol_info_get(db, symbols[i], &info, NULL)))
		{
			return 0;
		}
		h = mix_u64(mix_u64(h, symbols[i]), info.record_size);
		it = cdb_test_scan(t, db, symbols[i], 0, UINT64_MAX, 0);
		if (it == NULL)
		{
			return 0;
		}
		while (cdb_iter_next(it, &r))
		{
			h = mix_u64(mix_u64(mix_u64(h, r.time), r.seq), r.value.len);
			h = mix(h, r.value.p, r.value.len);
			seen += 1;
		}
		s = cdb_iter_status(it, NULL);
		cdb_test_iter_free(t, it);
		if (!DD_EXPECT_OK(t, s) || !DD_EXPECT_EQ_U64(t, info.record_count, seen))
		{
			return 0;
		}
	}
	if (!DD_EXPECT_OK(t,
	                  cdb_get_meta(db, dd_string_cstr("cursor"), dd_slice_u8_make(cursor, sizeof cursor), &len, NULL)))
	{
		return 0;
	}
	return mix(h, cursor, len);
}

/* The digest of a store cdb_verify also finds sound. */
static uint64_t sound_digest(dd_test* t, cdb_db* db)
{
	cdb_verify_report report;
	if (!DD_EXPECT_OK(t, cdb_verify(db, &report, NULL)))
	{
		dd_test_note(t, report.first_error);
		return 0;
	}
	return digest(t, db);
}

static void queue(dd_test* t, cdb_batch* b, uint64_t symbol, uint64_t time, size_t len, uint8_t mark)
{
	uint8_t value[VALUE];
	memset(value, mark, sizeof value);
	memcpy(value, &time, sizeof time);
	DD_EXPECT_OK(t, cdb_test_put_over(b, symbol, time, 0, value, len));
}

static bool set_up(dd_test* t, cdb_db* db)
{
	cdb_batch* b = cdb_test_batch(t);
	uint64_t i;
	bool ok;
	if (b == NULL)
	{
		return false;
	}
	ok = DD_EXPECT_OK(t, cdb_symbol_define(db, FIXED, 8, NULL));
	/* Even times, leaving room between them. */
	for (i = 0; i < BIG_RECORDS; ++i)
	{
		queue(t, b, BIG, i * 2, VALUE, 1);
		queue(t, b, FIXED, i, 8, 0);
		queue(t, b, DROPPED, i, VALUE, 9);
	}
	queue(t, b, SMALL, 7, 40, 3);
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("cursor"), dd_view_u8_make((const uint8_t*)"old", 3)));
	ok = ok && DD_EXPECT_OK(t, cdb_test_write(db, b));
	/* Free pages, for the commits to take from the free list and reuse. */
	ok = ok && DD_EXPECT_OK(t, cdb_symbol_drop(db, DROPPED, NULL));
	cdb_test_batch_free(t, b);
	return ok;
}

/* Overwrites, splits, appends, deletes, a new symbol and the ingest cursor, in one commit. */
static dd_status write_batch(dd_test* t, cdb_db* db)
{
	cdb_batch* b = cdb_test_batch(t);
	uint64_t i;
	dd_status s;
	if (b == NULL)
	{
		return DD_NO_MEMORY;
	}
	for (i = 0; i < BIG_RECORDS; i += 12)
	{
		queue(t, b, BIG, i * 2, VALUE, 2);
	}
	for (i = 100; i < 175; ++i)
	{
		queue(t, b, BIG, i * 2 + 1, VALUE, 4);
	}
	for (i = 0; i < 75; ++i)
	{
		queue(t, b, BIG, BIG_RECORDS * 2 + i, VALUE, 5);
		queue(t, b, FIXED, BIG_RECORDS + i, 8, 0);
		queue(t, b, ADDED, i, 400, 6);
	}
	for (i = 250; i < 275; ++i)
	{
		DD_EXPECT_OK(t, cdb_batch_del(b, BIG, i * 2, 0));
	}
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("cursor"), dd_view_u8_make((const uint8_t*)"newer", 5)));
	s = cdb_test_write(db, b);
	cdb_test_batch_free(t, b);
	return s;
}

/* A new symbol too big for a small cache, whose pages reach the file before the commit; and a few old pages. */
static dd_status write_bulk(dd_test* t, cdb_db* db)
{
	cdb_batch* b = cdb_test_batch(t);
	uint64_t i;
	dd_status s;
	if (b == NULL)
	{
		return DD_NO_MEMORY;
	}
	for (i = 0; i < 2000; ++i)
	{
		queue(t, b, ADDED, i, VALUE, 6);
	}
	queue(t, b, BIG, BIG_RECORDS * 2, VALUE, 5);
	s = cdb_test_write(db, b);
	cdb_test_batch_free(t, b);
	return s;
}

static dd_status commit(dd_test* t, cdb_db* db, crash_op op)
{
	dd_status s = DD_NO_MEMORY;
	cdb_batch* b;
	switch (op)
	{
	case OP_BATCH: return write_batch(t, db);
	case OP_BULK: return write_bulk(t, db);
	case OP_TRUNCATE: return cdb_truncate_before(db, BIG, 375, NULL);
	case OP_DELETE_RANGE: return cdb_delete_range(db, BIG, 75, 551, NULL);
	case OP_DROP: return cdb_symbol_drop(db, BIG, NULL);
	case OP_DEFINE: return cdb_symbol_define(db, DEFINED, 24, NULL);
	case OP_COUNT:
	case OP_FOLLOW_UP: break;
	}
	b = cdb_test_batch(t);
	if (b != NULL)
	{
		queue(t, b, SMALL, 7, 40, 7);
		queue(t, b, SMALL, 8, 40, 8);
		s = cdb_test_write(db, b);
		cdb_test_batch_free(t, b);
	}
	return s;
}

/* A file system holding the rig's file, all of it durable. */
static bool start(dd_test* t, const crash_rig* rig, cdb_mem_fs* fs)
{
	const cdb_mem_file* f = &rig->base.files[0];
	cdb_mem_fs_init(fs, t->alloc);
	if (!DD_EXPECT(t, cdb_mem_fs_put(fs, cdb_test_db, dd_view_u8_make(f->bytes, f->len))))
	{
		return false;
	}
	cdb_mem_fs_track(fs);
	return true;
}

static bool rig_open(dd_test* t, crash_rig* rig, crash_op op, uint32_t cache)
{
	cdb_mem_fs fs;
	cdb_db* db;
	bool ok;
	memset(rig, 0, sizeof *rig);
	rig->op = op;
	rig->cache = cache;
	cdb_mem_fs_init(&rig->base, t->alloc);
	db = cdb_test_open(t, &rig->base, cdb_test_db, cache, false);
	ok = db != NULL && set_up(t, db);
	rig->before = ok ? sound_digest(t, db) : 0;
	cdb_test_close(t, db);
	if (ok && start(t, rig, &fs))
	{
		db = cdb_test_open(t, &fs, cdb_test_db, cache, false);
		if (db != NULL)
		{
			uint64_t calls = fs.writes + fs.flushes;
			cdb_stats stats;
			ok = DD_EXPECT_OK(t, commit(t, db, op));
			rig->calls = fs.writes + fs.flushes - calls;
			rig->after = sound_digest(t, db);
			cdb_stats_get(db, &stats);
			DD_EXPECT(t, op != OP_BULK || stats.cache_spills != 0);
			cdb_test_close(t, db);
		}
		cdb_mem_fs_free(&fs);
	}
	return DD_EXPECT(t, ok && rig->before != 0 && rig->after != 0 && rig->before != rig->after) &&
	       DD_EXPECT(t, rig->calls > 3 && rig->calls < MAX_CALLS);
}

static void rig_close(crash_rig* rig)
{
	cdb_mem_fs_free(&rig->base);
}

/* Opens the file read-only, then writable: both sound, and holding the same. Then a commit on top of it. */
static uint64_t recovered(dd_test* t, cdb_mem_fs* fs, uint32_t cache)
{
	uint64_t seen = 0;
	uint64_t again = 0;
	cdb_db* db = cdb_test_open(t, fs, cdb_test_db, cache, true);
	if (db != NULL)
	{
		seen = sound_digest(t, db);
		cdb_test_close(t, db);
	}
	db = cdb_test_open(t, fs, cdb_test_db, cache, false);
	if (db != NULL)
	{
		again = sound_digest(t, db);
		DD_EXPECT_OK(t, commit(t, db, OP_FOLLOW_UP));
		DD_EXPECT(t, sound_digest(t, db) != 0);
		cdb_test_close(t, db);
	}
	DD_EXPECT_EQ_U64(t, seen, again);
	return seen;
}

/* Says which run a failure came from. */
static bool expect_whole(dd_test* t, const crash_rig* rig, uint64_t seen, uint64_t call, uint64_t seed)
{
	bool whole = seen == rig->before || seen == rig->after;
	if (!DD_EXPECT(t, whole))
	{
		char text[128];
		(void)snprintf(text, sizeof text, "op %d, cache %u, call %u of %u, seed %u", (int)rig->op, (unsigned)rig->cache,
		               (unsigned)call, (unsigned)rig->calls, (unsigned)seed);
		dd_test_note(t, text);
	}
	return whole;
}

/* Runs the commit, dying at its nth write or flush, and leaves the storage as seed chooses. */
static bool interrupt(dd_test* t, const crash_rig* rig, cdb_mem_fs* fs, uint64_t nth, uint64_t seed, dd_status* status)
{
	cdb_db* db;
	if (!start(t, rig, fs))
	{
		return false;
	}
	db = cdb_test_open(t, fs, cdb_test_db, rig->cache, false);
	if (db == NULL)
	{
		return false;
	}
	cdb_mem_fs_kill(fs, nth);
	*status = commit(t, db, rig->op);
	cdb_test_close(t, db);
	cdb_mem_fs_crash(fs, seed);
	return true;
}

static void every_point(dd_test* t, crash_op op, uint32_t cache)
{
	crash_rig rig;
	uint64_t n;
	bool ok = rig_open(t, &rig, op, cache);
	/* One past the last call: the commit returns, and a power cut then must not lose it. */
	for (n = 1; ok && n <= rig.calls + 1; ++n)
	{
		uint64_t k;
		for (k = 0; ok && k < 5; ++k)
		{
			uint64_t seed = k < 2 ? k : n * 8 + k;
			cdb_mem_fs fs;
			dd_status s = DD_OK;
			ok = interrupt(t, &rig, &fs, n, seed, &s);
			if (ok)
			{
				uint64_t seen = recovered(t, &fs, cache);
				DD_EXPECT_STATUS(t, n <= rig.calls ? DD_IO : DD_OK, s);
				ok = expect_whole(t, &rig, seen, n, seed) && (s != DD_OK || DD_EXPECT_EQ_U64(t, rig.after, seen));
			}
			cdb_mem_fs_free(&fs);
		}
	}
	rig_close(&rig);
}

static void batch_is_whole(dd_test* t)
{
	every_point(t, OP_BATCH, LARGE_CACHE);
}

/* Pages the cache had no room for reach the file before the commit starts. */
static void spilled_batch_is_whole(dd_test* t)
{
	every_point(t, OP_BULK, SMALL_CACHE);
}

static void retention_is_whole(dd_test* t)
{
	every_point(t, OP_TRUNCATE, SMALL_CACHE);
	every_point(t, OP_DELETE_RANGE, SMALL_CACHE);
}

static void symbols_are_whole(dd_test* t)
{
	every_point(t, OP_DROP, SMALL_CACHE);
	every_point(t, OP_DEFINE, SMALL_CACHE);
}

/* Dying again while the interrupted commit is being undone, at every call of it. */
static void recovery_is_restartable(dd_test* t)
{
	crash_rig rig;
	uint64_t n;
	uint64_t deaths = 0;
	bool ok = rig_open(t, &rig, OP_BATCH, LARGE_CACHE);
	for (n = 1; ok && n <= rig.calls; n += 3)
	{
		uint64_t m;
		bool died = true;
		for (m = 1; ok && died && m < MAX_CALLS; ++m)
		{
			cdb_mem_fs fs;
			dd_status s = DD_OK;
			ok = interrupt(t, &rig, &fs, n, n * 8, &s);
			if (ok)
			{
				uint64_t seed = m % 3 == 0 ? 1 : m * 8 + n;
				cdb_mem_fs_kill(&fs, m);
				(void)cdb_test_open_status(t, &fs, cdb_test_db, rig.cache, false);
				died = fs.killed;
				deaths += died ? 1 : 0;
				cdb_mem_fs_crash(&fs, seed);
				ok = expect_whole(t, &rig, recovered(t, &fs, rig.cache), n, seed);
			}
			cdb_mem_fs_free(&fs);
		}
	}
	DD_EXPECT(t, deaths > 0);
	rig_close(&rig);
}

/* A reader that was open all along, its cache warm, reads through the dead writer's journal, and copies it. */
static void open_readers_see_through_it(dd_test* t)
{
	static const char copy[] = "copy.dat";
	crash_rig rig;
	uint64_t n;
	bool ok = rig_open(t, &rig, OP_BATCH, LARGE_CACHE);
	for (n = 1; ok && n <= rig.calls; ++n)
	{
		cdb_mem_fs fs;
		cdb_db* reader = NULL;
		cdb_db* writer = NULL;
		cdb_db* copied = NULL;
		ok = start(t, &rig, &fs);
		if (ok)
		{
			reader = cdb_test_open(t, &fs, cdb_test_db, LARGE_CACHE, true);
			writer = cdb_test_open(t, &fs, cdb_test_db, LARGE_CACHE, false);
		}
		ok = reader != NULL && writer != NULL && DD_EXPECT_EQ_U64(t, rig.before, digest(t, reader));
		if (ok)
		{
			uint64_t seen;
			cdb_mem_fs_kill(&fs, n);
			(void)commit(t, writer, OP_BATCH);
			cdb_test_close(t, writer);
			writer = NULL;
			cdb_mem_fs_crash(&fs, 0);
			seen = sound_digest(t, reader);
			ok = expect_whole(t, &rig, seen, n, 0);
			DD_EXPECT_OK(t, cdb_backup(reader, dd_string_cstr(copy), NULL));
			copied = cdb_test_open(t, &fs, copy, LARGE_CACHE, true);
			DD_EXPECT(t, copied != NULL && sound_digest(t, copied) == seen);
			cdb_test_close(t, copied);
			DD_EXPECT_EQ_U64(t, seen, recovered(t, &fs, LARGE_CACHE));
		}
		cdb_test_close(t, writer);
		cdb_test_close(t, reader);
		cdb_mem_fs_free(&fs);
	}
	rig_close(&rig);
}

/* The digest of the file with the follow-up commit on top; 0 on failure. */
static uint64_t with_follow_up(dd_test* t, const crash_rig* rig, bool committed)
{
	cdb_mem_fs fs;
	uint64_t h = 0;
	if (start(t, rig, &fs))
	{
		cdb_db* db = cdb_test_open(t, &fs, cdb_test_db, rig->cache, false);
		if (db != NULL && (!committed || DD_EXPECT_OK(t, commit(t, db, rig->op))) &&
		    DD_EXPECT_OK(t, commit(t, db, OP_FOLLOW_UP)))
		{
			h = digest(t, db);
		}
		cdb_test_close(t, db);
	}
	cdb_mem_fs_free(&fs);
	return h;
}

/* The nth write or flush of the commit fails, its bytes landing or not, and the process lives on: the handle holds
   one commit whole. Then its next commit dies at its kth call (0: it does not), and so does the file. */
static bool fail_then_die(dd_test* t, const crash_rig* rig, const uint64_t* followed, cdb_mem_op kind, uint64_t nth,
                          bool landed, uint64_t k, bool* fired, bool* died)
{
	cdb_mem_fs fs;
	cdb_db* db = NULL;
	bool ok = start(t, rig, &fs);
	*fired = false;
	*died = false;
	if (ok)
	{
		db = cdb_test_open(t, &fs, cdb_test_db, rig->cache, false);
	}
	ok = db != NULL;
	if (ok)
	{
		uint64_t live;
		uint64_t seen;
		dd_status s;
		cdb_mem_fs_fault(&fs, kind, nth);
		fs.fault_landed = landed;
		s = commit(t, db, rig->op);
		*fired = fs.fault_fired;
		cdb_mem_fs_fault(&fs, CDB_MEM_NONE, 0);
		DD_EXPECT_STATUS(t, *fired ? DD_IO : DD_OK, s);
		live = sound_digest(t, db);
		ok = expect_whole(t, rig, live, nth, k);
		if (ok && *fired)
		{
			uint64_t next = followed[live == rig->after ? 1 : 0];
			cdb_mem_fs_kill(&fs, k);
			s = commit(t, db, OP_FOLLOW_UP);
			*died = fs.killed;
			if (!*died)
			{
				DD_EXPECT_OK(t, s);
			}
			cdb_test_close(t, db);
			db = NULL;
			cdb_mem_fs_crash(&fs, k < 2 ? 1 : k * 8 + nth);
			seen = recovered(t, &fs, rig->cache);
			ok = seen == next || (*died && expect_whole(t, rig, seen, nth, k));
			DD_EXPECT(t, ok);
		}
	}
	cdb_test_close(t, db);
	cdb_mem_fs_free(&fs);
	return ok;
}

static void failed_call_then_crash(dd_test* t)
{
	static const cdb_mem_op kinds[] = {CDB_MEM_WRITE, CDB_MEM_FLUSH};
	crash_rig rig;
	uint64_t followed[2];
	size_t kind;
	bool ok = rig_open(t, &rig, OP_TRUNCATE, SMALL_CACHE);
	followed[0] = ok ? with_follow_up(t, &rig, false) : 0;
	followed[1] = ok ? with_follow_up(t, &rig, true) : 0;
	ok = ok && DD_EXPECT(t, followed[0] != 0 && followed[1] != 0);
	for (kind = 0; ok && kind < 4; ++kind)
	{
		bool landed = kind >= 2;
		bool fired = true;
		uint64_t n;
		for (n = 1; ok && fired && n < MAX_CALLS; ++n)
		{
			bool died = true;
			uint64_t k;
			ok = fail_then_die(t, &rig, followed, kinds[kind % 2], n, landed, 0, &fired, &died);
			died = fired;
			for (k = 1; ok && died && k < MAX_CALLS; ++k)
			{
				ok = fail_then_die(t, &rig, followed, kinds[kind % 2], n, landed, k, &fired, &died);
			}
		}
		DD_EXPECT(t, n > 3);
	}
	rig_close(&rig);
}

static const dd_test_case cases[] = {
	{"batch_is_whole", batch_is_whole},
	{"spilled_batch_is_whole", spilled_batch_is_whole},
	{"retention_is_whole", retention_is_whole},
	{"symbols_are_whole", symbols_are_whole},
	{"recovery_is_restartable", recovery_is_restartable},
	{"open_readers_see_through_it", open_readers_see_through_it},
	{"failed_call_then_crash", failed_call_then_crash},
};

const dd_test_suite cdb_crash_suite = {"crash", cases, sizeof cases / sizeof cases[0]};
