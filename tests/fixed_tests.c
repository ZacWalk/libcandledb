/* fixed_tests.c - fixed-width symbols: their columnar leaves, cdb_read_range, edits, and a damaged leaf.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

/* A bar as a market-data store keeps one: 48 bytes. */
typedef struct test_bar
{
	double open;
	double high;
	double low;
	double close;
	uint64_t volume;
	uint64_t pad;
} test_bar;

static test_bar make_bar(uint32_t i)
{
	test_bar b;
	b.open = (double)i;
	b.high = (double)i + 1.0;
	b.low = (double)i - 1.0;
	b.close = (double)i + 0.5;
	b.volume = 1000u + (uint64_t)i;
	b.pad = 0;
	return b;
}

/* The store gives back the bytes it was given, so a bar is compared as bytes, not member by member, which would let
   -0.0 pass for 0.0. */
static bool same_bar(const void* got, test_bar want)
{
	return memcmp(got, &want, sizeof want) == 0; /* NOLINT(bugprone-suspicious-memory-comparison): bytes, on purpose */
}

/* Writes n bars of symbol, the ith at i * 60. */
static bool seed_bars(dd_test* t, cdb_db* db, uint64_t symbol, uint32_t n)
{
	cdb_batch* b = cdb_test_batch(t);
	uint32_t i;
	bool ok = b != NULL;
	for (i = 0; ok && i < n; ++i)
	{
		test_bar bar = make_bar(i);
		ok = DD_EXPECT_OK(t, cdb_test_put(b, symbol, (uint64_t)i * 60, 0, &bar, sizeof bar));
	}
	ok = ok && DD_EXPECT_OK(t, cdb_test_write(db, b));
	cdb_test_batch_free(t, b);
	return ok;
}

static void fixed_width_roundtrip(dd_test* t)
{
	enum
	{
		N = 6000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	cdb_symbol_info info;
	cdb_verify_report report;
	cdb_found found;
	test_bar value;
	uint8_t small[8] = {0};
	uint64_t count = 0;
	uint32_t i = 0;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_symbol_define(f.db, 70, (uint32_t)sizeof(test_bar), NULL));
	DD_EXPECT_OK(t, cdb_symbol_define(f.db, 70, (uint32_t)sizeof(test_bar), NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_define(f.db, 70, 32, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_define(f.db, 71, 0, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_define(f.db, 71, 1u << 20, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_define(f.db, 71, CDB_MAX_RECORD_SIZE + 1, NULL));
	DD_EXPECT_OK(t, cdb_symbol_define(f.db, 74, CDB_MAX_RECORD_SIZE, NULL));
	DD_EXPECT_OK(t, cdb_symbol_info_get(f.db, 70, &info, NULL));
	DD_EXPECT_EQ_U64(t, sizeof(test_bar), info.record_size);
	if (!seed_bars(t, f.db, 70, N))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	/* A value of the wrong size is refused, and the batch with it. */
	b = cdb_test_batch(t);
	if (b != NULL)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 70, 999999, 0, small, sizeof small));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_test_write(f.db, b));
		cdb_test_batch_free(t, b);
	}
	DD_EXPECT_OK(t, cdb_count(f.db, 70, &count, NULL));
	DD_EXPECT_EQ_U64(t, N, count);
	/* Lookups and as-of work as on a variable-width symbol. */
	DD_EXPECT_OK(t, cdb_get(f.db, 70, 300 * 60, 0, dd_slice_of(&value, sizeof value), &found, NULL));
	DD_EXPECT_EQ_U64(t, sizeof(test_bar), found.len);
	DD_EXPECT(t, same_bar(&value, make_bar(300)));
	DD_EXPECT_OK(t, cdb_get_le(f.db, 70, 300 * 60 + 30, dd_slice_of(&value, sizeof value), &found, NULL));
	DD_EXPECT_EQ_U64(t, 300 * 60, found.time);
	/* A buffer too short for the value: the length it needs, and the buffer untouched. */
	small[0] = 0x5A;
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_get(f.db, 70, 300 * 60, 0, dd_slice_of(small, sizeof small), &found, NULL));
	DD_EXPECT_EQ_U64(t, sizeof(test_bar), found.len);
	DD_EXPECT_EQ_U64(t, 0x5A, small[0]);
	it = cdb_test_scan(t, f.db, 70, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			if (!DD_EXPECT_EQ_U64(t, (uint64_t)i * 60, r.time) || !DD_EXPECT_EQ_U64(t, sizeof(test_bar), r.value.len) ||
			    !DD_EXPECT(t, same_bar(r.value.p, make_bar(i))))
			{
				break;
			}
			i += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, N, i);
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_symbol_info_get(f.db, 70, &info, NULL));
		DD_EXPECT_EQ_U64(t, sizeof(test_bar), info.record_size);
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	}
	cdb_fixture_close(t, &f);
}

