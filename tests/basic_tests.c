/* basic_tests.c - opening, putting and getting, scanning, persistence and the polling counters.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

#include <time.h>

static void open_close_empty(dd_test* t)
{
	cdb_fixture f;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	DD_EXPECT(t, cdb_mem_fs_size(&f.fs, cdb_test_db) >= (size_t)CDB_RESERVED_PAGES * CDB_PAGE_SIZE);
	if (!DD_EXPECT(t, cdb_fixture_reopen(t, &f, 0, false)))
	{
		return;
	}
	cdb_fixture_close(t, &f);
}

static void single_put_get(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	dd_view_u8 v;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_test_put_text(b, 42, 1000, 0, "hello"));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT(t, cdb_test_value_is(f.db, 42, 1000, 0, "hello"));
	DD_EXPECT(t, !cdb_test_get(f.db, 42, 9999, 0, &v));
	DD_EXPECT(t, !cdb_test_get(f.db, 99, 1000, 0, &v));
	cdb_fixture_close(t, &f);
}

static void persistence(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint32_t i;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	for (i = 0; i < 100; ++i)
	{
		char text[32];
		(void)snprintf(text, sizeof text, "v%" PRIu32, i);
		DD_EXPECT_OK(t, cdb_test_put_text(b, 7, (uint64_t)i * 1000, 0, text));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	if (!cdb_fixture_reopen(t, &f, 0, false))
	{
		return;
	}
	for (i = 0; i < 100; ++i)
	{
		char text[32];
		(void)snprintf(text, sizeof text, "v%" PRIu32, i);
		if (!DD_EXPECT(t, cdb_test_value_is(f.db, 7, (uint64_t)i * 1000, 0, text)))
		{
			break;
		}
	}
	cdb_fixture_close(t, &f);
}

static void range_scan_sequential(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint32_t i;
	uint32_t seen = 0;
	uint64_t prev = 0;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	for (i = 0; i < 5000; ++i)
	{
		uint32_t v = i * 7;
		DD_EXPECT_OK(t, cdb_test_put(b, 1, i, 0, &v, sizeof v));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	it = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, 0);
	if (it == NULL)
	{
		return;
	}
	while (cdb_iter_next(it, &r))
	{
		uint32_t got = 0;
		if (!DD_EXPECT_EQ_U64(t, sizeof got, r.value.len))
		{
			break;
		}
		memcpy(&got, r.value.p, sizeof got);
		DD_EXPECT_EQ_U64(t, r.time * 7, got);
		if (seen > 0)
		{
			DD_EXPECT(t, r.time > prev);
		}
		prev = r.time;
		seen += 1;
	}
	DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
	cdb_test_iter_free(t, it);
	DD_EXPECT_EQ_U64(t, 5000, seen);
	cdb_fixture_close(t, &f);
}

static void range_scan_bounded(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint64_t i;
	uint32_t seen = 0;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	for (i = 0; i < 1000; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 99, i, 0, &i, sizeof i));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	it = cdb_test_scan(t, f.db, 99, 100, 199, 0);
	if (it == NULL)
	{
		return;
	}
	while (cdb_iter_next(it, &r))
	{
		DD_EXPECT(t, r.time >= 100 && r.time <= 199);
		seen += 1;
	}
	cdb_test_iter_free(t, it);
	DD_EXPECT_EQ_U64(t, 100, seen);
	cdb_fixture_close(t, &f);
}

static void multi_symbol(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint32_t i;
	uint32_t s;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	/* Interleaved. */
	for (i = 0; i < 500; ++i)
	{
		for (s = 1; s <= 5; ++s)
		{
			uint32_t v = s * 1000 + i;
			DD_EXPECT_OK(t, cdb_test_put(b, s, i, 0, &v, sizeof v));
		}
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	for (s = 1; s <= 5; ++s)
	{
		uint64_t count = 0;
		uint32_t n = 0;
		cdb_record r;
		cdb_iter* it;
		DD_EXPECT_OK(t, cdb_count(f.db, s, &count, NULL));
		DD_EXPECT_EQ_U64(t, 500, count);
		it = cdb_test_scan(t, f.db, s, 0, UINT64_MAX, 0);
		if (it == NULL)
		{
			return;
		}
		while (cdb_iter_next(it, &r))
		{
			uint32_t got = 0;
			memcpy(&got, r.value.p, sizeof got);
			DD_EXPECT_EQ_U64(t, s * 1000 + r.time, got);
			n += 1;
		}
		cdb_test_iter_free(t, it);
		DD_EXPECT_EQ_U64(t, 500, n);
	}
	cdb_fixture_close(t, &f);
}

