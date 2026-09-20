/* retention_tests.c - truncation, overwrites, deletes, range deletes and dropping a symbol.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

#include "cdb_base.h"

/* Writes [0, n) of symbol, its time as its 8-byte value, in batches of 5000. */
static bool seed_times(dd_test* t, cdb_db* db, uint64_t symbol, uint64_t n)
{
	cdb_batch* b = cdb_test_batch(t);
	uint64_t i;
	bool ok = b != NULL;
	for (i = 0; ok && i < n; ++i)
	{
		ok = DD_EXPECT_OK(t, cdb_test_put(b, symbol, i, 0, &i, sizeof i));
		if (ok && ((i + 1) % 5000 == 0 || i + 1 == n))
		{
			ok = DD_EXPECT_OK(t, cdb_test_write(db, b));
			cdb_batch_clear(b);
		}
	}
	cdb_test_batch_free(t, b);
	return ok;
}

static void truncate_before(dd_test* t)
{
	enum
	{
		N = 20000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint64_t v = 0;
	uint64_t prev = 9999;
	uint32_t n = 0;
	uint64_t again = 999;
	if (!cdb_fixture_open(t, &f, 0) || !seed_times(t, f.db, 1, N))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_truncate_before(f.db, 1, 10000, NULL));
	DD_EXPECT_OK(t, cdb_count(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, N - 10000, v);
	DD_EXPECT_OK(t, cdb_min_time(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, 10000, v);
	DD_EXPECT_OK(t, cdb_max_time(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, N - 1, v);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 1, 0, 0));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 1, 9999, 0));
	DD_EXPECT_OK(t, cdb_test_lookup(f.db, 1, 10000, 0));
	it = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, 0);
	if (it == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	while (cdb_iter_next(it, &r))
	{
		if (!DD_EXPECT(t, r.time > prev && r.time >= 10000))
		{
			break;
		}
		prev = r.time;
		n += 1;
	}
	cdb_test_iter_free(t, it);
	DD_EXPECT_EQ_U64(t, N - 10000, n);
	/* To the latest time: only the last record is left. */
	DD_EXPECT_OK(t, cdb_truncate_before(f.db, 1, N - 1, NULL));
	DD_EXPECT_OK(t, cdb_count(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, 1, v);
	/* Everything. */
	DD_EXPECT_OK(t, cdb_truncate_before(f.db, 1, UINT64_MAX, NULL));
	DD_EXPECT_OK(t, cdb_count(f.db, 1, &v, NULL));
	DD_EXPECT_EQ_U64(t, 0, v);
	/* And the symbol is usable again. */
	b = cdb_test_batch(t);
	if (b != NULL)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 1, 12345, 0, &again, sizeof again));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		cdb_test_batch_free(t, b);
	}
	DD_EXPECT_OK(t, cdb_test_lookup(f.db, 1, 12345, 0));
	cdb_fixture_close(t, &f);
}

static void truncate_persistence(dd_test* t)
{
	cdb_fixture f;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, 0) || !seed_times(t, f.db, 7, 5000))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_truncate_before(f.db, 7, 2500, NULL));
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
		DD_EXPECT_EQ_U64(t, 2500, count);
		DD_EXPECT_EQ_U64(t, 2500, cdb_test_scan_count(t, f.db, 7, 0, UINT64_MAX));
		DD_EXPECT_EQ_U64(t, 0, cdb_test_scan_count(t, f.db, 7, 0, 2499));
	}
	cdb_fixture_close(t, &f);
}