static void read_range(dd_test* t)
{
	enum
	{
		N = 6000
	};
	static test_bar dst[N];
	cdb_fixture f;
	cdb_batch* b;
	size_t n = 0;
	uint32_t i;
	if (!cdb_fixture_open(t, &f, 0) ||
	    !DD_EXPECT_OK(t, cdb_symbol_define(f.db, 72, (uint32_t)sizeof(test_bar), NULL)) || !seed_bars(t, f.db, 72, N))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	/* Counting, with no room. */
	DD_EXPECT_OK(t, cdb_read_range(f.db, 72, 0, UINT64_MAX, dd_slice_u8_make(NULL, 0), &n, NULL));
	DD_EXPECT_EQ_U64(t, N, n);
	/* The whole range, over many leaves. */
	DD_EXPECT_OK(t, cdb_read_range(f.db, 72, 0, UINT64_MAX, dd_slice_of(dst, sizeof dst), &n, NULL));
	DD_EXPECT_EQ_U64(t, N, n);
	for (i = 0; i < N; ++i)
	{
		if (!DD_EXPECT(t, same_bar(&dst[i], make_bar(i))))
		{
			break;
		}
	}
	/* A bounded range, both ends included. */
	DD_EXPECT_OK(t, cdb_read_range(f.db, 72, 100 * 60, 199 * 60, dd_slice_of(dst, sizeof dst), &n, NULL));
	DD_EXPECT_EQ_U64(t, 100, n);
	DD_EXPECT(t, same_bar(&dst[0], make_bar(100)));
	DD_EXPECT(t, same_bar(&dst[99], make_bar(199)));
	/* One that starts between records. */
	DD_EXPECT_OK(t, cdb_read_range(f.db, 72, 100 * 60 + 1, 102 * 60, dd_slice_of(dst, sizeof dst), &n, NULL));
	DD_EXPECT_EQ_U64(t, 2, n);
	DD_EXPECT(t, same_bar(&dst[0], make_bar(101)));
	/* Too little room: how many there are, and the buffer untouched. */
	memset(dst, 0xEE, sizeof dst);
	n = 0;
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 cdb_read_range(f.db, 72, 0, UINT64_MAX, dd_slice_of(dst, 10 * sizeof dst[0]), &n, NULL));
	DD_EXPECT_EQ_U64(t, N, n);
	DD_EXPECT_EQ_U64(t, 0xEE, ((const uint8_t*)(const void*)dst)[0]);
	/* An empty range, an unknown symbol and a reversed range. */
	DD_EXPECT_OK(t, cdb_read_range(f.db, 72, 1, 2, dd_slice_of(dst, sizeof dst), &n, NULL));
	DD_EXPECT_EQ_U64(t, 0, n);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_read_range(f.db, 9999, 0, 10, dd_slice_of(dst, sizeof dst), &n, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_read_range(f.db, 72, 10, 0, dd_slice_of(dst, sizeof dst), &n, NULL));
	/* A variable-width symbol is refused rather than misread. */
	b = cdb_test_batch(t);
	if (b != NULL)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 73, 1, 0, "abc"));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		cdb_test_batch_free(t, b);
	}
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 cdb_read_range(f.db, 73, 0, UINT64_MAX, dd_slice_of(dst, sizeof dst), &n, NULL));
	cdb_fixture_close(t, &f);
}

