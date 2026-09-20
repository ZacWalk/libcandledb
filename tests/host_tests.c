/* host_tests.c - the store's use of its host table, through the file system in memory: every handle closed and every
   lock let go, flushes only where durability asks for them, the host's failures and words passed through, lock
   contention, and a table missing what it needs.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

static void host_calls_balance(dd_test* t)
{
	cdb_fixture f;
	cdb_iter* it;
	cdb_record r;
	cdb_verify_report report;
	uint32_t i;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 0, 3000)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	/* A blocking scan left part way, a non-blocking one run out, a backup and a verify. */
	it = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		for (i = 0; i < 10 && cdb_iter_next(it, &r); ++i)
		{
		}
		DD_EXPECT(t, cdb_mem_fs_locks_held(&f.fs, cdb_test_db) == 1);
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 3000, cdb_test_scan_count(t, f.db, 1, 0, UINT64_MAX));
	it = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, CDB_SCAN_NONBLOCKING);
	if (it != NULL)
	{
		DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
		while (cdb_iter_next(it, &r))
		{
		}
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_OK(t, cdb_backup(f.db, dd_string_cstr("copy.dat"), NULL));
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, "copy.dat"));
	cdb_test_close(t, f.db);
	f.db = NULL;
	DD_EXPECT_EQ_U64(t, f.fs.opens, f.fs.closes);
	DD_EXPECT_EQ_U64(t, f.fs.locks, f.fs.unlocks);
	DD_EXPECT_EQ_U64(t, 0, f.fs.conflicts);
	cdb_fixture_close(t, &f);
}

static void host_flushes_only_when_asked(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	uint64_t flushes;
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
	/* A durable commit: the undo journal's barrier, the data pages', then the meta page's. */
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 1, 0, "a"));
	flushes = f.fs.flushes;
	DD_EXPECT_OK(t, cdb_write(f.db, b, 0, NULL));
	DD_EXPECT_EQ_U64(t, flushes + 3, f.fs.flushes);
	/* An unsynced commit asks for neither barrier. */
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 2, 0, "b"));
	flushes = f.fs.flushes;
	DD_EXPECT_OK(t, cdb_write(f.db, b, CDB_WRITE_NOSYNC, NULL));
	DD_EXPECT_EQ_U64(t, flushes, f.fs.flushes);
	/* cdb_sync: one. Reads: none. */
	DD_EXPECT_OK(t, cdb_sync(f.db, NULL));
	DD_EXPECT_EQ_U64(t, flushes + 1, f.fs.flushes);
	DD_EXPECT(t, cdb_test_value_is(f.db, 1, 2, 0, "b"));
	DD_EXPECT_EQ_U64(t, flushes + 1, f.fs.flushes);
	/* An empty batch writes nothing at all. */
	cdb_batch_clear(b);
	flushes = f.fs.flushes;
	DD_EXPECT_OK(t, cdb_write(f.db, b, 0, NULL));
	DD_EXPECT_EQ_U64(t, flushes, f.fs.flushes);
	cdb_test_batch_free(t, b);
	cdb_fixture_close(t, &f);
}

static dd_status refusing_open(void* ctx, dd_string path, cdb_open_mode mode, cdb_file* out, dd_error* error)
{
	cdb_mem_fs* fs = (cdb_mem_fs*)ctx;
	(void)path;
	(void)mode;
	(void)out;
	fs->opens += 1;
	return dd_fail(error, DD_ACCESS_DENIED, dd_string_cstr("the test host denies every open"));
}

