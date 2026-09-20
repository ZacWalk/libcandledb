/* keys_tests.c - seq under one timestamp, as-of lookups, the ends of the key space, metadata in a batch, and what a
   store reports about its symbols.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

static void seq_same_timestamp(dd_test* t)
{
	static const uint32_t order[8] = {5, 1, 7, 0, 3, 6, 2, 4};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint32_t i;
	uint32_t dup = 3;
	uint32_t expect = 0;
	uint64_t count = 0;
	dd_view_u8 v;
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
	/* Out of order, so they land mid-leaf. */
	for (i = 0; i < 8; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 42, 1000, order[i], &order[i], sizeof order[i]));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	/* The same (time, seq) is still a duplicate. */
	DD_EXPECT_OK(t, cdb_test_put(b, 42, 1000, 3, &dup, sizeof dup));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_count(f.db, 42, &count, NULL));
	DD_EXPECT_EQ_U64(t, 8, count);
	for (i = 0; i < 8; ++i)
	{
		uint32_t got = 99;
		if (!DD_EXPECT(t, cdb_test_get(f.db, 42, 1000, i, &v)) || !DD_EXPECT_EQ_U64(t, sizeof got, v.len))
		{
			break;
		}
		memcpy(&got, v.p, sizeof got);
		DD_EXPECT_EQ_U64(t, i, got);
	}
	/* The scan gives them in seq order. */
	it = cdb_test_scan(t, f.db, 42, 1000, 1000, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			DD_EXPECT_EQ_U64(t, 1000, r.time);
			if (!DD_EXPECT_EQ_U64(t, expect, r.seq))
			{
				break;
			}
			expect += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 8, expect);
	cdb_fixture_close(t, &f);
}

