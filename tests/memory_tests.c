/* memory_tests.c - instances in the caller's blocks: a store, a batch and an iterator in static, stack and allocated
   memory; blocks too small; a batch's fixed budget and its growth; results into the caller's buffers; and every
   allocation refused in turn.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

/* Room for a store with the least cache, in static memory: no allocator at all. */
static uint64_t static_block[(2u << 20) / sizeof(uint64_t)];

static cdb_config memory_config(cdb_mem_fs* fs, uint32_t cache_pages)
{
	cdb_config config;
	memset(&config, 0, sizeof config);
	config.host = cdb_mem_host(fs);
	config.path = dd_string_cstr(cdb_test_db);
	config.cache_pages = cache_pages;
	return config;
}

/* Reserve memory for the fake file before measuring the store's own allocations. */
static uint8_t blank_file[(CDB_RESERVED_PAGES - 1) * (size_t)CDB_PAGE_SIZE];

static void db_init_in_static_block(dd_test* t)
{
	cdb_mem_fs fs;
	cdb_config config;
	cdb_db* db = NULL;
	cdb_batch* b;
	cdb_stats stats;
	uint64_t count = 0;
	uint64_t asked;
	uint64_t i;
	size_t size;
	cdb_mem_fs_init(&fs, t->alloc);
	config = memory_config(&fs, CDB_MIN_CACHE_PAGES);
	size = cdb_db_size(&config);
	if (!DD_EXPECT(t, size != 0 && size <= sizeof static_block) ||
	    !DD_EXPECT(t, cdb_mem_fs_put(&fs, cdb_test_db, dd_view_u8_make(blank_file, sizeof blank_file))))
	{
		cdb_mem_fs_free(&fs);
		return;
	}
	cdb_mem_fs_cut(&fs, cdb_test_db, 0);
	/* Fewer pages than the least are raised to it. */
	config.cache_pages = 1;
	DD_EXPECT_EQ_U64(t, size, cdb_db_size(&config));
	/* Opening and formatting take no memory. */
	asked = t->tally.asked;
	if (!DD_EXPECT_OK(t, cdb_db_init(dd_slice_of(static_block, sizeof static_block), &config, &db, NULL)))
	{
		cdb_mem_fs_free(&fs);
		return;
	}
	DD_EXPECT_EQ_U64(t, asked, t->tally.asked);
	cdb_stats_get(db, &stats);
	DD_EXPECT_EQ_U64(t, CDB_MIN_CACHE_PAGES, stats.cache_capacity);
	/* Nor do a commit and the reads after it: only the batch took any, as it grew. */
	b = cdb_test_batch(t);
	for (i = 0; b != NULL && i < 1000; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 5, i, 0, "0123456789abcdef"));
	}
	asked = t->tally.asked;
	DD_EXPECT_OK(t, cdb_test_write(db, b));
	DD_EXPECT_OK(t, cdb_count(db, 5, &count, NULL));
	DD_EXPECT_EQ_U64(t, 1000, count);
	DD_EXPECT(t, cdb_test_value_is(db, 5, 999, 0, "0123456789abcdef"));
	DD_EXPECT_EQ_U64(t, asked, t->tally.asked);
	cdb_test_batch_free(t, b);
	cdb_db_close(db);
	/* The block is the caller's again: a second store opens in it on the same file. */
	db = NULL;
	if (DD_EXPECT_OK(t, cdb_db_init(dd_slice_of(static_block, sizeof static_block), &config, &db, NULL)))
	{
		DD_EXPECT_OK(t, cdb_count(db, 5, &count, NULL));
		DD_EXPECT_EQ_U64(t, 1000, count);
		cdb_db_close(db);
	}
	cdb_mem_fs_free(&fs);
}
static void blocks_too_small(dd_test* t)
{
	cdb_mem_fs fs;
	cdb_config config;
	cdb_db* db = NULL;
	cdb_batch_config bc;
	cdb_batch* b = NULL;
	cdb_scan scan;
	cdb_iter* it = NULL;
	uint64_t symbol = 5;
	uint64_t stack_block[64];
	size_t size;
	dd_error e;
	cdb_mem_fs_init(&fs, t->alloc);
	config = memory_config(&fs, CDB_MIN_CACHE_PAGES);
	size = cdb_db_size(&config);
	/* A store's block one byte short, and one not aligned to 8. */
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_db_init(dd_slice_of(static_block, size - 1), &config, &db, &e));
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, e.status);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 cdb_db_init(dd_slice_u8_make((uint8_t*)(void*)static_block + 4, size), &config, &db, NULL));
	DD_EXPECT(t, db == NULL);
	DD_EXPECT(t, !cdb_mem_fs_exists(&fs, cdb_test_db));
	/* A batch's. */
	memset(&bc, 0, sizeof bc);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_batch_init(dd_slice_of(static_block, cdb_batch_size(&bc) - 1), &bc, &b));
	DD_EXPECT(t, b == NULL);
	/* An iterator's. */
	db = cdb_test_open(t, &fs, cdb_test_db, CDB_MIN_CACHE_PAGES, false);
	if (db != NULL)
	{
		memset(&scan, 0, sizeof scan);
		scan.symbols = cdb_test_u64s(&symbol, 1);
		scan.time_hi = UINT64_MAX;
		DD_EXPECT(t, cdb_iter_size(&scan) > sizeof stack_block);
		DD_EXPECT_STATUS(t, DD_TOO_SMALL,
		                 cdb_iter_init(dd_slice_of(stack_block, sizeof stack_block), db, &scan, &it, NULL));
		DD_EXPECT(t, it == NULL);
		DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&fs, cdb_test_db));
		cdb_test_close(t, db);
	}
	cdb_mem_fs_free(&fs);
}