static void min_max_count(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint64_t v = 7;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_count(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, 0, v);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_max_time(f.db, 1, &v, NULL));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_min_time(f.db, 1, &v, NULL));
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 100, 0, "a"));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 50, 0, "b"));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 200, 0, "c"));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 75, 0, "d"));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_count(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, 4, v);
	DD_EXPECT_OK(t, cdb_min_time(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, 50, v);
	DD_EXPECT_OK(t, cdb_max_time(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, 200, v);
	cdb_fixture_close(t, &f);
}

/* Whether a blocking scan of symbol is strictly ascending, counting its records into *n. */
static bool scan_ascending(dd_test* t, cdb_db* db, uint64_t symbol, uint32_t* n)
{
	cdb_iter* it = cdb_test_scan(t, db, symbol, 0, UINT64_MAX, 0);
	cdb_record r;
	uint64_t prev = 0;
	bool ok = true;
	*n = 0;
	if (it == NULL)
	{
		return false;
	}
	while (cdb_iter_next(it, &r))
	{
		if (*n > 0 && r.time <= prev)
		{
			ok = false;
		}
		prev = r.time;
		*n += 1;
	}
	cdb_test_iter_free(t, it);
	return ok;
}

static void out_of_order(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint32_t n = 0;
	uint64_t i;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	for (i = 1000; i > 0; --i)
	{
		uint64_t v = i - 1;
		DD_EXPECT_OK(t, cdb_test_put(b, 1, v, 0, &v, sizeof v));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT(t, scan_ascending(t, f.db, 1, &n));
	DD_EXPECT_EQ_U64(t, 1000, n);
	cdb_fixture_close(t, &f);
}

static void random_insert(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint32_t n = 0;
	uint32_t rng;
	uint32_t i;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	/* Even times first, then odd ones, one at a time, landing mid-leaf. */
	for (i = 0; i < 1000; ++i)
	{
		uint64_t v = (uint64_t)i * 2;
		DD_EXPECT_OK(t, cdb_test_put(b, 1, v, 0, &v, sizeof v));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	for (i = 0; i < 500; ++i)
	{
		uint64_t v;
		rng = (12345u + i) * 1664525u + 1013904223u;
		v = (uint64_t)((rng % 999) * 2 + 1);
		cdb_batch_clear(b);
		DD_EXPECT_OK(t, cdb_test_put(b, 1, v, 0, &v, sizeof v));
		(void)cdb_test_write(f.db, b); /* a repeated time is a duplicate, refused, which is fine here */
	}
	cdb_test_batch_free(t, b);
	DD_EXPECT(t, scan_ascending(t, f.db, 1, &n));
	DD_EXPECT(t, n >= 1000);
	cdb_fixture_close(t, &f);
}

static void large_dataset(dd_test* t)
{
	enum
	{
		N = 100000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint8_t tick[64];
	uint32_t i;
	uint32_t n = 0;
	uint64_t max = 0;
	cdb_stats stats;
	char note[160];
	clock_t start;
	double ingest;
	double scan;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	memset(tick, 0xAB, sizeof tick);
	start = clock();
	for (i = 0; i < N; ++i)
	{
		memcpy(tick, &i, sizeof i);
		DD_EXPECT_OK(t, cdb_test_put(b, 1, i, 0, tick, sizeof tick));
		if ((i + 1) % 10000 == 0)
		{
			if (!DD_EXPECT_OK(t, cdb_test_write(f.db, b)))
			{
				break;
			}
			cdb_batch_clear(b);
		}
	}
	ingest = (double)(clock() - start) / (double)CLOCKS_PER_SEC;
	cdb_test_batch_free(t, b);
	start = clock();
	it = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, 0);
	if (it == NULL)
	{
		return;
	}
	while (cdb_iter_next(it, &r))
	{
		uint32_t got = 0;
		if (!DD_EXPECT_EQ_U64(t, 64, r.value.len))
		{
			break;
		}
		memcpy(&got, r.value.p, sizeof got);
		DD_EXPECT_EQ_U64(t, r.time, got);
		n += 1;
	}
	cdb_test_iter_free(t, it);
	scan = (double)(clock() - start) / (double)CLOCKS_PER_SEC;
	DD_EXPECT_EQ_U64(t, N, n);
	DD_EXPECT_OK(t, cdb_max_time(f.db, 1, &max, NULL));
	DD_EXPECT_EQ_U64(t, N - 1, max);
	cdb_stats_get(f.db, &stats);
	(void)snprintf(note, sizeof note,
	               "%" PRIu32 " records: ingest %.3f s, scan %.3f s; %" PRIu64 " pages, %" PRIu64 " hits, %" PRIu64
	               " misses",
	               (uint32_t)N, ingest, scan, stats.total_pages, stats.cache_hits, stats.cache_misses);
	dd_test_note(t, note);
	cdb_fixture_close(t, &f);
}

static void batch_atomic_duplicate(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint64_t i;
	uint64_t before = 0;
	uint64_t after = 0;
	uint64_t dup = 50;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	for (i = 0; i < 100; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 1, i, 0, &i, sizeof i));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	DD_EXPECT_OK(t, cdb_count(f.db, 1, &before, NULL));
	DD_EXPECT_EQ_U64(t, 100, before);
	/* A duplicate buried in a new batch fails the whole batch. */
	cdb_batch_clear(b);
	for (i = 200; i < 250; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 1, i, 0, &i, sizeof i));
	}
	DD_EXPECT_OK(t, cdb_test_put(b, 1, 50, 0, &dup, sizeof dup));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_count(f.db, 1, &after, NULL));
	DD_EXPECT_EQ_U64(t, before, after);
	cdb_fixture_close(t, &f);
}

