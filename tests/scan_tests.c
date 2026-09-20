/* scan_tests.c - blocking and non-blocking scans, batches of records, merged replays, reverse walks, seeks, and a
   scan that cannot start.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

/* Writes n records of symbol at (i / 2, i % 2), each of width bytes starting with i. */
static bool seed_pairs(dd_test* t, cdb_db* db, uint64_t symbol, uint32_t n, size_t width)
{
	uint8_t payload[64];
	cdb_batch* b = cdb_test_batch(t);
	uint32_t i;
	bool ok = b != NULL && width <= sizeof payload && width >= sizeof i;
	memset(payload, 0, sizeof payload);
	for (i = 0; ok && i < n; ++i)
	{
		memcpy(payload, &i, sizeof i);
		ok = DD_EXPECT_OK(t, cdb_test_put(b, symbol, i / 2, i % 2, payload, width));
	}
	ok = ok && DD_EXPECT_OK(t, cdb_test_write(db, b));
	cdb_test_batch_free(t, b);
	return ok;
}

static void scan_nonblocking_matches_blocking(dd_test* t)
{
	enum
	{
		N = 5000
	};
	cdb_fixture f;
	cdb_iter* it;
	cdb_record r;
	uint32_t pass;
	uint32_t seen = 0;
	if (!cdb_fixture_open(t, &f, 0) || !seed_pairs(t, f.db, 30, N, 48))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	/* The same records in the same order, with the lock held throughout and without. */
	for (pass = 0; pass < 2; ++pass)
	{
		uint32_t i = 0;
		it = cdb_test_scan(t, f.db, 30, 0, UINT64_MAX, pass != 0 ? (uint32_t)CDB_SCAN_NONBLOCKING : 0u);
		if (it == NULL)
		{
			break;
		}
		while (cdb_iter_next(it, &r))
		{
			if (!DD_EXPECT_EQ_U64(t, i / 2, r.time) || !DD_EXPECT_EQ_U64(t, i % 2, r.seq) ||
			    !DD_EXPECT_EQ_U64(t, 48, r.value.len) || !DD_EXPECT(t, memcmp(r.value.p, &i, sizeof i) == 0))
			{
				break;
			}
			i += 1;
		}
		cdb_test_iter_free(t, it);
		DD_EXPECT_EQ_U64(t, N, i);
	}
	/* A bounded range is the same in both. */
	it = cdb_test_scan(t, f.db, 30, 100, 200, CDB_SCAN_NONBLOCKING);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			DD_EXPECT(t, r.time >= 100 && r.time <= 200);
			seen += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 202, seen);
	cdb_fixture_close(t, &f);
}

