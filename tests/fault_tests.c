/* fault_tests.c - the host's calls failing one at a time: writes, flushes, reads and locks (docs/design.md#tests).
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

/* A write that fails anywhere in a commit undoes all of it: the call reports it, and the handle and the file have the
   last commit, whole. */
static void io_write_failure_unwinds(dd_test* t)
{
	enum
	{
		SEED = 600,
		EXTRA = 600
	};
	cdb_batch* b = cdb_test_batch(t);
	uint64_t i;
	uint64_t n;
	if (b == NULL)
	{
		return;
	}
	for (i = SEED; i < SEED + EXTRA; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 31, i, 0, "0123456789abcdef"));
	}
	for (n = 1; n <= 200; ++n)
	{
		cdb_fixture f;
		cdb_diagnostic d;
		cdb_verify_report report;
		dd_status s;
		bool fired;
		uint64_t count = 0;
		if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 31, 0, SEED)))
		{
			cdb_fixture_close(t, &f);
			break;
		}
		cdb_mem_fs_fault(&f.fs, CDB_MEM_WRITE, n);
		s = cdb_test_write(f.db, b);
		fired = f.fs.fault_fired;
		cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
		if (!fired)
		{
			DD_EXPECT_OK(t, s);
			DD_EXPECT_OK(t, cdb_count(f.db, 31, &count, NULL));
			DD_EXPECT_EQ_U64(t, SEED + EXTRA, count);
			DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
			cdb_fixture_close(t, &f);
			break;
		}
		if (!DD_EXPECT_STATUS(t, DD_IO, s))
		{
			cdb_fixture_close(t, &f);
			break;
		}
		/* The page and the system's code come with the failure. */
		cdb_db_last_error(f.db, &d);
		DD_EXPECT_STATUS(t, DD_IO, d.error.status);
		DD_EXPECT_EQ_U64(t, 5, d.os_error);
		/* The handle still answers, as if the batch had never been, and lets go of its lock. */
		DD_EXPECT_OK(t, cdb_count(f.db, 31, &count, NULL));
		DD_EXPECT_EQ_U64(t, SEED, count);
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
		DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
		cdb_test_close(t, f.db);
		f.db = NULL;
		DD_EXPECT_EQ_U64(t, SEED, cdb_test_disk_count(t, &f.fs, cdb_test_db, 31));
		cdb_fixture_close(t, &f);
	}
	DD_EXPECT(t, n <= 200); /* the batch got through */
	DD_EXPECT(t, n > 2);    /* the workload issued more than one write */
	cdb_test_batch_free(t, b);
}

static void io_fsync_failure_is_reported(dd_test* t)
{
	cdb_fixture f;
	cdb_verify_report report;
	uint64_t count = 0;
	uint64_t n;
	/* Failing the journal's barrier, or the data pages': no meta is written, and the pages are put back. */
	for (n = 1; n <= 2; ++n)
	{
		if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 32, 0, 2000)))
		{
			cdb_fixture_close(t, &f);
			return;
		}
		cdb_mem_fs_fault(&f.fs, CDB_MEM_FLUSH, n);
		DD_EXPECT_STATUS(t, DD_IO, cdb_test_seed(t, f.db, 32, 2000, 3000));
		DD_EXPECT(t, f.fs.fault_fired);
		cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
		cdb_test_close(t, f.db);
		f.db = NULL;
		DD_EXPECT_EQ_U64(t, 2000, cdb_test_disk_count(t, &f.fs, cdb_test_db, 32));
		cdb_fixture_close(t, &f);
	}
	/* Failing the meta page's barrier is the ambiguous case: the commit may or may not be durable. Either answer
	   will do; a third will not. */
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 32, 0, 2000)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	cdb_mem_fs_fault(&f.fs, CDB_MEM_FLUSH, 3);
	(void)cdb_test_seed(t, f.db, 32, 2000, 3000);
	DD_EXPECT(t, f.fs.fault_fired);
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_count(f.db, 32, &count, NULL));
		DD_EXPECT(t, count == 2000 || count == 3000);
		/* Whichever it settled on, a commit on top of it makes a sound file. */
		DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 32, 5000, 5100));
		if (!DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL)))
		{
			dd_test_note(t, report.first_error);
		}
	}
	cdb_fixture_close(t, &f);
}

/* The records a scan of symbol yields before it stops, and how it stopped; DD_OK as the status when it could not
   start, with *started false. */
static size_t scan_through(dd_test* t, cdb_db* db, uint64_t symbol, uint32_t flags, bool* started, dd_status* status)
{
	cdb_scan scan;
	cdb_iter* it = NULL;
	cdb_record r;
	size_t seen = 0;
	memset(&scan, 0, sizeof scan);
	scan.symbols = cdb_test_u64s(&symbol, 1);
	scan.time_hi = UINT64_MAX;
	scan.flags = flags;
	*status = DD_OK;
	*started = cdb_iter_create(db, &scan, t->alloc, &it, NULL) == DD_OK;
	if (!*started)
	{
		return 0;
	}
	while (cdb_iter_next(it, &r))
	{
		seen += 1;
	}
	*status = cdb_iter_status(it, NULL);
	cdb_iter_destroy(it, t->alloc);
	return seen;
}