/* One timestamp across many leaves: the skip list's first_seq keeps every seq addressable. */
static void seq_spans_many_leaves(dd_test* t)
{
	enum
	{
		N = 5000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	cdb_stats stats;
	uint8_t payload[64];
	uint32_t s;
	uint32_t expect = 0;
	uint64_t v = 0;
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
	memset(payload, 0xAB, sizeof payload);
	for (s = 0; s < N; ++s)
	{
		memcpy(payload, &s, sizeof s);
		DD_EXPECT_OK(t, cdb_test_put(b, 9, 1000, s, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	cdb_stats_get(f.db, &stats);
	DD_EXPECT(t, stats.total_pages > 20);
	DD_EXPECT_OK(t, cdb_min_time(f.db, 9, &v, NULL));
	DD_EXPECT_EQ_U64(t, 1000, v);
	DD_EXPECT_OK(t, cdb_max_time(f.db, 9, &v, NULL));
	DD_EXPECT_EQ_U64(t, 1000, v);
	DD_EXPECT_OK(t, cdb_count(f.db, 9, &v, NULL));
	DD_EXPECT_EQ_U64(t, N, v);
	for (s = 0; s < N; s += 7)
	{
		dd_view_u8 got;
		if (!DD_EXPECT(t, cdb_test_get(f.db, 9, 1000, s, &got)) || !DD_EXPECT_EQ_U64(t, 64, got.len) ||
		    !DD_EXPECT(t, memcmp(got.p, &s, sizeof s) == 0))
		{
			break;
		}
	}
	it = cdb_test_scan(t, f.db, 9, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			if (!DD_EXPECT_EQ_U64(t, expect, r.seq))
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

static void as_of_lookup(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_found found;
	uint8_t value[16];
	dd_slice_u8 out = dd_slice_u8_make(value, sizeof value);
	uint64_t i;
	uint32_t k;
	uint64_t got = 0;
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
	for (i = 1; i <= 3; ++i)
	{
		uint64_t time = i * 1000;
		DD_EXPECT_OK(t, cdb_test_put(b, 5, time, 0, &time, sizeof time));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_get_le(f.db, 5, 500, out, &found, NULL));
	DD_EXPECT_OK(t, cdb_get_le(f.db, 5, 1000, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 1000, found.time);
	DD_EXPECT_EQ_U64(t, 8, found.len);
	memcpy(&got, value, sizeof got);
	DD_EXPECT_EQ_U64(t, 1000, got);
	DD_EXPECT_OK(t, cdb_get_le(f.db, 5, 2500, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 2000, found.time);
	DD_EXPECT_OK(t, cdb_get_le(f.db, 5, UINT64_MAX, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 3000, found.time);
	DD_EXPECT_OK(t, cdb_get_ge(f.db, 5, 500, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 1000, found.time);
	DD_EXPECT_OK(t, cdb_get_ge(f.db, 5, 2500, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 3000, found.time);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_get_ge(f.db, 5, 3001, out, &found, NULL));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_get_le(f.db, 77, 1000, out, &found, NULL));
	/* At a shared timestamp le takes the highest seq, and ge the lowest. */
	for (k = 0; k < 4; ++k)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 6, 500, k, &k, sizeof k));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_get_le(f.db, 6, 500, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 500, found.time);
	DD_EXPECT_EQ_U64(t, 3, found.seq);
	DD_EXPECT_OK(t, cdb_get_ge(f.db, 6, 500, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 500, found.time);
	DD_EXPECT_EQ_U64(t, 0, found.seq);
	cdb_fixture_close(t, &f);
}

/* Floors and ceilings that cross from one leaf to the next. */
static void as_of_across_leaves(dd_test* t)
{
	enum
	{
		N = 5000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_found found;
	uint8_t payload[64];
	uint8_t value[64];
	dd_slice_u8 out = dd_slice_u8_make(value, sizeof value);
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
	memset(payload, 0, sizeof payload);
	for (i = 1; i <= N; ++i)
	{
		uint64_t time = i * 1000;
		memcpy(payload, &time, sizeof time);
		DD_EXPECT_OK(t, cdb_test_put(b, 11, time, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	for (i = 1; i <= N; ++i)
	{
		/* Halfway into the gap: the floor is i, the ceiling i + 1. */
		uint64_t probe = i * 1000 + 500;
		uint64_t want = i * 1000;
		if (!DD_EXPECT_OK(t, cdb_get_le(f.db, 11, probe, out, &found, NULL)) ||
		    !DD_EXPECT_EQ_U64(t, want, found.time) || !DD_EXPECT(t, memcmp(value, &want, sizeof want) == 0))
		{
			break;
		}
		if (i < N && (!DD_EXPECT_OK(t, cdb_get_ge(f.db, 11, probe, out, &found, NULL)) ||
		              !DD_EXPECT_EQ_U64(t, (i + 1) * 1000, found.time)))
		{
			break;
		}
	}
	cdb_fixture_close(t, &f);
}

/* Symbol 0 is a symbol - a directory slot is empty by its root page, not its id - and both ends of the time range
   and of seq are keys. */
static void boundary_keys_and_values(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_found found;
	cdb_verify_report report;
	uint8_t value[16];
	dd_slice_u8 out = dd_slice_u8_make(value, sizeof value);
	dd_view_u8 v;
	uint64_t n = 0;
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
	DD_EXPECT_OK(t, cdb_test_put_text(b, 0, 0, 0, "zero"));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 0, 5, UINT32_MAX, "seqmax"));
	DD_EXPECT_OK(t, cdb_test_put(b, 0, 7, 0, NULL, 0));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 0, UINT64_MAX, 0, "max"));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT(t, cdb_test_value_is(f.db, 0, 0, 0, "zero"));
	DD_EXPECT(t, cdb_test_value_is(f.db, 0, UINT64_MAX, 0, "max"));
	DD_EXPECT(t, cdb_test_value_is(f.db, 0, 5, UINT32_MAX, "seqmax"));
	/* A zero-length value is a value, not a missing record. */
	DD_EXPECT(t, cdb_test_get(f.db, 0, 7, 0, &v));
	DD_EXPECT_EQ_U64(t, 0, v.len);
	DD_EXPECT_OK(t, cdb_get(f.db, 0, 7, 0, dd_slice_u8_make(NULL, 0), &found, NULL));
	DD_EXPECT_EQ_U64(t, 0, found.len);
	DD_EXPECT_OK(t, cdb_min_time(f.db, 0, &n, NULL));
	DD_EXPECT_EQ_U64(t, 0, n);
	DD_EXPECT_OK(t, cdb_max_time(f.db, 0, &n, NULL));
	DD_EXPECT_EQ_U64(t, UINT64_MAX, n);
	DD_EXPECT_OK(t, cdb_count(f.db, 0, &n, NULL));
	DD_EXPECT_EQ_U64(t, 4, n);
	/* Degenerate and empty ranges. */
	DD_EXPECT_EQ_U64(t, 4, cdb_test_scan_count(t, f.db, 0, 0, UINT64_MAX));
	DD_EXPECT_EQ_U64(t, 1, cdb_test_scan_count(t, f.db, 0, 7, 7));
	DD_EXPECT_EQ_U64(t, 0, cdb_test_scan_count(t, f.db, 0, 1, 4));
	DD_EXPECT_EQ_U64(t, 1, cdb_test_scan_count(t, f.db, 0, UINT64_MAX, UINT64_MAX));
	DD_EXPECT_EQ_U64(t, 1, cdb_test_scan_count(t, f.db, 0, 0, 0));
	DD_EXPECT_EQ_U64(t, 0, cdb_test_scan_count(t, f.db, 4242, 0, UINT64_MAX));
	/* As-of at the extremes. */
	DD_EXPECT_OK(t, cdb_get_le(f.db, 0, 0, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 0, found.time);
	DD_EXPECT_OK(t, cdb_get_le(f.db, 0, 6, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, 5, found.time);
	DD_EXPECT_OK(t, cdb_get_ge(f.db, 0, UINT64_MAX, out, &found, NULL));
	DD_EXPECT_EQ_U64(t, UINT64_MAX, found.time);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_get_le(f.db, 4242, UINT64_MAX, out, &found, NULL));
	if (!DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL)))
	{
		dd_test_note(t, report.first_error);
	}
	/* And all of it through the file. */
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_count(f.db, 0, &n, NULL));
		DD_EXPECT_EQ_U64(t, 4, n);
		DD_EXPECT_OK(t, cdb_max_time(f.db, 0, &n, NULL));
		DD_EXPECT_EQ_U64(t, UINT64_MAX, n);
		DD_EXPECT_EQ_U64(t, 4, cdb_test_scan_count(t, f.db, 0, 0, UINT64_MAX));
	}
	cdb_fixture_close(t, &f);
}

/* Whether key's metadata is exactly text. */
static bool meta_is(cdb_db* db, const char* key, const char* text)
{
	uint8_t value[64];
	size_t len = 0;
	if (cdb_get_meta(db, dd_string_cstr(key), dd_slice_u8_make(value, sizeof value), &len, NULL) != DD_OK)
	{
		return false;
	}
	return dd_view_u8_eq(dd_view_u8_make(value, len), dd_string_bytes(dd_string_cstr(text)));
}

static dd_status put_meta(cdb_batch* b, const char* key, const char* text)
{
	return cdb_batch_put_meta(b, dd_string_cstr(key), dd_string_bytes(dd_string_cstr(text)));
}

/* The ingest position commits with the data, or not at all. */
static void batch_meta_cursor(dd_test* t)
{
	static uint8_t big[CDB_META_CAPACITY];
	cdb_fixture f;
	cdb_batch* b;
	uint8_t value[8];
	size_t len = 0;
	uint64_t i;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_NOT_FOUND,
	                 cdb_get_meta(f.db, dd_string_cstr("cursor"), dd_slice_u8_make(value, sizeof value), &len, NULL));
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	for (i = 0; i < 5; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 21, i, 0, "tick"));
	}
	DD_EXPECT_OK(t, put_meta(b, "cursor", "offset-100"));
	DD_EXPECT_OK(t, put_meta(b, "source", "binance"));
	DD_EXPECT_EQ_U64(t, 5, cdb_batch_count(b));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT(t, meta_is(f.db, "cursor", "offset-100"));
	DD_EXPECT(t, meta_is(f.db, "source", "binance"));
	/* Too short a buffer: the length it needs, and the buffer untouched. */
	memset(value, '#', sizeof value);
	DD_EXPECT_STATUS(t, DD_TOO_SMALL,
	                 cdb_get_meta(f.db, dd_string_cstr("cursor"), dd_slice_u8_make(value, 4), &len, NULL));
	DD_EXPECT_EQ_U64(t, 10, len);
	DD_EXPECT_EQ_U64(t, '#', value[0]);
	/* A failing batch does not move the cursor. */
	DD_EXPECT_OK(t, cdb_test_put_text(b, 21, 0, 0, "dup"));
	DD_EXPECT_OK(t, put_meta(b, "cursor", "offset-999"));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT(t, meta_is(f.db, "cursor", "offset-100"));
	/* Writing a key again replaces it; an empty value erases it. */
	DD_EXPECT_OK(t, put_meta(b, "cursor", "offset-200"));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT(t, meta_is(f.db, "cursor", "offset-200"));
	DD_EXPECT(t, meta_is(f.db, "source", "binance"));
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("source"), dd_view_u8_make(NULL, 0)));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND,
	                 cdb_get_meta(f.db, dd_string_cstr("source"), dd_slice_u8_make(value, sizeof value), &len, NULL));
	/* A set past the capacity is refused, not cut short. */
	memset(big, 'x', sizeof big);
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("big"), dd_view_u8_make(big, sizeof big)));
	DD_EXPECT_STATUS(t, DD_LIMIT, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT(t, meta_is(f.db, "cursor", "offset-200"));
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT(t, meta_is(f.db, "cursor", "offset-200"));
		DD_EXPECT_OK(t, cdb_count(f.db, 21, &count, NULL));
		DD_EXPECT_EQ_U64(t, 5, count);
	}
	cdb_fixture_close(t, &f);
}