static void fixed_width_edits_and_density(dd_test* t)
{
	enum
	{
		N = 5000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_symbol_info fixed;
	cdb_symbol_info variable;
	cdb_verify_report report;
	test_bar fixed_up = make_bar(999999);
	test_bar got;
	cdb_found found;
	uint32_t i;
	uint64_t count = 0;
	size_t n = 0;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_symbol_define(f.db, 80, (uint32_t)sizeof(test_bar), NULL)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	for (i = 0; i < N; ++i)
	{
		test_bar bar = make_bar(i);
		DD_EXPECT_OK(t, cdb_test_put(b, 80, i / 2, i % 2, &bar, sizeof bar)); /* ties */
		DD_EXPECT_OK(t, cdb_test_put(b, 81, i / 2, i % 2, &bar, sizeof bar)); /* variable-width */
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_symbol_info_get(f.db, 80, &fixed, NULL));
	DD_EXPECT_OK(t, cdb_symbol_info_get(f.db, 81, &variable, NULL));
	DD_EXPECT(t, fixed.leaf_count < variable.leaf_count);
	/* A correction and deletes on a fixed-width symbol; (11, 0) is not among the keys deleted. */
	DD_EXPECT_OK(t, cdb_test_put_over(b, 80, 11, 0, &fixed_up, sizeof fixed_up));
	for (i = 0; i < N; i += 5)
	{
		DD_EXPECT_OK(t, cdb_batch_del(b, 80, i / 2, i % 2));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_get(f.db, 80, 11, 0, dd_slice_of(&got, sizeof got), &found, NULL));
	DD_EXPECT(t, same_bar(&got, fixed_up));
	DD_EXPECT_OK(t, cdb_truncate_before(f.db, 80, 500, NULL));
	DD_EXPECT_OK(t, cdb_delete_range(f.db, 80, 1000, 1100, NULL));
	if (!DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL)))
	{
		dd_test_note(t, report.first_error);
	}
	/* What cdb_read_range counts agrees with the symbol's count. */
	DD_EXPECT_OK(t, cdb_count(f.db, 80, &count, NULL));
	DD_EXPECT_OK(t, cdb_read_range(f.db, 80, 0, UINT64_MAX, dd_slice_u8_make(NULL, 0), &n, NULL));
	DD_EXPECT_EQ_U64(t, count, n);
	cdb_fixture_close(t, &f);
}

static void read_range_reports_corrupt_page(dd_test* t)
{
	cdb_fixture f;
	size_t n = 0;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_symbol_define(f.db, 73, 16, NULL)) ||
	    !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 73, 0, 500)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_read_range(f.db, 73, 0, UINT64_MAX, dd_slice_u8_make(NULL, 0), &n, NULL));
	DD_EXPECT_EQ_U64(t, 500, n);
	cdb_test_close(t, f.db);
	f.db = NULL;
	/* Page 18 is the symbol's root, 19 its first and only leaf. */
	DD_EXPECT(t, cdb_mem_fs_damage(&f.fs, cdb_test_db, CDB_RESERVED_PAGES + 1, 3000));
	f.db = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	if (f.db != NULL)
	{
		cdb_diagnostic d;
		n = 12345;
		DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_read_range(f.db, 73, 0, UINT64_MAX, dd_slice_u8_make(NULL, 0), &n, NULL));
		cdb_db_last_error(f.db, &d);
		DD_EXPECT_EQ_U64(t, CDB_RESERVED_PAGES + 1, d.page);
	}
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"fixed_width_roundtrip", fixed_width_roundtrip},
	{"read_range", read_range},
	{"fixed_width_edits_and_density", fixed_width_edits_and_density},
	{"read_range_reports_corrupt_page", read_range_reports_corrupt_page},
};

const dd_test_suite cdb_fixed_suite = {"fixed", cases, sizeof cases / sizeof cases[0]};