static void io_read_failure_is_reported(dd_test* t)
{
	cdb_fixture f;
	cdb_verify_report report;
	uint8_t value[32];
	uint64_t n;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 33, 0, 3000)) ||
	    !cdb_fixture_reopen(t, &f, 0, false))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	/* A cold cache, so every query reads. A failed read is an error, never a wrong answer. */
	for (n = 1; n <= 12; ++n)
	{
		dd_status s;
		count = 12345;
		cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, n);
		s = cdb_count(f.db, 33, &count, NULL);
		if (f.fs.fault_fired)
		{
			DD_EXPECT_STATUS(t, DD_IO, s);
			DD_EXPECT_EQ_U64(t, 0, count);
		}
	}
	for (n = 1; n <= 12; ++n)
	{
		cdb_found found;
		dd_status s;
		memset(value, 0xCD, sizeof value);
		cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, n);
		s = cdb_get(f.db, 33, 1500, 0, dd_slice_u8_make(value, sizeof value), &found, NULL);
		if (f.fs.fault_fired)
		{
			DD_EXPECT_STATUS(t, DD_IO, s);
			DD_EXPECT_EQ_U64(t, 0xCD, value[0]);
		}
	}
	for (n = 1; n <= 12; ++n)
	{
		bool started;
		dd_status s;
		size_t seen;
		cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, n);
		seen = scan_through(t, f.db, 33, 0, &started, &s);
		if (f.fs.fault_fired)
		{
			DD_EXPECT(t, seen < 3000);
			DD_EXPECT(t, !started || s == DD_IO);
		}
	}
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	/* A non-blocking scan takes the lock afresh for each chunk, so a fault can land in the meta refresh between
	   chunks too. */
	if (!cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, false))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	for (n = 1; n <= 40; ++n)
	{
		bool started;
		dd_status s;
		cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, n);
		(void)scan_through(t, f.db, 33, CDB_SCAN_NONBLOCKING, &started, &s);
		if (f.fs.fault_fired)
		{
			DD_EXPECT(t, !started || s == DD_IO);
		}
	}
	/* With the fault gone, service is as it was: no pin leaked, no lock left held, no cache poisoned. */
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	DD_EXPECT_OK(t, cdb_count(f.db, 33, &count, NULL));
	DD_EXPECT_EQ_U64(t, 3000, count);
	DD_EXPECT_EQ_U64(t, 3000, cdb_test_scan_count(t, f.db, 33, 0, UINT64_MAX));
	DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 33, 3000, 3500));
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	cdb_fixture_close(t, &f);
}

static void merged_scan_stops_at_read_failure(dd_test* t)
{
	static const uint64_t symbols[] = {35, 36};
	static const uint8_t value[CDB_PAGE_SIZE / 2] = {1};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record record;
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
	DD_EXPECT_OK(t, cdb_test_put(b, symbols[0], 0, 0, value, sizeof value));
	DD_EXPECT_OK(t, cdb_test_put(b, symbols[0], 1, 0, value, sizeof value));
	DD_EXPECT_OK(t, cdb_test_put_text(b, symbols[1], 2, 0, "later"));
	if (!DD_EXPECT_OK(t, cdb_test_write(f.db, b)))
	{
		cdb_test_batch_free(t, b);
		cdb_fixture_close(t, &f);
		return;
	}
	cdb_test_batch_free(t, b);
	if (cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, false))
	{
		it = cdb_test_scan_merge(t, f.db, symbols, 2, 0, UINT64_MAX, 0);
		if (it != NULL)
		{
			/* The first leaf of each symbol is warm; the next leaf of the first symbol is not. */
			cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, 1);
			if (DD_EXPECT(t, cdb_iter_next(it, &record)))
			{
				DD_EXPECT_EQ_U64(t, 0, record.time);
			}
			DD_EXPECT(t, f.fs.fault_fired);
			DD_EXPECT(t, !cdb_iter_next(it, &record));
			DD_EXPECT_STATUS(t, DD_IO, cdb_iter_status(it, NULL));
			cdb_test_iter_free(t, it);
		}
		DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	}
	cdb_fixture_close(t, &f);
}

/* A seek starts a new walk: a read failure that ended the last one is cleared, and the new walk gives every record
   from its start with cdb_iter_status DD_OK - never records under a failed status. */