static void symbol_info_and_listing(dd_test* t)
{
	static const uint64_t symbols[3] = {100, 200, 300};
	static const uint64_t watch[4] = {100, 200, 300, 4242};
	cdb_fixture f;
	cdb_batch* b;
	cdb_symbol_info info;
	uint64_t latest[4] = {1, 1, 1, 1};
	uint64_t ids[8] = {0};
	bool seen[3] = {false, false, false};
	uint64_t txn0 = 0;
	uint64_t txn1 = 0;
	size_t total = 0;
	size_t i;
	size_t k;
	uint64_t n;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_txn_id(f.db, &txn0, NULL));
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	for (k = 0; k < 3; ++k)
	{
		for (n = 1; n <= 10; ++n)
		{
			DD_EXPECT_OK(t, cdb_test_put_text(b, symbols[k], n * (k + 1), 0, "v"));
		}
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_txn_id(f.db, &txn1, NULL));
	DD_EXPECT(t, txn1 > txn0);
	DD_EXPECT_OK(t, cdb_symbol_info_get(f.db, 200, &info, NULL));
	DD_EXPECT_EQ_U64(t, 10, info.record_count);
	DD_EXPECT_EQ_U64(t, 2, info.min_time);
	DD_EXPECT_EQ_U64(t, 20, info.max_time);
	DD_EXPECT(t, info.leaf_count >= 1);
	DD_EXPECT_EQ_U64(t, 0, info.record_size);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_symbol_info_get(f.db, 4242, &info, NULL));
	DD_EXPECT_EQ_U64(t, 0, info.record_count);
	DD_EXPECT_OK(t, cdb_max_times(f.db, cdb_test_u64s(watch, 4), cdb_test_u64s_out(latest, 4), NULL));
	DD_EXPECT_EQ_U64(t, 10, latest[0]);
	DD_EXPECT_EQ_U64(t, 20, latest[1]);
	DD_EXPECT_EQ_U64(t, 30, latest[2]);
	DD_EXPECT_EQ_U64(t, 0, latest[3]);
	DD_EXPECT_OK(t, cdb_list_symbols(f.db, cdb_test_u64s_out(NULL, 0), &total, NULL));
	DD_EXPECT_EQ_U64(t, 3, total);
	total = 0;
	DD_EXPECT_OK(t, cdb_list_symbols(f.db, cdb_test_u64s_out(ids, 8), &total, NULL));
	DD_EXPECT_EQ_U64(t, 3, total);
	for (i = 0; i < total && i < 8; ++i)
	{
		for (k = 0; k < 3; ++k)
		{
			if (ids[i] == symbols[k])
			{
				seen[k] = true;
			}
		}
	}
	DD_EXPECT(t, seen[0] && seen[1] && seen[2]);
	/* Too short a list: the true total, and the list untouched. */
	total = 0;
	ids[0] = 77;
	DD_EXPECT_STATUS(t, DD_TOO_SMALL, cdb_list_symbols(f.db, cdb_test_u64s_out(ids, 1), &total, NULL));
	DD_EXPECT_EQ_U64(t, 3, total);
	DD_EXPECT_EQ_U64(t, 77, ids[0]);
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"seq_same_timestamp", seq_same_timestamp},
	{"seq_spans_many_leaves", seq_spans_many_leaves},
	{"as_of_lookup", as_of_lookup},
	{"as_of_across_leaves", as_of_across_leaves},
	{"boundary_keys_and_values", boundary_keys_and_values},
	{"batch_meta_cursor", batch_meta_cursor},
	{"symbol_info_and_listing", symbol_info_and_listing},
};

const dd_test_suite cdb_keys_suite = {"keys", cases, sizeof cases / sizeof cases[0]};