/* A batch with no allocator holds what its block holds, and refuses the rest with DD_LIMIT. */
static void batch_fixed_budget(dd_test* t)
{
	static uint64_t block[1024];
	cdb_batch_config bc;
	cdb_batch* b = NULL;
	uint8_t value[16];
	uint64_t i;
	memset(&bc, 0, sizeof bc);
	bc.records = 4;
	bc.bytes = 64;
	memset(value, 7, sizeof value);
	if (!DD_EXPECT(t, cdb_batch_size(&bc) <= sizeof block) ||
	    !DD_EXPECT_OK(t, cdb_batch_init(dd_slice_of(block, sizeof block), &bc, &b)))
	{
		return;
	}
	/* The records run out. */
	for (i = 0; i < 4; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 1, i, 0, value, sizeof value));
	}
	DD_EXPECT_STATUS(t, DD_LIMIT, cdb_test_put(b, 1, 4, 0, value, 1));
	DD_EXPECT_EQ_U64(t, 4, cdb_batch_count(b));
	/* Cleared, the block holds as much again; then the bytes run out before the records do. */
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_test_put(b, 1, 0, 0, value, sizeof value));
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("key"), dd_view_u8_make(value, sizeof value)));
	DD_EXPECT_OK(t, cdb_test_put(b, 1, 1, 0, value, sizeof value));
	DD_EXPECT_STATUS(t, DD_LIMIT, cdb_test_put(b, 1, 2, 0, value, sizeof value));
	DD_EXPECT_EQ_U64(t, 2, cdb_batch_count(b));
	cdb_batch_free(b);
	DD_EXPECT_EQ_U64(t, 0, cdb_batch_count(b));
}