static void overwrite_correction(dd_test* t)
{
	static const char longer[] = "a much longer corrected value";
	cdb_fixture f;
	cdb_batch* b;
	uint64_t i;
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
	for (i = 0; i < 10; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 3, i, 0, "original"));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	/* Without the flag a restatement is still refused. */
	DD_EXPECT_OK(t, cdb_test_put_text(b, 3, 5, 0, "nope"));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	/* Shorter, equal and longer replacements, and an overwrite of a key not there, which inserts. */
	DD_EXPECT_OK(t, cdb_test_put_over(b, 3, 2, 0, "sh", 2));
	DD_EXPECT_OK(t, cdb_test_put_over(b, 3, 5, 0, "REPLACED", 8));
	DD_EXPECT_OK(t, cdb_test_put_over(b, 3, 7, 0, longer, sizeof longer - 1));
	DD_EXPECT_OK(t, cdb_test_put_over(b, 3, 99, 0, "inserted", 8));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT(t, cdb_test_value_is(f.db, 3, 2, 0, "sh"));
	DD_EXPECT(t, cdb_test_value_is(f.db, 3, 5, 0, "REPLACED"));
	DD_EXPECT(t, cdb_test_value_is(f.db, 3, 7, 0, longer));
	DD_EXPECT(t, cdb_test_value_is(f.db, 3, 8, 0, "original"));
	DD_EXPECT(t, cdb_test_value_is(f.db, 3, 99, 0, "inserted"));
	DD_EXPECT_OK(t, cdb_count(f.db, 3, &count, NULL));
	DD_EXPECT_EQ_U64(t, 11, count);
	/* The last write wins within one batch. */
	DD_EXPECT_OK(t, cdb_test_put_over(b, 3, 1, 0, "first", 5));
	DD_EXPECT_OK(t, cdb_test_put_over(b, 3, 1, 0, "second", 6));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT(t, cdb_test_value_is(f.db, 3, 1, 0, "second"));
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT(t, cdb_test_value_is(f.db, 3, 7, 0, longer));
	}
	cdb_fixture_close(t, &f);
}

static void delete_basic(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	cdb_found found;
	uint8_t value[16];
	uint64_t i;
	uint64_t v = 0;
	uint64_t seen = 0;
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
	DD_EXPECT_EQ_U64(t, 0, cdb_batch_count(b));
	for (i = 0; i < 10; ++i)
	{
		uint64_t time = i * 100;
		DD_EXPECT_OK(t, cdb_test_put(b, 4, time, 0, &time, sizeof time));
	}
	DD_EXPECT_EQ_U64(t, 10, cdb_batch_count(b));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	DD_EXPECT_EQ_U64(t, 10, cdb_batch_count(b)); /* a write does not clear the batch */
	cdb_batch_clear(b);
	DD_EXPECT_EQ_U64(t, 0, cdb_batch_count(b));
	/* Deleting a key that is not there is no error, nor is an unknown symbol. */
	DD_EXPECT_OK(t, cdb_batch_del(b, 4, 12345, 0));
	DD_EXPECT_OK(t, cdb_batch_del(b, 4444, 1, 0));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_count(f.db, 4, &v, NULL));
	DD_EXPECT_EQ_U64(t, 10, v);
	/* The first, the last and one in the middle. */
	DD_EXPECT_OK(t, cdb_batch_del(b, 4, 0, 0));
	DD_EXPECT_OK(t, cdb_batch_del(b, 4, 400, 0));
	DD_EXPECT_OK(t, cdb_batch_del(b, 4, 900, 0));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 4, 0, 0));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 4, 400, 0));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 4, 900, 0));
	DD_EXPECT_OK(t, cdb_test_lookup(f.db, 4, 300, 0));
	DD_EXPECT_OK(t, cdb_count(f.db, 4, &v, NULL));
	DD_EXPECT_EQ_U64(t, 7, v);
	DD_EXPECT_OK(t, cdb_min_time(f.db, 4, &v, NULL));
	DD_EXPECT_EQ_U64(t, 100, v);
	DD_EXPECT_OK(t, cdb_max_time(f.db, 4, &v, NULL));
	DD_EXPECT_EQ_U64(t, 800, v);
	/* As-of sees through the holes. */
	DD_EXPECT_OK(t, cdb_get_le(f.db, 4, 450, dd_slice_u8_make(value, sizeof value), &found, NULL));
	DD_EXPECT_EQ_U64(t, 300, found.time);
	it = cdb_test_scan(t, f.db, 4, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			DD_EXPECT(t, r.time != 0 && r.time != 400 && r.time != 900);
			seen += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 7, seen);
	cdb_fixture_close(t, &f);
}