/* A non-blocking scan lets a commit through on the very handle it reads, which a blocking one would deadlock. */
static void scan_nonblocking_allows_writer(dd_test* t)
{
	enum
	{
		N = 5000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint8_t payload[64];
	uint64_t i;
	uint64_t count = 0;
	uint64_t prev = 99;
	uint64_t stored = 0;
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
	memset(payload, 1, sizeof payload);
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 30, i, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	it = cdb_test_scan(t, f.db, 30, 0, UINT64_MAX, CDB_SCAN_NONBLOCKING);
	if (it == NULL)
	{
		cdb_test_batch_free(t, b);
		cdb_fixture_close(t, &f);
		return;
	}
	while (count < 100 && cdb_iter_next(it, &r))
	{
		DD_EXPECT_EQ_U64(t, count, r.time);
		count += 1;
	}
	DD_EXPECT_EQ_U64(t, 100, count);
	for (i = 10000; i < 11000; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 30, i, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_batch_del(b, 30, 2000, 0));                       /* ahead of the cursor */
	DD_EXPECT_OK(t, cdb_test_put(b, 30, 50, 1, payload, sizeof payload)); /* behind it */
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	while (cdb_iter_next(it, &r))
	{
		if (!DD_EXPECT(t, r.time > prev) || !DD_EXPECT(t, r.time != 2000))
		{
			break;
		}
		prev = r.time;
		count += 1;
	}
	DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
	cdb_test_iter_free(t, it);
	/* 5000, less the one deleted, and the 1000 appended; the record put behind the cursor is not revisited. */
	DD_EXPECT_EQ_U64(t, 5999, count);
	DD_EXPECT_OK(t, cdb_count(f.db, 30, &stored, NULL));
	DD_EXPECT_EQ_U64(t, 6000, stored);
	cdb_fixture_close(t, &f);
}

static void iter_next_batch(dd_test* t)
{
	enum
	{
		N = 3000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record records[64];
	cdb_record_slice out;
	uint8_t payload[32];
	uint32_t i;
	uint32_t pass;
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
		DD_EXPECT_OK(t, cdb_test_put(b, 31, (uint64_t)i * 3, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	out.p = records;
	out.len = 64;
	for (pass = 0; pass < 2; ++pass)
	{
		size_t n;
		size_t total = 0;
		uint32_t expect = 0;
		bool ok = true;
		it = cdb_test_scan(t, f.db, 31, 0, UINT64_MAX, pass != 0 ? (uint32_t)CDB_SCAN_NONBLOCKING : 0u);
		if (it == NULL)
		{
			break;
		}
		while (ok && (n = cdb_iter_next_batch(it, out)) > 0)
		{
			size_t k;
			for (k = 0; ok && k < n; ++k)
			{
				ok = DD_EXPECT_EQ_U64(t, (uint64_t)expect * 3, records[k].time) &&
				     DD_EXPECT_EQ_U64(t, 0, records[k].seq) && DD_EXPECT_EQ_U64(t, 31, records[k].symbol) &&
				     DD_EXPECT_EQ_U64(t, sizeof payload, records[k].value.len) &&
				     DD_EXPECT(t, memcmp(records[k].value.p, &expect, sizeof expect) == 0);
				expect += 1;
			}
			total += n;
		}
		cdb_test_iter_free(t, it);
		DD_EXPECT_EQ_U64(t, N, total);
	}
	/* An empty range yields nothing, rather than looping. */
	it = cdb_test_scan(t, f.db, 31, 1, 2, 0);
	if (it != NULL)
	{
		out.len = 1;
		DD_EXPECT_EQ_U64(t, 0, cdb_iter_next_batch(it, out));
		cdb_test_iter_free(t, it);
	}
	cdb_fixture_close(t, &f);
}

static void scan_multi_merge(dd_test* t)
{
	enum
	{
		PER = 1000,
		TOTAL = PER * 3
	};
	static const uint64_t symbols[3] = {101, 202, 303};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	cdb_record records[8];
	cdb_record_slice out;
	uint8_t payload[40];
	uint32_t i;
	size_t n;
	size_t total = 0;
	uint64_t expect = 1000;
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
	/* Interleaved, so the merge alternates on every record. */
	memset(payload, 0, sizeof payload);
	for (i = 0; i < TOTAL; ++i)
	{
		memcpy(payload, &i, sizeof i);
		DD_EXPECT_OK(t, cdb_test_put(b, symbols[i % 3], i, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	it = cdb_test_scan_merge(t, f.db, symbols, 3, 0, UINT64_MAX, 0);
	if (it == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	i = 0;
	while (cdb_iter_next(it, &r))
	{
		if (!DD_EXPECT_EQ_U64(t, i, r.time) || !DD_EXPECT_EQ_U64(t, symbols[i % 3], r.symbol) ||
		    !DD_EXPECT_EQ_U64(t, sizeof payload, r.value.len) || !DD_EXPECT(t, memcmp(r.value.p, &i, sizeof i) == 0))
		{
			break;
		}
		i += 1;
	}
	cdb_test_iter_free(t, it);
	DD_EXPECT_EQ_U64(t, TOTAL, i);
	/* A bounded range, in batches. */
	it = cdb_test_scan_merge(t, f.db, symbols, 3, 1000, 1010, 0);
	if (it != NULL)
	{
		out.p = records;
		out.len = 8;
		while ((n = cdb_iter_next_batch(it, out)) > 0)
		{
			size_t k;
			for (k = 0; k < n; ++k)
			{
				DD_EXPECT_EQ_U64(t, expect, records[k].time);
				DD_EXPECT_EQ_U64(t, symbols[expect % 3], records[k].symbol);
				expect += 1;
			}
			total += n;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 11, total);
	cdb_fixture_close(t, &f);
}

/* Merged count of a scan of symbols over [lo, hi]; SIZE_MAX when it cannot start. */
static size_t merge_count(dd_test* t, cdb_db* db, const uint64_t* symbols, size_t count, uint64_t lo, uint64_t hi,
                          uint64_t only)
{
	cdb_iter* it = cdb_test_scan_merge(t, db, symbols, count, lo, hi, 0);
	cdb_record r;
	size_t n = 0;
	if (it == NULL)
	{
		return SIZE_MAX;
	}
	while (cdb_iter_next(it, &r))
	{
		if (only == 0 || r.symbol == only)
		{
			n += 1;
		}
	}
	cdb_test_iter_free(t, it);
	return n;
}

static void scan_multi_ties_and_edges(dd_test* t)
{
	/* Three venues printing at the very same nanosecond, listed out of order. */
	static const uint64_t symbols[3] = {303, 101, 202};
	static const uint64_t want_symbol[6] = {101, 202, 303, 101, 202, 303};
	static const uint32_t want_seq[6] = {0, 0, 0, 1, 1, 1};
	static const uint64_t mixed[3] = {999999, 101, 888888};
	static const uint64_t none[2] = {777, 778};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	size_t k;
	size_t i = 0;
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
	for (k = 0; k < 3; ++k)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, symbols[k], 5000, 0, &symbols[k], sizeof symbols[k]));
		DD_EXPECT_OK(t, cdb_test_put(b, symbols[k], 5000, 1, &symbols[k], sizeof symbols[k]));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	/* Ties break on seq, then on the symbol, ascending. */
	it = cdb_test_scan_merge(t, f.db, symbols, 3, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			if (!DD_EXPECT(t, i < 6) || !DD_EXPECT_EQ_U64(t, 5000, r.time) ||
			    !DD_EXPECT_EQ_U64(t, want_symbol[i], r.symbol) || !DD_EXPECT_EQ_U64(t, want_seq[i], r.seq))
			{
				break;
			}
			i += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 6, i);
	/* No symbols; unknown ones skipped among known ones; all unknown; a range that excludes everything. */
	DD_EXPECT_EQ_U64(t, 0, merge_count(t, f.db, NULL, 0, 0, UINT64_MAX, 0));
	DD_EXPECT_EQ_U64(t, 2, merge_count(t, f.db, mixed, 3, 0, UINT64_MAX, 0));
	DD_EXPECT_EQ_U64(t, 2, merge_count(t, f.db, mixed, 3, 0, UINT64_MAX, 101));
	DD_EXPECT_EQ_U64(t, 0, merge_count(t, f.db, none, 2, 0, UINT64_MAX, 0));
	DD_EXPECT_EQ_U64(t, 0, merge_count(t, f.db, symbols, 3, 0, 4999, 0));
	cdb_fixture_close(t, &f);
}

/* Every symbol has a record at every timestamp, so each step of the merge is a tie broken by symbol, and a chunk's
   end lands mid-timestamp: the resume point has to handle the ties. */
static void scan_multi_nonblocking(dd_test* t)
{
	enum
	{
		PER = 800
	};
	static const uint64_t symbols[3] = {11, 22, 33};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	uint8_t payload[32];
	uint64_t time;
	size_t k;
	uint64_t count = 0;
	uint64_t prev_time = 0;
	uint64_t prev_symbol = 0;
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
	memset(payload, 9, sizeof payload);
	for (time = 0; time < PER; ++time)
	{
		for (k = 0; k < 3; ++k)
		{
			DD_EXPECT_OK(t, cdb_test_put(b, symbols[k], time, 0, payload, sizeof payload));
		}
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	it = cdb_test_scan_merge(t, f.db, symbols, 3, 0, UINT64_MAX, CDB_SCAN_NONBLOCKING);
	if (it == NULL)
	{
		cdb_test_batch_free(t, b);
		cdb_fixture_close(t, &f);
		return;
	}
	/* Stop part way through a timestamp, so the resume lands on a tie. */
	while (count < 1030 && cdb_iter_next(it, &r))
	{
		prev_time = r.time;
		prev_symbol = r.symbol;
		count += 1;
	}
	DD_EXPECT_EQ_U64(t, 1030, count);
	for (time = 10000; time < 10100; ++time)
	{
		for (k = 0; k < 3; ++k)
		{
			DD_EXPECT_OK(t, cdb_test_put(b, symbols[k], time, 0, payload, sizeof payload));
		}
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	while (cdb_iter_next(it, &r))
	{
		/* The merged stream never moves backwards. */
		if (!DD_EXPECT(t, r.time > prev_time || (r.time == prev_time && r.symbol > prev_symbol)))
		{
			break;
		}
		prev_time = r.time;
		prev_symbol = r.symbol;
		count += 1;
	}
	cdb_test_iter_free(t, it);
	/* Nothing is dropped at the resume point, the ties at the last timestamp given included. */
	DD_EXPECT_EQ_U64(t, PER * 3 + 300, count);
	cdb_fixture_close(t, &f);
}

static void scan_reverse(dd_test* t)
{
	enum
	{
		N = 5000
	};
	cdb_fixture f;
	cdb_iter* it;
	cdb_record r;
	uint32_t pass;
	uint32_t got = 0;
	uint32_t seen = 0;
	uint64_t prev = UINT64_MAX;
	if (!cdb_fixture_open(t, &f, 0) || !seed_pairs(t, f.db, 90, N, 48))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	for (pass = 0; pass < 2; ++pass)
	{
		uint32_t expect = N;
		uint32_t flags = (uint32_t)CDB_SCAN_REVERSE | (pass != 0 ? (uint32_t)CDB_SCAN_NONBLOCKING : 0u);
		it = cdb_test_scan(t, f.db, 90, 0, UINT64_MAX, flags);
		if (it == NULL)
		{
			break;
		}
		while (cdb_iter_next(it, &r))
		{
			if (!DD_EXPECT(t, expect > 0))
			{
				break;
			}
			expect -= 1;
			if (!DD_EXPECT_EQ_U64(t, expect / 2, r.time) || !DD_EXPECT_EQ_U64(t, expect % 2, r.seq) ||
			    !DD_EXPECT(t, memcmp(r.value.p, &expect, sizeof expect) == 0))
			{
				break;
			}
		}
		cdb_test_iter_free(t, it);
		DD_EXPECT_EQ_U64(t, 0, expect);
	}
	/* The last N ticks: what reverse scans are for. */
	it = cdb_test_scan(t, f.db, 90, 0, UINT64_MAX, CDB_SCAN_REVERSE);
	if (it != NULL)
	{
		while (got < 10 && cdb_iter_next(it, &r))
		{
			got += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 10, got);
	/* A bounded reverse range, both ends included. */
	it = cdb_test_scan(t, f.db, 90, 100, 200, CDB_SCAN_REVERSE);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			DD_EXPECT(t, r.time >= 100 && r.time <= 200 && r.time <= prev);
			prev = r.time;
			seen += 1;
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 202, seen);
	cdb_fixture_close(t, &f);
}

/* The time of the next record, or UINT64_MAX at the end. */
static uint64_t next_time(cdb_iter* it)
{
	cdb_record r;
	return cdb_iter_next(it, &r) ? r.time : UINT64_MAX;
}

static void iter_seek(dd_test* t)
{
	enum
	{
		N = 4000
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	uint8_t payload[32];
	uint64_t i;
	static const uint64_t merged[2] = {91, 92};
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
	memset(payload, 1, sizeof payload);
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 91, i * 10, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	it = cdb_test_scan(t, f.db, 91, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		DD_EXPECT_EQ_U64(t, 0, next_time(it));
		/* Forward, mid-buffer; back; into a gap, which resumes at the next record; past the end. */
		DD_EXPECT_OK(t, cdb_iter_seek(it, 2000, 0, NULL));
		DD_EXPECT_EQ_U64(t, 2000, next_time(it));
		DD_EXPECT_OK(t, cdb_iter_seek(it, 500, 0, NULL));
		DD_EXPECT_EQ_U64(t, 500, next_time(it));
		DD_EXPECT_OK(t, cdb_iter_seek(it, 505, 0, NULL));
		DD_EXPECT_EQ_U64(t, 510, next_time(it));
		DD_EXPECT_OK(t, cdb_iter_seek(it, (uint64_t)N * 10, 0, NULL));
		DD_EXPECT_EQ_U64(t, UINT64_MAX, next_time(it));
		cdb_test_iter_free(t, it);
	}
	/* A reverse iterator walks down from where it is sent. */
	it = cdb_test_scan(t, f.db, 91, 0, UINT64_MAX, CDB_SCAN_REVERSE);
	if (it != NULL)
	{
		DD_EXPECT_OK(t, cdb_iter_seek(it, 1000, 0, NULL));
		DD_EXPECT_EQ_U64(t, 1000, next_time(it));
		DD_EXPECT_EQ_U64(t, 990, next_time(it));
		cdb_test_iter_free(t, it);
	}
	/* A merged scan does not seek. */
	it = cdb_test_scan_merge(t, f.db, merged, 2, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_iter_seek(it, 1000, 0, NULL));
		cdb_test_iter_free(t, it);
	}
	cdb_fixture_close(t, &f);
}

/* A nonblocking seek is a resume point: a commit before the next record must not send the walk back to the start of
   the range. */
static void iter_seek_nonblocking_survives_commit(dd_test* t)
{
	enum
	{
		N = 400
	};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	uint8_t payload[32];
	uint64_t i;
	uint32_t pass;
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
	memset(payload, 1, sizeof payload);
	for (i = 0; i < N; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 91, i * 10, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	/* Forward to 2000, then reverse to 1000. Each commit is made by this handle between the seek and the next record,
	   which moves the store on under the iterator. */
	for (pass = 0; pass < 2; ++pass)
	{
		uint64_t target = pass == 0 ? 2000 : 1000;
		it = cdb_test_scan(t, f.db, 91, 0, UINT64_MAX, CDB_SCAN_NONBLOCKING | (pass != 0 ? CDB_SCAN_REVERSE : 0u));
		if (it == NULL)
		{
			break;
		}
		DD_EXPECT_OK(t, cdb_iter_seek(it, target, 0, NULL));
		DD_EXPECT_OK(t, cdb_test_put(b, 92, pass, 0, payload, sizeof payload));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		cdb_batch_clear(b);
		DD_EXPECT_EQ_U64(t, target, next_time(it));
		cdb_test_iter_free(t, it);
	}
	cdb_test_batch_free(t, b);
	cdb_fixture_close(t, &f);
}

/* Sends a single-symbol walk to (time, seq) and checks its next record is (time, seq). */
static void expect_next(dd_test* t, cdb_iter* it, uint64_t time, uint32_t seq)
{
	cdb_record r;
	if (DD_EXPECT(t, cdb_iter_next(it, &r)))
	{
		DD_EXPECT_EQ_U64(t, time, r.time);
		DD_EXPECT_EQ_U64(t, seq, r.seq);
	}
}

/* Checks the walk has ended, and ended cleanly: no record, and DD_OK. */
static void expect_ended(dd_test* t, cdb_iter* it)
{
	cdb_record r;
	DD_EXPECT(t, !cdb_iter_next(it, &r));
	DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
}

/* Symbol 96 holds a record at every time in [0, 100), at seq 0 and at seq UINT32_MAX, so a walk that strayed outside
   [20, 80] would be seen. */
static void seed_both_seqs(dd_test* t, cdb_fixture* f)
{
	uint8_t payload[16];
	cdb_batch* b = cdb_test_batch(t);
	uint64_t time;
	memset(payload, 2, sizeof payload);
	for (time = 0; b != NULL && time < 100; ++time)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 96, time, 0, payload, sizeof payload));
		DD_EXPECT_OK(t, cdb_test_put(b, 96, time, UINT32_MAX, payload, sizeof payload));
	}
	if (b != NULL)
	{
		DD_EXPECT_OK(t, cdb_test_write(f->db, b));
	}
	cdb_test_batch_free(t, b);
}

/* A seek that lands outside [lo, hi] starts the walk at the range's near end in its direction, never at a record outside
   the range: a forward seek before lo at (lo, 0), a reverse seek after hi at (hi, UINT32_MAX). A seek past the far end
   yields nothing, with DD_OK, and a seek back into the range resumes. Both seqs are tried at each end. */
static void iter_seek_clamps_to_range(dd_test* t)
{
	const uint64_t lo = 20;
	const uint64_t hi = 80;
	cdb_fixture f;
	cdb_iter* it;
	uint32_t pass;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	seed_both_seqs(t, &f);
	for (pass = 0; pass < 2; ++pass)
	{
		uint32_t mode = pass != 0 ? (uint32_t)CDB_SCAN_NONBLOCKING : 0u;
		it = cdb_test_scan(t, f.db, 96, lo, hi, mode);
		if (it != NULL)
		{
			DD_EXPECT_OK(t, cdb_iter_seek(it, lo - 10, 0, NULL));
			expect_next(t, it, lo, 0);
			DD_EXPECT_OK(t, cdb_iter_seek(it, lo - 10, UINT32_MAX, NULL));
			expect_next(t, it, lo, 0);
			DD_EXPECT_OK(t, cdb_iter_seek(it, lo, UINT32_MAX, NULL));
			expect_next(t, it, lo, UINT32_MAX);
			DD_EXPECT_OK(t, cdb_iter_seek(it, hi, 0, NULL));
			expect_next(t, it, hi, 0);
			expect_next(t, it, hi, UINT32_MAX);
			expect_ended(t, it);
			DD_EXPECT_OK(t, cdb_iter_seek(it, hi + 1, 0, NULL));
			expect_ended(t, it);
			DD_EXPECT_OK(t, cdb_iter_seek(it, hi + 1000, UINT32_MAX, NULL));
			expect_ended(t, it);
			DD_EXPECT_OK(t, cdb_iter_seek(it, lo + 5, 0, NULL));
			expect_next(t, it, lo + 5, 0);
			cdb_test_iter_free(t, it);
		}
		it = cdb_test_scan(t, f.db, 96, lo, hi, (uint32_t)CDB_SCAN_REVERSE | mode);
		if (it != NULL)
		{
			DD_EXPECT_OK(t, cdb_iter_seek(it, hi + 10, 0, NULL));
			expect_next(t, it, hi, UINT32_MAX);
			DD_EXPECT_OK(t, cdb_iter_seek(it, hi + 10, UINT32_MAX, NULL));
			expect_next(t, it, hi, UINT32_MAX);
			DD_EXPECT_OK(t, cdb_iter_seek(it, hi, 0, NULL));
			expect_next(t, it, hi, 0);
			expect_next(t, it, hi - 1, UINT32_MAX);
			DD_EXPECT_OK(t, cdb_iter_seek(it, hi, UINT32_MAX, NULL));
			expect_next(t, it, hi, UINT32_MAX);
			DD_EXPECT_OK(t, cdb_iter_seek(it, lo - 1, UINT32_MAX, NULL));
			expect_ended(t, it);
			DD_EXPECT_OK(t, cdb_iter_seek(it, 0, 0, NULL));
			expect_ended(t, it);
			DD_EXPECT_OK(t, cdb_iter_seek(it, lo, 0, NULL));
			expect_next(t, it, lo, 0);
			expect_ended(t, it);
			cdb_test_iter_free(t, it);
		}
	}
	cdb_fixture_close(t, &f);
}

/* A nonblocking walk sent outside its range, then made to resume by a commit, resumes at the range's edge: the clamp
   applies to the resume point as well as to the seek. */
static void iter_seek_clamps_across_commit(dd_test* t)
{
	const uint64_t lo = 20;
	const uint64_t hi = 80;
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	uint8_t payload[16];
	uint32_t pass;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	seed_both_seqs(t, &f);
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	memset(payload, 3, sizeof payload);
	for (pass = 0; pass < 2; ++pass)
	{
		uint32_t flags = (uint32_t)CDB_SCAN_NONBLOCKING | (pass != 0 ? (uint32_t)CDB_SCAN_REVERSE : 0u);
		uint64_t target = pass != 0 ? hi + 10 : lo - 10;
		it = cdb_test_scan(t, f.db, 96, lo, hi, flags);
		if (it == NULL)
		{
			break;
		}
		DD_EXPECT_OK(t, cdb_iter_seek(it, target, 0, NULL));
		DD_EXPECT_OK(t, cdb_test_put(b, 97, pass, 0, payload, sizeof payload));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		cdb_batch_clear(b);
		if (pass != 0)
		{
			expect_next(t, it, hi, UINT32_MAX);
		}
		else
		{
			expect_next(t, it, lo, 0);
		}
		cdb_test_iter_free(t, it);
	}
	cdb_test_batch_free(t, b);
	cdb_fixture_close(t, &f);
}

/* A symbol listed twice yields each record twice. When a commit lands after a chunk that ends between the two copies
   of a record, the resume must give the second copy rather than drop it. */
static void scan_multi_duplicate_resume(dd_test* t)
{
	enum
	{
		N = 600, /* symbol 22 at times 1..N, listed twice: the first chunk of 1024 ends on its first copy at 512 */
		CHUNK = 1024
	};
	static const uint64_t symbols[3] = {11, 22, 22};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r = {0};
	uint8_t payload[16];
	uint64_t time;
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
	memset(payload, 7, sizeof payload);
	DD_EXPECT_OK(t, cdb_test_put(b, 11, 0, 0, payload, sizeof payload));
	for (time = 1; time <= N; ++time)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 22, time, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	it = cdb_test_scan_merge(t, f.db, symbols, 3, 0, UINT64_MAX, CDB_SCAN_NONBLOCKING);
	if (it != NULL)
	{
		while (count < CHUNK && cdb_iter_next(it, &r))
		{
			count += 1;
		}
		DD_EXPECT_EQ_U64(t, 512, r.time);
		DD_EXPECT_EQ_U64(t, 22, r.symbol);
		DD_EXPECT_OK(t, cdb_test_put(b, 33, 0, 0, payload, sizeof payload));
		DD_EXPECT_OK(t, cdb_test_write(f.db, b));
		cdb_batch_clear(b);
		while (cdb_iter_next(it, &r))
		{
			count += 1;
		}
		DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
		/* Symbol 11 once and symbol 22 twice: nothing lost at the resume, nothing repeated. */
		DD_EXPECT_EQ_U64(t, 1 + 2 * (uint64_t)N, count);
		cdb_test_iter_free(t, it);
	}
	cdb_test_batch_free(t, b);
	cdb_fixture_close(t, &f);
}

/* Leaves a lock failure as the store's last error, so a check for another status proves the next call recorded its
   own cause. */
static void stale_error(cdb_fixture* f)
{
	uint64_t count;
	cdb_mem_fs_fault(&f->fs, CDB_MEM_LOCK, 1);
	(void)cdb_count(f->db, 75, &count, NULL);
	cdb_mem_fs_fault(&f->fs, CDB_MEM_NONE, 0);
}

/* The status starting scan gives, which must match its dd_error and the store's last error. */
static dd_status scan_status(dd_test* t, cdb_db* db, const cdb_scan* scan)
{
	cdb_iter* it = NULL;
	dd_error e;
	dd_status s = cdb_iter_create(db, scan, t->alloc, &it, &e);
	if (s == DD_OK)
	{
		cdb_iter_destroy(it, t->alloc);
		return s;
	}
	DD_EXPECT_EQ_U64(t, (uint64_t)s, (uint64_t)e.status);
	DD_EXPECT(t, e.text[0] != '\0');
	DD_EXPECT_EQ_U64(t, (uint64_t)s, (uint64_t)cdb_test_last_status(db));
	DD_EXPECT(t, it == NULL);
	return s;
}

/* A scan that cannot start says why: a reversed range or a missing symbol list is the caller's mistake, as
   cdb_read_range and cdb_delete_range report theirs, not a lock, I/O or allocation failure. */
static void scan_null_is_diagnosed(dd_test* t)
{
	static const uint32_t flags[3] = {0, CDB_SCAN_NONBLOCKING, CDB_SCAN_REVERSE};
	static const uint64_t symbols[2] = {75, 76};
	static const uint64_t empty[2][3] = {{75, 500, 600}, {4242, 0, UINT64_MAX}};
	cdb_fixture f;
	cdb_scan scan;
	uint64_t one = 75;
	size_t i;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 75, 0, 100)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	memset(&scan, 0, sizeof scan);
	scan.symbols = cdb_test_u64s(&one, 1);
	scan.time_lo = 0;
	scan.time_hi = 99;
	cdb_mem_fs_fault(&f.fs, CDB_MEM_LOCK, 1);
	DD_EXPECT_STATUS(t, DD_IO, scan_status(t, f.db, &scan));
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	for (i = 0; i < 3; ++i)
	{
		stale_error(&f);
		scan.time_lo = 99;
		scan.time_hi = 0;
		scan.flags = flags[i];
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, scan_status(t, f.db, &scan));
	}
	stale_error(&f);
	scan.symbols = cdb_test_u64s(symbols, 2);
	scan.flags = CDB_SCAN_MERGE;
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, scan_status(t, f.db, &scan));
	stale_error(&f);
	scan.symbols.p = NULL;
	scan.symbols.len = 2;
	scan.time_lo = 0;
	scan.time_hi = 99;
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, scan_status(t, f.db, &scan));
	stale_error(&f);
	scan.symbols = cdb_test_u64s(symbols, 2);
	scan.flags = 0;
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, scan_status(t, f.db, &scan));
	stale_error(&f);
	scan.flags = (uint32_t)CDB_SCAN_MERGE | (uint32_t)CDB_SCAN_REVERSE;
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, scan_status(t, f.db, &scan));
	/* A valid range with nothing in it, or a symbol never written, is an iterator that yields nothing and ends
	   cleanly. */
	for (i = 0; i < 2; ++i)
	{
		cdb_iter* it = cdb_test_scan(t, f.db, empty[i][0], empty[i][1], empty[i][2], 0);
		cdb_record r;
		if (it != NULL)
		{
			DD_EXPECT(t, !cdb_iter_next(it, &r));
			DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
			cdb_test_iter_free(t, it);
		}
	}
	/* With no valid meta page left in the file the scan cannot start either. */
	DD_EXPECT(t, cdb_mem_fs_damage(&f.fs, cdb_test_db, CDB_META_A_PAGE, 0));
	DD_EXPECT(t, cdb_mem_fs_damage(&f.fs, cdb_test_db, CDB_META_B_PAGE, 0));
	stale_error(&f);
	scan.symbols = cdb_test_u64s(&one, 1);
	scan.flags = 0;
	DD_EXPECT_STATUS(t, DD_MALFORMED, scan_status(t, f.db, &scan));
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"scan_nonblocking_matches_blocking", scan_nonblocking_matches_blocking},
	{"scan_nonblocking_allows_writer", scan_nonblocking_allows_writer},
	{"iter_next_batch", iter_next_batch},
	{"scan_multi_merge", scan_multi_merge},
	{"scan_multi_ties_and_edges", scan_multi_ties_and_edges},
	{"scan_multi_nonblocking", scan_multi_nonblocking},
	{"scan_reverse", scan_reverse},
	{"iter_seek", iter_seek},
	{"iter_seek_nonblocking_survives_commit", iter_seek_nonblocking_survives_commit},
	{"iter_seek_clamps_to_range", iter_seek_clamps_to_range},
	{"iter_seek_clamps_across_commit", iter_seek_clamps_across_commit},
	{"scan_multi_duplicate_resume", scan_multi_duplicate_resume},
	{"scan_null_is_diagnosed", scan_null_is_diagnosed},
};

const dd_test_suite cdb_scan_suite = {"scan", cases, sizeof cases / sizeof cases[0]};