/* A batch grows past its block through its config's allocator, and cdb_batch_free gives the growth back. */
static void batch_growth_and_free(dd_test* t)
{
	cdb_fixture f;
	cdb_batch_config bc;
	cdb_batch* b = NULL;
	uint64_t i;
	uint64_t count = 0;
	uint64_t live;
	memset(&bc, 0, sizeof bc);
	bc.alloc = t->alloc;
	bc.records = 2;
	bc.bytes = 16;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	if (!DD_EXPECT_OK(t, cdb_batch_create(&bc, t->alloc, &b)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	live = t->tally.live_count;
	for (i = 0; i < 1000; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 3, i, 0, "a value longer than sixteen bytes"));
	}
	DD_EXPECT(t, t->tally.live_count > live);
	DD_EXPECT_EQ_U64(t, 1000, cdb_batch_count(b));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	DD_EXPECT_OK(t, cdb_count(f.db, 3, &count, NULL));
	DD_EXPECT_EQ_U64(t, 1000, count);
	DD_EXPECT(t, cdb_test_value_is(f.db, 3, 999, 0, "a value longer than sixteen bytes"));
	cdb_batch_free(b);
	DD_EXPECT_EQ_U64(t, live, t->tally.live_count);
	/* Freed, it is an empty batch in its block again. */
	DD_EXPECT_OK(t, cdb_test_put_text(b, 3, 5000, 0, "x"));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_destroy(b, t->alloc);
	cdb_fixture_close(t, &f);
}

/* An iterator in a block the caller sized with cdb_iter_size; a merged one needs room for each symbol. */
static void iter_in_caller_block(dd_test* t)
{
	static const uint64_t merged[3] = {1, 2, 3};
	cdb_fixture f;
	cdb_scan scan;
	cdb_iter* it = NULL;
	cdb_record r;
	uint64_t symbol = 2;
	uint8_t* block;
	size_t size;
	size_t n = 0;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 0, 100)) ||
	    !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 2, 0, 100)) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 3, 0, 100)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	memset(&scan, 0, sizeof scan);
	scan.symbols = cdb_test_u64s(&symbol, 1);
	scan.time_hi = UINT64_MAX;
	size = cdb_iter_size(&scan);
	scan.symbols = cdb_test_u64s(merged, 3);
	scan.flags = CDB_SCAN_MERGE;
	DD_EXPECT(t, cdb_iter_size(&scan) > size);
	size = cdb_iter_size(&scan);
	block = (uint8_t*)dd_alloc(t->alloc, size);
	if (!DD_EXPECT(t, block != NULL))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	if (DD_EXPECT_OK(t, cdb_iter_init(dd_slice_u8_make(block, size), f.db, &scan, &it, NULL)))
	{
		while (cdb_iter_next(it, &r))
		{
			n += 1;
		}
		DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
		cdb_iter_close(it);
	}
	DD_EXPECT_EQ_U64(t, 300, n);
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	/* The block is the caller's again after the close: a second scan starts in it. */
	scan.symbols = cdb_test_u64s(&symbol, 1);
	scan.flags = 0;
	it = NULL;
	if (DD_EXPECT_OK(t, cdb_iter_init(dd_slice_u8_make(block, size), f.db, &scan, &it, NULL)))
	{
		n = 0;
		while (cdb_iter_next(it, &r))
		{
			n += 1;
		}
		cdb_iter_close(it);
		DD_EXPECT_EQ_U64(t, 100, n);
	}
	dd_free(t->alloc, block, size);
	cdb_fixture_close(t, &f);
}

