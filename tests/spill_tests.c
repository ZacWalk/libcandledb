/* spill_tests.c - torn meta pages, dirty pages spilled mid-transaction, rollbacks, and two handles on one file.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

/* Zeroes count pages of the file from page first; false when the file is shorter. */
static bool zero_pages(cdb_mem_fs* fs, uint32_t first, uint32_t count)
{
	dd_slice_u8 bytes = cdb_mem_fs_bytes(fs, cdb_test_db);
	size_t at = (size_t)first * CDB_PAGE_SIZE;
	size_t len = (size_t)count * CDB_PAGE_SIZE;
	if (bytes.len < at + len)
	{
		return false;
	}
	memset(bytes.p + at, 0, len);
	return true;
}

/* Whether (symbol, time) holds the 8-byte value want. */
static bool u64_at(cdb_db* db, uint64_t symbol, uint64_t time, uint64_t want)
{
	dd_view_u8 v;
	uint64_t got = 0;
	if (!cdb_test_get(db, symbol, time, 0, &v) || v.len != sizeof got)
	{
		return false;
	}
	memcpy(&got, v.p, sizeof got);
	return got == want;
}

/* Queues [from, to) of symbol, each value time * scale + offset. */
static bool queue_u64s(dd_test* t, cdb_batch* b, uint64_t symbol, uint64_t from, uint64_t to, uint64_t scale,
                       uint64_t offset)
{
	uint64_t i;
	for (i = from; i < to; ++i)
	{
		uint64_t v = i * scale + offset;
		if (!DD_EXPECT_OK(t, cdb_test_put(b, symbol, i, 0, &v, sizeof v)))
		{
			return false;
		}
	}
	return true;
}

static void crash_safety_torn_meta(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint64_t v = 999;
	uint64_t count = 0;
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
	(void)queue_u64s(t, b, 7, 0, 1000, 1, 0);
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	/* A second commit, so the other meta page is the active one. */
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_test_put(b, 7, 9999, 0, &v, sizeof v));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_test_close(t, f.db);
	f.db = NULL;
	/* Zero meta A: whichever was active, one valid meta page is left, and the store opens on it, consistent. */
	DD_EXPECT(t, zero_pages(&f.fs, CDB_META_A_PAGE, 1));
	f.db = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	if (f.db != NULL)
	{
		DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
		DD_EXPECT(t, count == 1000 || count == 1001);
		DD_EXPECT(t, u64_at(f.db, 7, 500, 500));
		cdb_test_close(t, f.db);
		f.db = NULL;
	}
	/* Both: the open fails, and does not crash. */
	DD_EXPECT(t, zero_pages(&f.fs, CDB_META_A_PAGE, 2));
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false));
	cdb_fixture_close(t, &f);
}

/* One symbol, many records: far more fresh leaves than a 16-page cache holds, which it spills to commit. */
static void dirty_spill_succeeds(dd_test* t)
{
	enum
	{
		N = 50000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_stats stats;
	uint64_t i;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	(void)queue_u64s(t, b, 7, 0, N, 1, 0);
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &stats);
	DD_EXPECT(t, stats.cache_spills > 0);
	for (i = 0; i < N; i += 1000)
	{
		if (!DD_EXPECT(t, u64_at(f.db, 7, i, i)))
		{
			break;
		}
	}
	cdb_fixture_close(t, &f);
}

static void spill_persists_across_reopen(dd_test* t)
{
	enum
	{
		N = 50000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_stats stats;
	uint64_t i;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	(void)queue_u64s(t, b, 7, 0, N, 1000, 0);
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &stats);
	DD_EXPECT(t, stats.cache_spills > 0);
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
		DD_EXPECT_EQ_U64(t, N, count);
		for (i = 0; i < N; i += 997)
		{
			if (!DD_EXPECT(t, u64_at(f.db, 7, i, i * 1000)))
			{
				break;
			}
		}
	}
	cdb_fixture_close(t, &f);
}

/* A batch that spills and then aborts on a duplicate - the sentinel's symbol sorts last, so the abort comes after the
   spilling - leaves the store as it was: spilled bytes are never reachable from the active meta page. */
static void spill_with_rollback(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_stats before;
	cdb_stats after;
	uint64_t sentinel = UINT64_C(0xDEADBEEF);
	uint64_t zero = 0;
	uint64_t count_before = 0;
	uint64_t count_after = 0;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	(void)queue_u64s(t, b, 7, 0, 100, 1, 0);
	DD_EXPECT_OK(t, cdb_test_put(b, 999999, 1, 0, &sentinel, sizeof sentinel));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_count(f.db, 7, &count_before, NULL));
	DD_EXPECT_EQ_U64(t, 100, count_before);
	cdb_stats_get(f.db, &before);
	(void)queue_u64s(t, b, 7, 100, 50000, 1, 0);
	DD_EXPECT_OK(t, cdb_test_put(b, 999999, 1, 0, &zero, sizeof zero));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &after);
	DD_EXPECT(t, after.cache_spills > before.cache_spills);
	DD_EXPECT_OK(t, cdb_count(f.db, 7, &count_after, NULL));
	DD_EXPECT_EQ_U64(t, count_before, count_after);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 7, 25000, 0));
	DD_EXPECT(t, u64_at(f.db, 7, 50, 50));
	DD_EXPECT(t, u64_at(f.db, 999999, 1, sentinel));
	cdb_fixture_close(t, &f);
}