static void delete_all_then_reinsert(dd_test* t)
{
	enum
	{
		N = 4000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	cdb_stats before;
	cdb_stats after;
	uint8_t payload[64];
	uint64_t i;
	uint64_t v = 1;
	uint64_t expect = 0;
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
	memset(payload, 7, sizeof payload);
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 8, i, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	cdb_stats_get(f.db, &before);
	DD_EXPECT(t, before.total_pages > 10);
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_batch_del(b, 8, i, 0));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_count(f.db, 8, &v, NULL));
	DD_EXPECT_EQ_U64(t, 0, v);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_min_time(f.db, 8, &v, NULL));
	DD_EXPECT_EQ_U64(t, 0, cdb_test_scan_count(t, f.db, 8, 0, UINT64_MAX));
	/* The emptied leaves went back to the free list, so refilling hardly grows the file. */
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 8, i * 2, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &after);
	DD_EXPECT(t, after.total_pages <= before.total_pages + 4);
	DD_EXPECT_OK(t, cdb_count(f.db, 8, &v, NULL));
	DD_EXPECT_EQ_U64(t, N, v);
	it = cdb_test_scan(t, f.db, 8, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			if (!DD_EXPECT_EQ_U64(t, expect * 2, r.time))
			{
				break;
			}
			expect += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, N, expect);
	cdb_fixture_close(t, &f);
}

static void delete_random_subset(dd_test* t)
{
	enum
	{
		N = 5000
	};
	static bool kept[N];
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint8_t payload[64];
	uint32_t i;
	uint32_t kept_count = 0;
	uint32_t next = 0;
	uint32_t seen = 0;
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
	memset(payload, 0, sizeof payload);
	for (i = 0; i < N; ++i)
	{
		memcpy(payload, &i, sizeof i);
		DD_EXPECT_OK(t, cdb_test_put(b, 12, (uint64_t)i * 10, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	for (i = 0; i < N; ++i)
	{
		kept[i] = (((i * 2654435761u) >> 13) & 1u) != 0;
		if (kept[i])
		{
			kept_count += 1;
		}
		else
		{
			DD_EXPECT_OK(t, cdb_batch_del(b, 12, (uint64_t)i * 10, 0));
		}
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_count(f.db, 12, &count, NULL));
	DD_EXPECT_EQ_U64(t, kept_count, count);
	it = cdb_test_scan(t, f.db, 12, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			while (next < N && !kept[next])
			{
				next += 1;
			}
			if (!DD_EXPECT(t, next < N) || !DD_EXPECT_EQ_U64(t, (uint64_t)next * 10, r.time) ||
			    !DD_EXPECT(t, r.value.len >= sizeof next && memcmp(r.value.p, &next, sizeof next) == 0))
			{
				break;
			}
			next += 1;
			seen += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, kept_count, seen);
	/* Point lookups on both sides. */
	for (i = 0; i < N; i += 13)
	{
		DD_EXPECT_STATUS(t, kept[i] ? DD_OK : DD_NOT_FOUND, cdb_test_lookup(f.db, 12, (uint64_t)i * 10, 0));
	}
	cdb_fixture_close(t, &f);
}

static void delete_range(dd_test* t)
{
	enum
	{
		N = 2000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint8_t payload[64];
	uint64_t i;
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
	memset(payload, 3, sizeof payload);
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 13, i * 10, 0, payload, sizeof payload));
	}
	/* Two events share 5000; both go. */
	DD_EXPECT_OK(t, cdb_test_put(b, 13, 5000, 1, payload, sizeof payload));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_delete_range(f.db, 13, 5000, 9990, NULL));
	/* 500 times in the range, and the second seq at 5000. */
	DD_EXPECT_OK(t, cdb_count(f.db, 13, &count, NULL));
	DD_EXPECT_EQ_U64(t, N + 1 - 501, count);
	it = cdb_test_scan(t, f.db, 13, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			if (!DD_EXPECT(t, r.time < 5000 || r.time > 9990))
			{
				break;
			}
		}
		cdb_test_iter_free(t, it);
	}
	/* The bounds are inclusive, and what is around them stays. */
	DD_EXPECT_OK(t, cdb_test_lookup(f.db, 13, 4990, 0));
	DD_EXPECT_OK(t, cdb_test_lookup(f.db, 13, 10000, 0));
	DD_EXPECT_OK(t, cdb_delete_range(f.db, 13, 5000, 9990, NULL));
	DD_EXPECT_OK(t, cdb_delete_range(f.db, 999, 0, 10, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_delete_range(f.db, 13, 100, 10, NULL));
	cdb_fixture_close(t, &f);
}