/* Results come into the caller's memory: a buffer too short is DD_TOO_SMALL with the size it needs, and untouched. */
static void results_in_caller_memory(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_found found;
	uint8_t small[4];
	uint64_t ids[2] = {77, 77};
	size_t count = 0;
	size_t len = 0;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 10, 0, "ten bytes!"));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 2, 10, 0, "x"));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 3, 10, 0, "y"));
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("k"), dd_string_bytes(dd_string_cstr("12345"))));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	memset(small, '#', sizeof small);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_get(f.db, 1, 10, 0, dd_slice_u8_make(small, sizeof small), &found, NULL));
	DD_EXPECT_EQ_U64(t, 10, found.len);
	DD_EXPECT_EQ_U64(t, 10, found.time);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_get_le(f.db, 1, 99, dd_slice_u8_make(small, sizeof small), &found, NULL));
	DD_EXPECT_EQ_U64(t, 10, found.len);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_get_ge(f.db, 1, 0, dd_slice_u8_make(small, sizeof small), &found, NULL));
	DD_EXPECT_EQ_U64(t, 10, found.len);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 cdb_get_meta(f.db, dd_string_cstr("k"), dd_slice_u8_make(small, sizeof small), &len, NULL));
	DD_EXPECT_EQ_U64(t, 5, len);
	DD_EXPECT_EQ_U64(t, '#', small[0]);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_list_symbols(f.db, cdb_test_u64s_out(ids, 2), &count, NULL));
	DD_EXPECT_EQ_U64(t, 3, count);
	DD_EXPECT_EQ_U64(t, 77, ids[0]);
	/* A call that answers DD_TOO_SMALL fills the caller's error as any failure does. */
	{
		dd_error e;
		DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_get(f.db, 1, 10, 0, dd_slice_u8_make(small, sizeof small), &found, &e));
		DD_EXPECT_STATUS(t, DD_TOO_SMALL, e.status);
	}
	cdb_fixture_close(t, &f);
}

/* The work refuse_each repeats: a file system, a store, a batch that grows, a write and a scan, all from alloc. */
static dd_status store_round_trip(dd_test* t, const dd_allocator* alloc, void* ctx)
{
	static const char value[] = "0123456789abcdef";
	cdb_mem_fs fs;
	cdb_config config;
	cdb_db* db = NULL;
	cdb_batch_config bc;
	cdb_batch* b = NULL;
	cdb_scan scan;
	cdb_iter* it = NULL;
	cdb_record r;
	uint64_t symbol = 9;
	uint64_t i;
	size_t n = 0;
	dd_status s;
	(void)t;
	(void)ctx;
	cdb_mem_fs_init(&fs, alloc);
	config = memory_config(&fs, CDB_MIN_CACHE_PAGES);
	memset(&bc, 0, sizeof bc);
	bc.alloc = alloc;
	bc.records = 4;
	bc.bytes = 64;
	s = cdb_db_create(&config, alloc, &db, NULL);
	if (s == DD_OK)
	{
		s = cdb_batch_create(&bc, alloc, &b);
	}
	for (i = 0; s == DD_OK && i < 200; ++i)
	{
		s = cdb_batch_put(b, symbol, i, 0, dd_view_u8_make((const uint8_t*)value, sizeof value - 1), 0);
	}
	if (s == DD_OK)
	{
		s = cdb_write(db, b, 0, NULL);
	}
	if (s == DD_OK)
	{
		memset(&scan, 0, sizeof scan);
		scan.symbols = cdb_test_u64s(&symbol, 1);
		scan.time_hi = UINT64_MAX;
		s = cdb_iter_create(db, &scan, alloc, &it, NULL);
	}
	if (s == DD_OK)
	{
		while (cdb_iter_next(it, &r))
		{
			n += 1;
		}
		s = cdb_iter_status(it, NULL);
		if (s == DD_OK && n != 200)
		{
			s = DD_MALFORMED;
		}
	}
	cdb_iter_destroy(it, alloc);
	cdb_batch_destroy(b, alloc);
	cdb_db_destroy(db, alloc);
	cdb_mem_fs_free(&fs);
	return s;
}

static void refuse_each_allocation(dd_test* t)
{
	dd_test_refuse_each(t, store_round_trip, NULL);
}

static const dd_test_case cases[] = {
	{"db_init_in_static_block", db_init_in_static_block}, {"blocks_too_small", blocks_too_small},
	{"batch_fixed_budget", batch_fixed_budget},           {"batch_growth_and_free", batch_growth_and_free},
	{"iter_in_caller_block", iter_in_caller_block},       {"results_in_caller_memory", results_in_caller_memory},
	{"refuse_each_allocation", refuse_each_allocation},
};

const dd_test_suite cdb_memory_suite = {"memory", cases, sizeof cases / sizeof cases[0]};