/* What the host's open says reaches the caller unchanged: its status and its words. */
static void host_open_failure_passes_through(dd_test* t)
{
	cdb_mem_fs fs;
	cdb_config config;
	cdb_db* db = NULL;
	dd_error e;
	cdb_mem_fs_init(&fs, t->alloc);
	memset(&config, 0, sizeof config);
	config.host = cdb_mem_host(&fs);
	config.host.open = refusing_open;
	config.path = dd_string_cstr(cdb_test_db);
	config.cache_pages = CDB_MIN_CACHE_PAGES;
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_db_create(&config, t->alloc, &db, &e));
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, e.status);
	DD_EXPECT(t, strcmp(e.text, "the test host denies every open") == 0);
	DD_EXPECT(t, db == NULL);
	DD_EXPECT_EQ_U64(t, 1, fs.opens);
	cdb_mem_fs_free(&fs);
}

/* A table without one of the functions it must have is refused before anything is opened. */
static void host_table_is_validated(dd_test* t)
{
	cdb_mem_fs fs;
	cdb_config config;
	cdb_db* db = NULL;
	size_t which;
	cdb_mem_fs_init(&fs, t->alloc);
	for (which = 0; which < 5; ++which)
	{
		memset(&config, 0, sizeof config);
		config.host = cdb_mem_host(&fs);
		config.path = dd_string_cstr(cdb_test_db);
		if (which == 0)
		{
			config.host.open = NULL;
		}
		else if (which == 1)
		{
			config.host.close = NULL;
		}
		else if (which == 2)
		{
			config.host.lock = NULL;
		}
		else if (which == 3)
		{
			config.host.unlock = NULL;
		}
		else
		{
			config.host.sleep_ms = NULL;
		}
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_db_create(&config, t->alloc, &db, NULL));
	}
	DD_EXPECT(t, db == NULL);
	DD_EXPECT_EQ_U64(t, 0, fs.opens);
	/* Diagnostics and backup publication are optional host capabilities. */
	config.host = cdb_mem_host(&fs);
	config.host.os_error = NULL;
	config.host.publish = NULL;
	DD_EXPECT_OK(t, cdb_db_create(&config, t->alloc, &db, NULL));
	if (db != NULL)
	{
		cdb_diagnostic d;
		DD_EXPECT_STATUS(t, DD_UNSUPPORTED, cdb_backup(db, dd_string_cstr("unsupported.dat"), NULL));
		cdb_mem_fs_fault(&fs, CDB_MEM_WRITE, 1);
		DD_EXPECT_STATUS(t, DD_IO, cdb_test_seed(t, db, 1, 0, 10));
		cdb_mem_fs_fault(&fs, CDB_MEM_NONE, 0);
		cdb_db_last_error(db, &d);
		DD_EXPECT_STATUS(t, DD_IO, d.error.status);
		DD_EXPECT_EQ_U64(t, 0, d.os_error);
		cdb_db_destroy(db, t->alloc);
	}
	cdb_mem_fs_free(&fs);
}

/* Which page failed and the system's code for it come with the failure. */
static void host_failure_names_the_page(dd_test* t)
{
	cdb_fixture f;
	cdb_diagnostic d;
	cdb_found found;
	uint8_t value[32];
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 0, 100)) ||
	    !cdb_fixture_reopen(t, &f, 0, false))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	/* Each call reads both meta pages first: the second read is meta B's. */
	cdb_mem_fs_fault(&f.fs, CDB_MEM_READ, 2);
	DD_EXPECT_STATUS(t, DD_IO, cdb_get(f.db, 1, 5, 0, dd_slice_u8_make(value, sizeof value), &found, NULL));
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	cdb_db_last_error(f.db, &d);
	DD_EXPECT_STATUS(t, DD_IO, d.error.status);
	DD_EXPECT_EQ_U64(t, CDB_META_B_PAGE, d.page);
	DD_EXPECT_EQ_U64(t, 5, d.os_error);
	DD_EXPECT(t, d.error.text[0] != '\0');
	/* A later success leaves the last failure where it was. */
	DD_EXPECT_OK(t, cdb_get(f.db, 1, 5, 0, dd_slice_u8_make(value, sizeof value), &found, NULL));
	cdb_db_last_error(f.db, &d);
	DD_EXPECT_STATUS(t, DD_IO, d.error.status);
	cdb_fixture_close(t, &f);
}