static void symbol_drop(dd_test* t)
{
	static const uint64_t symbols[3] = {200, 201, 202};
	cdb_fixture f;
	cdb_batch* b;
	cdb_stats before;
	cdb_stats freed;
	cdb_stats after;
	cdb_symbol_info info;
	cdb_verify_report report;
	uint8_t payload[64];
	size_t k;
	uint64_t i;
	size_t total = 0;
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
	memset(payload, 4, sizeof payload);
	for (k = 0; k < 3; ++k)
	{
		for (i = 0; i < 3000; ++i)
		{
			DD_EXPECT_OK(t, cdb_test_put(b, symbols[k], i, 0, payload, sizeof payload));
		}
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	cdb_stats_get(f.db, &before);
	DD_EXPECT_OK(t, cdb_symbol_drop(f.db, 201, NULL));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_symbol_drop(f.db, 201, NULL));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_symbol_drop(f.db, 999999, NULL));
	DD_EXPECT_OK(t, cdb_list_symbols(f.db, cdb_test_u64s_out(NULL, 0), &total, NULL));
	DD_EXPECT_EQ_U64(t, 2, total);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_symbol_info_get(f.db, 201, &info, NULL));
	DD_EXPECT_OK(t, cdb_count(f.db, 200, &count, NULL));
	DD_EXPECT_EQ_U64(t, 3000, count);
	DD_EXPECT_OK(t, cdb_count(f.db, 202, &count, NULL));
	DD_EXPECT_EQ_U64(t, 3000, count);
	if (!DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL)))
	{
		dd_test_note(t, report.first_error);
	}
	/* The dropped symbol's pages went to the free list, and the counter agrees with what verify walked. */
	cdb_stats_get(f.db, &freed);
	DD_EXPECT(t, freed.free_pages > 0);
	DD_EXPECT_EQ_U64(t, report.free_pages, freed.free_pages);
	/* Writing the symbol again reuses them instead of growing the file. */
	for (i = 0; i < 3000; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 201, i, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &after);
	DD_EXPECT(t, after.total_pages <= before.total_pages + 2);
	DD_EXPECT_OK(t, cdb_count(f.db, 201, &count, NULL));
	DD_EXPECT_EQ_U64(t, 3000, count);
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_list_symbols(f.db, cdb_test_u64s_out(NULL, 0), &total, NULL));
		DD_EXPECT_EQ_U64(t, 3, total);
	}
	cdb_fixture_close(t, &f);
}

/* Closes the fixture's store, makes every slot of the symbol directory a tombstone - each of a symbol of its own, or
   all of owner when it is not 0 - restamps the pages' checksums, and opens the store again. */
static bool directory_of_tombstones(dd_test* t, cdb_fixture* f, uint64_t owner)
{
	static const uint32_t tombstone = UINT32_C(0xFFFFFFFF);
	dd_slice_u8 file;
	uint64_t symbol = 1000000;
	uint32_t pg;
	uint32_t i;
	cdb_test_close(t, f->db);
	f->db = NULL;
	file = cdb_mem_fs_bytes(&f->fs, cdb_test_db);
	if (!DD_EXPECT(t, file.len >= (size_t)CDB_RESERVED_PAGES * CDB_PAGE_SIZE))
	{
		return false;
	}
	for (pg = CDB_SYMDIR_START; pg < (uint32_t)(CDB_SYMDIR_START + CDB_SYMDIR_PAGES); ++pg)
	{
		uint8_t* page = file.p + (size_t)pg * CDB_PAGE_SIZE;
		uint32_t crc;
		for (i = 0; i < (uint32_t)((CDB_PAGE_SIZE - 4) / 16); ++i)
		{
			uint64_t slot_symbol = owner != 0 ? owner : symbol++;
			memcpy(page + (size_t)i * 16, &slot_symbol, sizeof slot_symbol);
			memcpy(page + (size_t)i * 16 + 8, &tombstone, sizeof tombstone);
		}
		crc = cdb_crc32c_soft(dd_view_u8_make(page, CDB_PAGE_SIZE - 4));
		memcpy(page + CDB_PAGE_SIZE - 4, &crc, sizeof crc);
	}
	return cdb_fixture_reopen(t, f, 0, false);
}