static void seek_clears_read_failure(dd_test* t)
{
	enum
	{
		RECORDS = 10000
	};
	cdb_fixture f;
	cdb_iter* it;
	cdb_record record;
	uint64_t seen = 0;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES))
	{
		return;
	}
	if (!DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 37, 0, RECORDS)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	if (cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, false))
	{
		it = cdb_test_scan(t, f.db, 37, 0, UINT64_MAX, 0);
		if (it != NULL)
		{
			cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, 1);
			while (seen < RECORDS && cdb_iter_next(it, &record))
			{
				seen += 1;
			}
			DD_EXPECT(t, f.fs.fault_fired);
			DD_EXPECT(t, seen < RECORDS);
			DD_EXPECT_STATUS(t, DD_IO, cdb_iter_status(it, NULL));
			cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
			DD_EXPECT_OK(t, cdb_iter_seek(it, 0, 0, NULL));
			DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
			seen = 0;
			while (cdb_iter_next(it, &record))
			{
				DD_EXPECT_EQ_U64(t, seen, record.time);
				seen += 1;
			}
			DD_EXPECT_EQ_U64(t, RECORDS, seen);
			DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
			cdb_test_iter_free(t, it);
		}
		DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	}
	cdb_fixture_close(t, &f);
}

static void truncate_read_failure_rolls_back(dd_test* t)
{
	enum
	{
		RECORDS = 24,
		CUTOFF = 22
	};
	static const uint8_t value[CDB_PAGE_SIZE / 2] = {1};
	cdb_fixture f;
	cdb_verify_report report;
	cdb_batch* b;
	uint64_t time;
	uint64_t n;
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
	/* One record per leaf: updating the index revisits leaves evicted from the small cache. */
	for (time = 0; time < RECORDS; ++time)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 37, time, 0, value, sizeof value));
	}
	if (!DD_EXPECT_OK(t, cdb_test_write(f.db, b)))
	{
		cdb_test_batch_free(t, b);
		cdb_fixture_close(t, &f);
		return;
	}
	cdb_test_batch_free(t, b);
	for (n = 1; n <= 128; ++n)
	{
		uint64_t count = 0;
		dd_status s;
		bool fired;
		if (!cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, false))
		{
			break;
		}
		cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, n);
		s = cdb_truncate_before(f.db, 37, CUTOFF, NULL);
		fired = f.fs.fault_fired;
		cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
		DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
		if (!fired)
		{
			DD_EXPECT_OK(t, s);
			DD_EXPECT_OK(t, cdb_count(f.db, 37, &count, NULL));
			DD_EXPECT_EQ_U64(t, RECORDS - CUTOFF, count);
			break;
		}
		if (!DD_EXPECT_STATUS(t, DD_IO, s))
		{
			break;
		}
		DD_EXPECT_OK(t, cdb_count(f.db, 37, &count, NULL));
		DD_EXPECT_EQ_U64(t, RECORDS, count);
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
		DD_EXPECT_EQ_U64(t, RECORDS, cdb_test_disk_count(t, &f.fs, cdb_test_db, 37));
	}
	DD_EXPECT(t, n <= 128);
	cdb_fixture_close(t, &f);
}

static void lock_failure_is_reported(dd_test* t)
{
	cdb_fixture f;
	cdb_verify_report report;
	cdb_scan scan;
	cdb_iter* it = NULL;
	uint64_t symbol = 34;
	uint64_t count = 12345;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 34, 0, 500)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	memset(&scan, 0, sizeof scan);
	scan.symbols = cdb_test_u64s(&symbol, 1);
	scan.time_hi = UINT64_MAX;
	/* Nothing proceeds without the lock it asked for. */
	cdb_mem_fs_fault(&f.fs, CDB_MEM_LOCK, 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_test_seed(t, f.db, 34, 500, 600));
	cdb_mem_fs_fault(&f.fs, CDB_MEM_LOCK, 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_count(f.db, 34, &count, NULL));
	DD_EXPECT_EQ_U64(t, 0, count);
	cdb_mem_fs_fault(&f.fs, CDB_MEM_LOCK, 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_iter_create(f.db, &scan, t->alloc, &it, NULL));
	DD_EXPECT(t, it == NULL);
	cdb_mem_fs_fault(&f.fs, CDB_MEM_LOCK, 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_truncate_before(f.db, 34, 100, NULL));
	cdb_mem_fs_fault(&f.fs, CDB_MEM_LOCK, 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_verify(f.db, &report, NULL));
	cdb_mem_fs_fault(&f.fs, CDB_MEM_LOCK, 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_backup(f.db, dd_string_cstr("copy.dat"), NULL));
	/* None of them kept a lock, so ordinary work resumes. */
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	DD_EXPECT_OK(t, cdb_count(f.db, 34, &count, NULL));
	DD_EXPECT_EQ_U64(t, 500, count);
	DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 34, 500, 600));
	DD_EXPECT_EQ_U64(t, 600, cdb_test_disk_count(t, &f.fs, cdb_test_db, 34));
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"io_write_failure_unwinds", io_write_failure_unwinds},
	{"io_fsync_failure_is_reported", io_fsync_failure_is_reported},
	{"io_read_failure_is_reported", io_read_failure_is_reported},
	{"merged_scan_stops_at_read_failure", merged_scan_stops_at_read_failure},
	{"seek_clears_read_failure", seek_clears_read_failure},
	{"truncate_read_failure_rolls_back", truncate_read_failure_rolls_back},
	{"lock_failure_is_reported", lock_failure_is_reported},
};

const dd_test_suite cdb_fault_suite = {"fault", cases, sizeof cases / sizeof cases[0]};