/* A writer spills and commits; a reader on its own handle sees the baseline before and the whole commit after. */
static void spill_concurrent_reader(dd_test* t)
{
	enum
	{
		N = 50000
	};
	cdb_fixture f;
	cdb_db* reader;
	cdb_batch* b;
	cdb_stats stats;
	uint64_t one = 1;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_test_put(b, 7, 100, 0, &one, sizeof one));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	reader = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	if (reader == NULL)
	{
		cdb_test_batch_free(t, b);
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_count(reader, 7, &count, NULL));
	DD_EXPECT_EQ_U64(t, 1, count);
	(void)queue_u64s(t, b, 7, 1000, 1000 + N, 1, 6000);
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &stats);
	DD_EXPECT(t, stats.cache_spills > 0);
	DD_EXPECT_OK(t, cdb_count(reader, 7, &count, NULL));
	DD_EXPECT_EQ_U64(t, N + 1, count);
	DD_EXPECT(t, u64_at(reader, 7, 25000, 25000 + 6000));
	cdb_test_close(t, reader);
	cdb_fixture_close(t, &f);
}

/* A rolled-back spilling batch leaves what a crash before its commit would: pages in the file that no meta page
   reaches. After a reopen they stay unreachable. */
static void spill_aborted_then_reopen(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_stats stats;
	uint64_t v = 42;
	uint64_t zero = 0;
	uint64_t count = 99;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_test_put(b, 7, 1, 0, &v, sizeof v));
	DD_EXPECT_OK(t, cdb_test_put(b, 999999, 1, 0, &v, sizeof v));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	(void)queue_u64s(t, b, 7, 100, 50100, 1, 4900);
	DD_EXPECT_OK(t, cdb_test_put(b, 999999, 1, 0, &zero, sizeof zero));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &stats);
	DD_EXPECT(t, stats.cache_spills > 0);
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT(t, u64_at(f.db, 7, 1, 42));
		DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
		DD_EXPECT_EQ_U64(t, 1, count);
		DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 7, 25000, 0));
	}
	cdb_fixture_close(t, &f);
}

/* Two handles on one file, as two processes have: the reader sees each of the writer's commits. */
static void multiprocess_basic(dd_test* t)
{
	cdb_fixture f;
	cdb_db* writer;
	cdb_db* reader;
	cdb_batch* b;
	uint64_t v = 1;
	uint64_t i;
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
	DD_EXPECT_OK(t, cdb_test_put(b, 1, 100, 0, &v, sizeof v));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_close(t, f.db);
	f.db = NULL;
	writer = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	reader = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	for (i = 0; writer != NULL && reader != NULL && i < 100; ++i)
	{
		uint64_t value = i + 1000;
		uint64_t max = 0;
		cdb_batch_clear(b);
		DD_EXPECT_OK(t, cdb_test_put(b, 1, i + 200, 0, &value, sizeof value));
		if (!DD_EXPECT_OK(t, cdb_test_write(writer, b)) || !DD_EXPECT_OK(t, cdb_max_time(reader, 1, &max, NULL)) ||
		    !DD_EXPECT_EQ_U64(t, i + 200, max) || !DD_EXPECT(t, u64_at(reader, 1, i + 200, value)))
		{
			break;
		}
	}
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	cdb_test_batch_free(t, b);
	cdb_test_close(t, reader);
	cdb_test_close(t, writer);
	cdb_fixture_close(t, &f);
}

static void rollback_preserves_recycled_page(dd_test* t)
{
	static const uint8_t payload[50000] = {0};
	cdb_fixture f;
	cdb_batch* b;
	cdb_stats stats;
	cdb_verify_report report;
	uint64_t i;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b != NULL)
	{
		cdb_diagnostic diagnostic;
		DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 1, 0, "keep"));
		DD_EXPECT_OK(t, cdb_test_put_text(b, 3, 1, 0, "sentinel"));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		cdb_batch_clear(b);
		DD_EXPECT_OK(t, cdb_batch_del(b, 1, 1, 0));
		for (i = 0; i < 40; ++i)
		{
			DD_EXPECT_OK(t, cdb_test_put(b, 2, i, 0, payload, sizeof payload));
		}
		DD_EXPECT_OK(t, cdb_test_put_text(b, 3, 1, 0, "duplicate"));
		cdb_mem_fs_fault(&f.fs, CDB_MEM_WRITE, 1);
		DD_EXPECT_STATUS(t, DD_IO, cdb_test_write(f.db, b));
		cdb_db_last_error(f.db, &diagnostic);
		DD_EXPECT_EQ_U64(t, 5, diagnostic.os_error);
		cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
		DD_EXPECT(t, cdb_test_value_is(f.db, 1, 1, 0, "keep"));
		DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
		cdb_stats_get(f.db, &stats);
		DD_EXPECT(t, stats.cache_spills != 0);
		DD_EXPECT(t, cdb_test_value_is(f.db, 1, 1, 0, "keep"));
		if (cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, true))
		{
			DD_EXPECT(t, cdb_test_value_is(f.db, 1, 1, 0, "keep"));
			DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 2, 0, 0));
			DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
		}
		cdb_test_batch_free(t, b);
	}
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"crash_safety_torn_meta", crash_safety_torn_meta},
	{"dirty_spill_succeeds", dirty_spill_succeeds},
	{"spill_persists_across_reopen", spill_persists_across_reopen},
	{"spill_with_rollback", spill_with_rollback},
	{"rollback_preserves_recycled_page", rollback_preserves_recycled_page},
	{"spill_concurrent_reader", spill_concurrent_reader},
	{"spill_aborted_then_reopen", spill_aborted_then_reopen},
	{"multiprocess_basic", multiprocess_basic},
};

const dd_test_suite cdb_spill_suite = {"spill", cases, sizeof cases / sizeof cases[0]};