/* A directory with no empty slot left, its every slot a dropped symbol's tombstone - another symbol's, or the new
   symbol's own - still takes a new symbol, and still answers a lookup of a missing one. */
static void full_directory_reuses_tombstones(dd_test* t)
{
	static const uint64_t owners[2] = {0, 7};
	size_t k;
	for (k = 0; k < 2; ++k)
	{
		cdb_fixture f;
		cdb_verify_report report;
		size_t total = 0;
		uint64_t count = 1;
		if (!cdb_fixture_open(t, &f, 0))
		{
			return;
		}
		if (directory_of_tombstones(t, &f, owners[k]))
		{
			DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
			DD_EXPECT_EQ_U64(t, 0, count);
			DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_symbol_drop(f.db, 7, NULL));
			DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 7, 0, 100));
			DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
			DD_EXPECT_EQ_U64(t, 100, count);
			DD_EXPECT_OK(t, cdb_list_symbols(f.db, cdb_test_u64s_out(NULL, 0), &total, NULL));
			DD_EXPECT_EQ_U64(t, 1, total);
			if (!DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL)))
			{
				dd_test_note(t, report.first_error);
			}
			if (cdb_fixture_reopen(t, &f, 0, true))
			{
				DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
				DD_EXPECT_EQ_U64(t, 100, count);
			}
		}
		cdb_fixture_close(t, &f);
	}
}

static void late_keys_and_large_replacements(dd_test* t)
{
	static const uint8_t old[40000] = {1};
	static const uint8_t big[CDB_MAX_VALUE] = {2};
	cdb_fixture f;
	cdb_batch* b;
	cdb_verify_report report;
	dd_view_u8 value;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	b = cdb_test_batch(t);
	if (b != NULL)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 20, 0, "old minimum"));
		DD_EXPECT_OK(t, cdb_test_put(b, 2, 10, 0, old, sizeof old));
		DD_EXPECT_OK(t, cdb_test_put(b, 3, 10, 0, old, 1000));
		DD_EXPECT_OK(t, cdb_test_put(b, 3, 30, 0, old, 1000));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		cdb_batch_clear(b);
		DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 10, 0, "new minimum"));
		DD_EXPECT_OK(t, cdb_test_put_over(b, 2, 10, 0, big, sizeof big));
		DD_EXPECT_OK(t, cdb_test_put(b, 3, 20, 0, big, sizeof big));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		if (cdb_fixture_reopen(t, &f, 0, false))
		{
			DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
			DD_EXPECT(t, cdb_test_value_is(f.db, 1, 10, 0, "new minimum"));
			DD_EXPECT_OK(t, cdb_count(f.db, 2, &count, NULL));
			DD_EXPECT_EQ_U64(t, 1, count);
			if (DD_EXPECT(t, cdb_test_get(f.db, 2, 10, 0, &value)))
			{
				DD_EXPECT(t, dd_view_u8_eq(value, dd_view_of(big, sizeof big)));
			}
			DD_EXPECT_EQ_U64(t, 3, cdb_test_scan_count(t, f.db, 3, 0, UINT64_MAX));
			if (DD_EXPECT(t, cdb_test_get(f.db, 3, 20, 0, &value)))
			{
				DD_EXPECT(t, dd_view_u8_eq(value, dd_view_of(big, sizeof big)));
			}
		}
		cdb_test_batch_free(t, b);
	}
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"truncate_before", truncate_before},
	{"truncate_persistence", truncate_persistence},
	{"overwrite_correction", overwrite_correction},
	{"late_keys_and_large_replacements", late_keys_and_large_replacements},
	{"delete_basic", delete_basic},
	{"delete_all_then_reinsert", delete_all_then_reinsert},
	{"delete_random_subset", delete_random_subset},
	{"delete_range", delete_range},
	{"symbol_drop", symbol_drop},
	{"full_directory_reuses_tombstones", full_directory_reuses_tombstones},
};

const dd_test_suite cdb_retention_suite = {"retention", cases, sizeof cases / sizeof cases[0]};