static void persistence_large(dd_test* t)
{
	enum
	{
		N = 20000
	};
	cdb_fixture f;
	cdb_batch* b;
	uint64_t i;
	uint64_t count = 0;
	uint32_t n = 0;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 7, i, 0, &i, sizeof i));
		if ((i + 1) % 5000 == 0)
		{
			DD_EXPECT_OK(t, cdb_test_write(f.db, b));
			cdb_batch_clear(b);
		}
	}
	cdb_test_batch_free(t, b);
	if (!cdb_fixture_reopen(t, &f, 0, false))
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
	DD_EXPECT_EQ_U64(t, N, count);
	DD_EXPECT(t, scan_ascending(t, f.db, 7, &n));
	DD_EXPECT_EQ_U64(t, N, n);
	cdb_fixture_close(t, &f);
}

static void readonly_no_create(dd_test* t)
{
	cdb_mem_fs fs;
	cdb_mem_fs_init(&fs, t->alloc);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, true));
	DD_EXPECT(t, !cdb_mem_fs_exists(&fs, cdb_test_db));
	DD_EXPECT_OK(t, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	DD_EXPECT_OK(t, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, true));
	cdb_mem_fs_free(&fs);
}

static void oversized_value_rejected(dd_test* t)
{
	static uint8_t big[70000];
	cdb_fixture f;
	cdb_batch* b;
	dd_view_u8 v;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	memset(big, 'x', sizeof big);
	DD_EXPECT_OK(t, cdb_test_put(b, 1, 1, 0, big, 60000));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_test_put(b, 1, 2, 0, big, 65001));
	DD_EXPECT_OK(t, cdb_test_put(b, 1, 3, 0, big, 65000));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT(t, cdb_test_get(f.db, 1, 3, 0, &v));
	DD_EXPECT_EQ_U64(t, 65000, v.len);
	cdb_fixture_close(t, &f);
}

/* Each symbol takes at least three pages - its root, a leaf and a node page - and one transaction holds them all
   dirty at once, so the cache is opened large enough. */
static void many_symbols(dd_test* t)
{
	enum
	{
		SYMBOLS = 300
	};
	cdb_fixture f;
	cdb_batch* b;
	uint64_t i;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, 2048))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		return;
	}
	for (i = 0; i < SYMBOLS; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, i + 1, 100, 0, &i, sizeof i));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	for (i = 0; i < SYMBOLS; ++i)
	{
		dd_view_u8 v;
		uint64_t got = 0;
		count = 7;
		DD_EXPECT_OK(t, cdb_count(f.db, i + 1, &count, NULL));
		DD_EXPECT_EQ_U64(t, 1, count);
		if (!DD_EXPECT(t, cdb_test_get(f.db, i + 1, 100, 0, &v)) || !DD_EXPECT_EQ_U64(t, 8, v.len))
		{
			break;
		}
		memcpy(&got, v.p, sizeof got);
		DD_EXPECT_EQ_U64(t, i, got);
	}
	count = 999;
	DD_EXPECT_OK(t, cdb_count(f.db, SYMBOLS + 9999, &count, NULL));
	DD_EXPECT_EQ_U64(t, 0, count);
	cdb_fixture_close(t, &f);
}

static void meta_out_zeroed_on_error(dd_test* t)
{
	cdb_fixture f;
	uint64_t min = 0xDEADBEEF;
	uint64_t max = 0xDEADBEEF;
	uint64_t count = 0xDEADBEEF;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_min_time(f.db, 42, &min, NULL));
	DD_EXPECT_EQ_U64(t, 0, min);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_max_time(f.db, 42, &max, NULL));
	DD_EXPECT_EQ_U64(t, 0, max);
	DD_EXPECT_OK(t, cdb_count(f.db, 42, &count, NULL));
	DD_EXPECT_EQ_U64(t, 0, count);
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"open_close_empty", open_close_empty},
	{"single_put_get", single_put_get},
	{"persistence", persistence},
	{"range_scan_sequential", range_scan_sequential},
	{"range_scan_bounded", range_scan_bounded},
	{"multi_symbol", multi_symbol},
	{"min_max_count", min_max_count},
	{"out_of_order", out_of_order},
	{"random_insert", random_insert},
	{"large_dataset", large_dataset},
	{"batch_atomic_duplicate", batch_atomic_duplicate},
	{"persistence_large", persistence_large},
	{"readonly_no_create", readonly_no_create},
	{"oversized_value_rejected", oversized_value_rejected},
	{"many_symbols", many_symbols},
	{"meta_out_zeroed_on_error", meta_out_zeroed_on_error},
};

const dd_test_suite cdb_basic_suite = {"basic", cases, sizeof cases / sizeof cases[0]};