/* The fake's locks never wait: a writer that would wait for a reader is told DD_TIMEOUT. A blocking scan holds the
   shared lock for its life, so a writer on another handle cannot commit until it closes; a non-blocking scan does
   not stand in its way. */
static void host_lock_contention(dd_test* t)
{
	cdb_fixture f;
	cdb_db* writer;
	cdb_batch* b;
	cdb_iter* it;
	cdb_record r;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 0, 100)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	writer = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	b = cdb_test_batch(t);
	if (writer == NULL || b == NULL)
	{
		cdb_test_batch_free(t, b);
		cdb_test_close(t, writer);
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_test_put_text(b, 1, 1000, 0, "late"));
	it = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		DD_EXPECT(t, cdb_iter_next(it, &r));
		DD_EXPECT_STATUS(t, DD_TIMEOUT, cdb_test_write(writer, b));
		DD_EXPECT_EQ_U64(t, 1, f.fs.conflicts);
		cdb_test_iter_free(t, it);
	}
	it = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, CDB_SCAN_NONBLOCKING);
	if (it != NULL)
	{
		DD_EXPECT(t, cdb_iter_next(it, &r));
		DD_EXPECT_OK(t, cdb_test_write(writer, b));
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT(t, cdb_test_value_is(f.db, 1, 1000, 0, "late"));
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	cdb_test_batch_free(t, b);
	cdb_test_close(t, writer);
	cdb_fixture_close(t, &f);
}

static void host_open_and_nested_reads_keep_locks(dd_test* t)
{
	cdb_fixture f;
	cdb_host host;
	cdb_file lock;
	cdb_iter* first;
	cdb_iter* second;
	cdb_db* writer;
	uint64_t unlocks;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 0, 1)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	host = cdb_mem_host(&f.fs);
	if (DD_EXPECT_OK(t, host.open(host.ctx, dd_string_cstr(cdb_test_db), CDB_OPEN_WRITE, &lock, NULL)))
	{
		if (DD_EXPECT_OK(t, host.lock(host.ctx, &lock, true)))
		{
			DD_EXPECT_STATUS(t, DD_TIMEOUT, cdb_test_open_status(t, &f.fs, cdb_test_db, cdb_test_cache_pages, true));
			DD_EXPECT_STATUS(t, DD_TIMEOUT, cdb_test_open_status(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false));
			host.unlock(host.ctx, &lock);
		}
		host.close(host.ctx, &lock);
	}
	writer = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	first = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, 0);
	second = cdb_test_scan(t, f.db, 1, 0, UINT64_MAX, 0);
	unlocks = f.fs.unlocks;
	DD_EXPECT_OK(t, cdb_test_lookup(f.db, 1, 0, 0));
	cdb_test_iter_free(t, first);
	DD_EXPECT_EQ_U64(t, unlocks, f.fs.unlocks);
	if (second != NULL)
	{
		DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_sync(f.db, NULL));
		if (writer != NULL)
		{
			DD_EXPECT_STATUS(t, DD_TIMEOUT, cdb_sync(writer, NULL));
		}
	}
	cdb_test_iter_free(t, second);
	if (writer != NULL)
	{
		DD_EXPECT_OK(t, cdb_sync(writer, NULL));
	}
	cdb_test_close(t, writer);
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"host_calls_balance", host_calls_balance},
	{"host_flushes_only_when_asked", host_flushes_only_when_asked},
	{"host_open_failure_passes_through", host_open_failure_passes_through},
	{"host_table_is_validated", host_table_is_validated},
	{"host_failure_names_the_page", host_failure_names_the_page},
	{"host_lock_contention", host_lock_contention},
	{"host_open_and_nested_reads_keep_locks", host_open_and_nested_reads_keep_locks},
};

const dd_test_suite cdb_host_suite = {"host", cases, sizeof cases / sizeof cases[0]};
