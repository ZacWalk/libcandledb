/* api_tests.c - the contract a caller meets on day one: null and malformed arguments, misuse, read-only handles,
   durability control, tailing, prefetch and backups, and the round trip an application makes.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

static void api_rejects_null_arguments(dd_test* t)
{
	cdb_fixture f;
	cdb_config config;
	cdb_batch* b;
	cdb_db* db = NULL;
	cdb_found found;
	cdb_symbol_info info;
	cdb_verify_report report;
	cdb_stats stats;
	cdb_diagnostic d;
	cdb_record r;
	cdb_record_slice records;
	cdb_scan scan;
	cdb_iter* it = NULL;
	uint8_t value[8];
	uint8_t block[64];
	uint64_t u = 0;
	uint64_t sym = 1;
	size_t n = 0;
	char long_key[CDB_MAX_META_KEY + 2];
	dd_slice_u8 buf = dd_slice_u8_make(value, sizeof value);
	dd_slice_u8 holey;
	dd_view_u8 bad_view;
	holey.p = NULL;
	holey.len = 4;
	bad_view.p = NULL;
	bad_view.len = 4;
	memset(&scan, 0, sizeof scan);
	scan.symbols = cdb_test_u64s(&sym, 1);
	scan.time_hi = 1;
	records.p = &r;
	records.len = 1;
	cdb_mem_fs_init(&f.fs, t->alloc);
	memset(&config, 0, sizeof config);
	config.host = cdb_mem_host(&f.fs);
	config.path = dd_string_cstr(cdb_test_db);
	config.cache_pages = cdb_test_cache_pages;
	/* The constructors. */
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_db_create(NULL, t->alloc, &db, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_db_create(&config, NULL, &db, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_db_create(&config, t->alloc, NULL, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_db_init(dd_slice_u8_make(block, sizeof block), NULL, &db, NULL));
	DD_EXPECT_EQ_U64(t, 0, cdb_db_size(NULL));
	DD_EXPECT(t, db == NULL);
	DD_EXPECT(t, !cdb_mem_fs_exists(&f.fs, cdb_test_db));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_create(NULL, NULL, &b));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_init(dd_slice_u8_make(block, sizeof block), NULL, NULL));
	/* The destructors take null, so an error path calls them blindly. */
	cdb_db_close(NULL);
	cdb_db_destroy(NULL, t->alloc);
	cdb_batch_clear(NULL);
	cdb_batch_free(NULL);
	cdb_batch_destroy(NULL, t->alloc);
	cdb_iter_close(NULL);
	cdb_iter_destroy(NULL, t->alloc);
	/* A batch's calls. */
	DD_EXPECT_EQ_U64(t, 0, cdb_batch_count(NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_test_put(NULL, 1, 1, 0, "x", 1));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_del(NULL, 1, 1, 0));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_put_meta(NULL, dd_string_cstr("k"), dd_view_u8_make(value, 1)));
	b = cdb_test_batch(t);
	if (b == NULL)
	{
		cdb_mem_fs_free(&f.fs);
		return;
	}
	memset(long_key, 'k', sizeof long_key - 1);
	long_key[sizeof long_key - 1] = '\0';
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_put(b, 1, 1, 0, bad_view, 0));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_put(b, 1, 1, 0, dd_view_u8_make(value, 1), 2));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_put_meta(b, dd_string_make(NULL, 0), dd_view_u8_make(value, 1)));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_batch_put_meta(b, dd_string_cstr("k"), bad_view));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 cdb_batch_put_meta(b, dd_string_cstr(long_key), dd_view_u8_make(value, 1)));
	DD_EXPECT_EQ_U64(t, 0, cdb_batch_count(b));
	/* A store's calls, without a store. */
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get(NULL, 1, 1, 0, buf, &found, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get_le(NULL, 1, 1, buf, &found, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get_ge(NULL, 1, 1, buf, &found, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get_meta(NULL, dd_string_cstr("k"), buf, &n, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_write(NULL, b, 0, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_sync(NULL, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_define(NULL, 1, 8, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_read_range(NULL, 1, 0, 1, dd_slice_u8_make(NULL, 0), &n, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_max_time(NULL, 1, &u, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_min_time(NULL, 1, &u, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_count(NULL, 1, &u, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_info_get(NULL, 1, &info, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 cdb_max_times(NULL, cdb_test_u64s(&sym, 1), cdb_test_u64s_out(&u, 1), NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_txn_id(NULL, &u, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_list_symbols(NULL, cdb_test_u64s_out(NULL, 0), &n, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_truncate_before(NULL, 1, 1, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_delete_range(NULL, 1, 0, 1, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_drop(NULL, 1, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_wait_for_txn(NULL, 0, 0, &u, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_prefetch(NULL, 1, 0, 1, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_backup(NULL, dd_string_cstr("never.dat"), NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_verify(NULL, &report, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_iter_create(NULL, &scan, t->alloc, &it, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 cdb_iter_init(dd_slice_u8_make(block, sizeof block), NULL, &scan, &it, NULL));
	DD_EXPECT(t, it == NULL);
	DD_EXPECT(t, !cdb_iter_next(NULL, &r));
	DD_EXPECT_EQ_U64(t, 0, cdb_iter_next_batch(NULL, records));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_iter_seek(NULL, 0, 0, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_iter_status(NULL, &d));
	/* The diagnostics survive a store that never opened. */
	memset(&stats, 0xAB, sizeof stats);
	cdb_stats_get(NULL, &stats);
	cdb_db_last_error(NULL, &d);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, d.error.status);
	DD_EXPECT(t, d.error.text[0] != '\0');
	/* Outputs and buffers matter as much as the store. */
	db = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	if (db != NULL)
	{
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get(db, 1, 1, 0, buf, NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get(db, 1, 1, 0, holey, &found, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get_le(db, 1, 1, holey, &found, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get_meta(db, dd_string_make(NULL, 0), buf, &n, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get_meta(db, dd_string_cstr("k"), buf, NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_get_meta(db, dd_string_cstr("k"), holey, &n, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_write(db, NULL, 0, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_max_time(db, 1, NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_count(db, 1, NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_info_get(db, 1, NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_list_symbols(db, cdb_test_u64s_out(NULL, 0), NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_list_symbols(db, cdb_test_u64s_out(&u, 1), NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
		                 cdb_max_times(db, cdb_test_u64s(&sym, 1), cdb_test_u64s_out(NULL, 0), NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_read_range(db, 1, 0, 1, dd_slice_u8_make(NULL, 0), NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_read_range(db, 1, 0, 1, holey, &n, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_verify(db, NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_backup(db, dd_string_make(NULL, 0), NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_wait_for_txn(db, 0, 0, NULL, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_iter_create(db, NULL, t->alloc, &it, NULL));
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_iter_create(db, &scan, NULL, &it, NULL));
		DD_EXPECT(t, it == NULL);
		cdb_test_close(t, db);
	}
	cdb_test_batch_free(t, b);
	cdb_mem_fs_free(&f.fs);
}

static void api_misuse_is_diagnosed(dd_test* t)
{
	static uint8_t big[65010];
	static const uint64_t merged[2] = {7, 8};
	cdb_fixture f;
	cdb_batch* b;
	cdb_iter* it;
	cdb_verify_report report;
	dd_view_u8 v;
	uint8_t value[16];
	size_t len = 0;
	size_t got = 0;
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
	DD_EXPECT_OK(t, cdb_test_put_text(b, 7, 100, 0, "abc"));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	/* Writing the same batch again replays it: its key is a duplicate now, and nothing is applied - what forgetting
	   cdb_batch_clear costs. */
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_write(f.db, b));
	DD_EXPECT_OK(t, cdb_count(f.db, 7, &count, NULL));
	DD_EXPECT_EQ_U64(t, 1, count);
	cdb_batch_clear(b);
	DD_EXPECT_EQ_U64(t, 0, cdb_batch_count(b));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	/* The value limit holds when a put is queued, not at the commit. */
	memset(big, 'z', sizeof big);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_test_put(b, 7, 101, 0, big, 65001));
	DD_EXPECT_OK(t, cdb_test_put(b, 7, 101, 0, big, 65000));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT(t, cdb_test_get(f.db, 7, 101, 0, &v));
	DD_EXPECT_EQ_U64(t, 65000, v.len);
	/* A fixed-width symbol is declared once, and every value matches it. */
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_define(f.db, 8, 0, NULL));
	DD_EXPECT_OK(t, cdb_symbol_define(f.db, 8, 16, NULL));
	DD_EXPECT_OK(t, cdb_symbol_define(f.db, 8, 16, NULL));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 8, 1, 0, "0123456789abcdef"));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_symbol_define(f.db, 8, 32, NULL));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 8, 2, 0, "short"));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 8, 3, 0, "0123456789abcdef"));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_count(f.db, 8, &count, NULL));
	DD_EXPECT_EQ_U64(t, 1, count);
	/* cdb_read_range is for fixed-width symbols only; reversed ranges are refused, not answered empty. */
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 cdb_read_range(f.db, 7, 0, UINT64_MAX, dd_slice_u8_make(NULL, 0), &got, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_read_range(f.db, 8, 200, 100, dd_slice_u8_make(NULL, 0), &got, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_delete_range(f.db, 7, 200, 100, NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_prefetch(f.db, 7, 200, 100, NULL));
	/* A merged iterator does not seek. */
	it = cdb_test_scan_merge(t, f.db, merged, 2, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_iter_seek(it, 0, 0, NULL));
		cdb_test_iter_free(t, it);
	}
	/* Metadata past the capacity fails the whole commit, and the cursor committed before stays. */
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("cursor"), dd_string_bytes(dd_string_cstr("42"))));
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("huge"), dd_view_u8_make(big, CDB_META_CAPACITY)));
	DD_EXPECT_OK(t, cdb_test_put_text(b, 7, 300, 0, "x"));
	DD_EXPECT_STATUS(t, DD_LIMIT, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(f.db, 7, 300, 0));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND,
	                 cdb_get_meta(f.db, dd_string_cstr("huge"), dd_slice_u8_make(value, sizeof value), &len, NULL));
	DD_EXPECT_OK(t, cdb_get_meta(f.db, dd_string_cstr("cursor"), dd_slice_u8_make(value, sizeof value), &len, NULL));
	DD_EXPECT_EQ_U64(t, 2, len);
	if (!DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL)))
	{
		dd_test_note(t, report.first_error);
	}
	cdb_fixture_close(t, &f);
}

static void readonly_rejects_mutations(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_verify_report report;
	dd_view_u8 v;
	uint64_t txn_before = 0;
	uint64_t txn_after = 0;
	uint64_t n = 0;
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
	for (i = 0; i < 200; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 11, i, 0, "payload-16-bytes"));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	DD_EXPECT_OK(t, cdb_txn_id(f.db, &txn_before, NULL));
	if (!cdb_fixture_reopen(t, &f, 0, true))
	{
		cdb_test_batch_free(t, b);
		cdb_fixture_close(t, &f);
		return;
	}
	/* Every call that writes refuses, and says so at once rather than somewhere deep in the write. */
	DD_EXPECT_OK(t, cdb_test_put_text(b, 11, 1000, 0, "payload-16-bytes"));
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_write(f.db, b, 0, NULL));
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_write(f.db, b, CDB_WRITE_NOSYNC, NULL));
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_truncate_before(f.db, 11, 50, NULL));
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_delete_range(f.db, 11, 0, 10, NULL));
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_symbol_drop(f.db, 11, NULL));
	DD_EXPECT_STATUS(t, DD_ACCESS_DENIED, cdb_symbol_define(f.db, 12, 16, NULL));
	cdb_test_batch_free(t, b);
	/* Reads are as they were. */
	DD_EXPECT_OK(t, cdb_count(f.db, 11, &n, NULL));
	DD_EXPECT_EQ_U64(t, 200, n);
	DD_EXPECT_OK(t, cdb_max_time(f.db, 11, &n, NULL));
	DD_EXPECT_EQ_U64(t, 199, n);
	DD_EXPECT(t, cdb_test_get(f.db, 11, 7, 0, &v));
	DD_EXPECT_EQ_U64(t, 16, v.len);
	DD_EXPECT_EQ_U64(t, 200, cdb_test_scan_count(t, f.db, 11, 0, UINT64_MAX));
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	DD_EXPECT_OK(t, cdb_backup(f.db, dd_string_cstr("ro_backup.dat"), NULL));
	DD_EXPECT_EQ_U64(t, 200, cdb_test_disk_count(t, &f.fs, "ro_backup.dat", 11));
	DD_EXPECT_OK(t, cdb_txn_id(f.db, &txn_after, NULL));
	DD_EXPECT_EQ_U64(t, txn_before, txn_after);
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_count(f.db, 11, &n, NULL));
		DD_EXPECT_EQ_U64(t, 200, n);
	}
	cdb_fixture_close(t, &f);
}

static void write_nosync_and_sync(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_verify_report report;
	uint8_t value[8];
	size_t len = 0;
	uint64_t i;
	uint64_t count = 0;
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
	for (i = 0; i < 500; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put_text(b, 95, i, 0, "tick"));
	}
	DD_EXPECT_OK(t, cdb_batch_put_meta(b, dd_string_cstr("cursor"), dd_string_bytes(dd_string_cstr("42"))));
	flushes = f.fs.flushes;
	DD_EXPECT_OK(t, cdb_write(f.db, b, CDB_WRITE_NOSYNC, NULL));
	DD_EXPECT_EQ_U64(t, flushes, f.fs.flushes);
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_sync(f.db, NULL));
	DD_EXPECT(t, f.fs.flushes > flushes);
	DD_EXPECT_OK(t, cdb_count(f.db, 95, &count, NULL));
	DD_EXPECT_EQ_U64(t, 500, count);
	/* Without an interruption, the completed write is visible without a sync. */
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_count(f.db, 95, &count, NULL));
		DD_EXPECT_EQ_U64(t, 500, count);
		DD_EXPECT_OK(t,
		             cdb_get_meta(f.db, dd_string_cstr("cursor"), dd_slice_u8_make(value, sizeof value), &len, NULL));
		DD_EXPECT_EQ_U64(t, 2, len);
	}
	cdb_fixture_close(t, &f);
}

static void wait_prefetch_backup(dd_test* t)
{
	cdb_fixture f;
	cdb_verify_report report;
	cdb_db* copy;
	uint64_t txn = 0;
	uint64_t got = 0;
	uint64_t count = 0;
	uint64_t slept;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 96, 0, 3000)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_OK(t, cdb_txn_id(f.db, &txn, NULL));
	/* Nothing has committed, so the wait times out rather than hanging, sleeping through the host. */
	slept = f.fs.sleeps_ms;
	DD_EXPECT_STATUS(t, DD_TIMEOUT, cdb_wait_for_txn(f.db, txn, 20, &got, NULL));
	DD_EXPECT_EQ_U64(t, txn, got);
	DD_EXPECT(t, f.fs.sleeps_ms - slept >= 20);
	/* A stale baseline answers at once. */
	slept = f.fs.sleeps_ms;
	DD_EXPECT_OK(t, cdb_wait_for_txn(f.db, txn - 1, 1000, &got, NULL));
	DD_EXPECT_EQ_U64(t, txn, got);
	DD_EXPECT_EQ_U64(t, slept, f.fs.sleeps_ms);
	/* Polling once. */
	DD_EXPECT_STATUS(t, DD_TIMEOUT, cdb_wait_for_txn(f.db, txn, 0, &got, NULL));
	DD_EXPECT_OK(t, cdb_prefetch(f.db, 96, 0, UINT64_MAX, NULL));
	DD_EXPECT_OK(t, cdb_prefetch(f.db, 999999, 0, UINT64_MAX, NULL));
	/* The backup opens, verifies and reads as the original does. */
	DD_EXPECT_OK(t, cdb_backup(f.db, dd_string_cstr("backup.dat"), NULL));
	cdb_test_close(t, f.db);
	f.db = NULL;
	copy = cdb_test_open(t, &f.fs, "backup.dat", cdb_test_cache_pages, false);
	if (copy != NULL)
	{
		DD_EXPECT_OK(t, cdb_count(copy, 96, &count, NULL));
		DD_EXPECT_EQ_U64(t, 3000, count);
		if (!DD_EXPECT_OK(t, cdb_verify(copy, &report, NULL)))
		{
			dd_test_note(t, report.first_error);
		}
		cdb_test_close(t, copy);
	}
	cdb_fixture_close(t, &f);
}

/* Opening the live file to write a copy over it would empty it before a page was copied. */
static void backup_refuses_its_own_file(dd_test* t)
{
	cdb_fixture f;
	cdb_verify_report report;
	uint64_t count = 0;
	size_t size;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 71, 0, 1500)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	size = cdb_mem_fs_size(&f.fs, cdb_test_db);
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_backup(f.db, dd_string_cstr(cdb_test_db), NULL));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_test_last_status(f.db));
	DD_EXPECT_EQ_U64(t, size, cdb_mem_fs_size(&f.fs, cdb_test_db));
	DD_EXPECT_EQ_U64(t, 1500, cdb_test_scan_count(t, f.db, 71, 0, UINT64_MAX));
	if (cdb_fixture_reopen(t, &f, 0, true))
	{
		DD_EXPECT_STATUS(t, DD_EXISTS, cdb_backup(f.db, dd_string_cstr(cdb_test_db), NULL));
		DD_EXPECT_OK(t, cdb_count(f.db, 71, &count, NULL));
		DD_EXPECT_EQ_U64(t, 1500, count);
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	}
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	cdb_fixture_close(t, &f);
}

static void backup_only_publishes_complete_new_files(dd_test* t)
{
	static const cdb_mem_op failures[] = {CDB_MEM_READ, CDB_MEM_WRITE, CDB_MEM_FLUSH, CDB_MEM_PUBLISH};
	cdb_fixture f;
	cdb_db* copy;
	cdb_iter* scan;
	dd_string path = dd_string_cstr("copy.dat");
	size_t i;
	if (!cdb_fixture_open(t, &f, 0) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 0, 2)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	for (i = 0; i < sizeof failures / sizeof failures[0]; ++i)
	{
		/* Skip the two meta refresh reads so this fails while copying the staged file. */
		cdb_mem_fs_fault(&f.fs, failures[i], failures[i] == CDB_MEM_READ ? 3 : 1);
		DD_EXPECT_STATUS(t, DD_IO, cdb_backup(f.db, path, NULL));
		DD_EXPECT(t, !cdb_mem_fs_exists(&f.fs, "copy.dat"));
		DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	}
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	DD_EXPECT_OK(t, cdb_backup(f.db, path, NULL));
	DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 2, 4));
	copy = cdb_test_open(t, &f.fs, "copy.dat", cdb_test_cache_pages, true);
	if (copy != NULL)
	{
		scan = cdb_test_scan(t, copy, 1, 0, UINT64_MAX, 0);
		DD_EXPECT_STATUS(t, DD_EXISTS, cdb_backup(f.db, path, NULL));
		DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_test_lookup(copy, 1, 2, 0));
		cdb_test_iter_free(t, scan);
		cdb_test_close(t, copy);
		DD_EXPECT_EQ_U64(t, 2, cdb_test_disk_count(t, &f.fs, "copy.dat", 1));
	}
	cdb_fixture_close(t, &f);
}

/* ---- The round trip an application makes -------------------------------------------------------------------- */

typedef struct app_bar
{
	double open;
	double high;
	double low;
	double close;
	uint64_t volume;
} app_bar;

enum
{
	APP_BARS = 120
};

static const uint64_t app_btc = 1;
static const uint64_t app_eth = 2;
static const uint64_t app_minute = UINT64_C(60000000000);
static const char app_cursor[] = "offset=120";

static bool same_app_bar(dd_view_u8 value, const app_bar* want)
{
	return dd_view_u8_eq(value, dd_view_of(want, sizeof *want));
}

static void app_write(dd_test* t, cdb_mem_fs* fs, const app_bar* bars)
{
	cdb_db* db = cdb_test_open(t, fs, "app.dat", 64, false);
	cdb_batch* b;
	size_t i;
	bool queued;
	if (db == NULL)
	{
		return;
	}
	b = cdb_test_batch(t);
	queued = b != NULL;
	/* Newest first: the write sorts a batch before it applies it. */
	for (i = APP_BARS; queued && i-- > 0;)
	{
		queued = cdb_test_put(b, app_btc, (uint64_t)i * app_minute, 0, &bars[i], sizeof bars[i]) == DD_OK;
	}
	/* Two fills under one timestamp, told apart by seq. */
	queued = queued && cdb_test_put(b, app_eth, 5 * app_minute, 1, &bars[1], sizeof bars[1]) == DD_OK;
	queued = queued && cdb_test_put(b, app_eth, 5 * app_minute, 0, &bars[0], sizeof bars[0]) == DD_OK;
	queued = queued && cdb_batch_put_meta(b, dd_string_cstr("cursor"),
	                                      dd_view_u8_make((const uint8_t*)app_cursor, sizeof app_cursor - 1)) == DD_OK;
	DD_EXPECT(t, queued);
	DD_EXPECT_EQ_U64(t, APP_BARS + 2, cdb_batch_count(b));
	DD_EXPECT_OK(t, cdb_test_write(db, b));
	cdb_test_batch_free(t, b);
	cdb_test_close(t, db);
}

static void app_read(dd_test* t, cdb_mem_fs* fs, const app_bar* bars)
{
	cdb_db* db = cdb_test_open(t, fs, "app.dat", 64, true);
	cdb_record records[16];
	cdb_record_slice out;
	cdb_found found;
	cdb_symbol_info info;
	cdb_verify_report report;
	app_bar value;
	uint8_t cursor[32];
	size_t len = 0;
	size_t scanned = 0;
	bool in_order = true;
	uint64_t first = 1;
	uint64_t last = 0;
	uint64_t count = 0;
	cdb_iter* it;
	if (db == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_get(db, app_btc, 7 * app_minute, 0, dd_slice_of(&value, sizeof value), &found, NULL));
	DD_EXPECT(t, same_app_bar(dd_view_of(&value, found.len), &bars[7]));
	DD_EXPECT_OK(t, cdb_get_le(db, app_btc, 7 * app_minute + app_minute / 2, dd_slice_of(&value, sizeof value), &found,
	                           NULL));
	DD_EXPECT_EQ_U64(t, 7 * app_minute, found.time);
	DD_EXPECT_EQ_U64(t, 0, found.seq);
	DD_EXPECT(t, same_app_bar(dd_view_of(&value, found.len), &bars[7]));
	DD_EXPECT_OK(t, cdb_get(db, app_eth, 5 * app_minute, 1, dd_slice_of(&value, sizeof value), &found, NULL));
	DD_EXPECT(t, same_app_bar(dd_view_of(&value, found.len), &bars[1]));
	it = cdb_test_scan(t, db, app_btc, 10 * app_minute, 59 * app_minute, 0);
	if (it != NULL)
	{
		size_t got;
		out.p = records;
		out.len = 16;
		while ((got = cdb_iter_next_batch(it, out)) > 0)
		{
			size_t k;
			for (k = 0; k < got; ++k)
			{
				size_t index = 10 + scanned;
				scanned += 1;
				in_order = in_order && records[k].symbol == app_btc &&
				           records[k].time == (uint64_t)index * app_minute && index < APP_BARS &&
				           same_app_bar(records[k].value, &bars[index]);
			}
		}
		DD_EXPECT_OK(t, cdb_iter_status(it, NULL));
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT_EQ_U64(t, 50, scanned);
	DD_EXPECT(t, in_order);
	DD_EXPECT_OK(t, cdb_min_time(db, app_btc, &first, NULL));
	DD_EXPECT_EQ_U64(t, 0, first);
	DD_EXPECT_OK(t, cdb_max_time(db, app_btc, &last, NULL));
	DD_EXPECT_EQ_U64(t, (APP_BARS - 1) * app_minute, last);
	DD_EXPECT_OK(t, cdb_count(db, app_btc, &count, NULL));
	DD_EXPECT_EQ_U64(t, APP_BARS, count);
	DD_EXPECT_OK(t, cdb_symbol_info_get(db, app_eth, &info, NULL));
	DD_EXPECT_EQ_U64(t, 2, info.record_count);
	DD_EXPECT_EQ_U64(t, 5 * app_minute, info.min_time);
	DD_EXPECT_EQ_U64(t, 5 * app_minute, info.max_time);
	DD_EXPECT_OK(t, cdb_get_meta(db, dd_string_cstr("cursor"), dd_slice_u8_make(cursor, sizeof cursor), &len, NULL));
	DD_EXPECT(t, dd_view_u8_eq(dd_view_u8_make(cursor, len),
	                           dd_view_u8_make((const uint8_t*)app_cursor, sizeof app_cursor - 1)));
	DD_EXPECT_OK(t, cdb_verify(db, &report, NULL));
	DD_EXPECT_EQ_U64(t, 2, report.symbols);
	DD_EXPECT_EQ_U64(t, APP_BARS + 2, report.records);
	DD_EXPECT_EQ_U64(t, 0, report.errors);
	cdb_test_close(t, db);
}

/* What an application does: a batch of bars and an ingest cursor committed together, then point, as-of and seq
   reads, a scan in batches, the polling calls and a verify through a read-only handle, and the magic an application
   reads to tell a database file from an older format. */
static void application_round_trip(dd_test* t)
{
	static app_bar bars[APP_BARS];
	cdb_mem_fs fs;
	dd_slice_u8 file;
	uint64_t magic = 0;
	size_t i;
	for (i = 0; i < APP_BARS; ++i)
	{
		double price = 100.0 + (double)i;
		bars[i].open = price;
		bars[i].high = price + 2.0;
		bars[i].low = price - 2.0;
		bars[i].close = price + 1.0;
		bars[i].volume = 1000 + (uint64_t)i;
	}
	cdb_mem_fs_init(&fs, t->alloc);
	app_write(t, &fs, bars);
	app_read(t, &fs, bars);
	file = cdb_mem_fs_bytes(&fs, "app.dat");
	if (DD_EXPECT(t, file.len >= sizeof magic))
	{
		memcpy(&magic, file.p, sizeof magic);
	}
	DD_EXPECT_EQ_U64(t, CDB_MAGIC, magic);
	DD_EXPECT_EQ_U64(t, CDB_MAGIC & 0xFFu, cdb_format_version());
	DD_EXPECT_STR(t, "not found", dd_status_name(DD_NOT_FOUND));
	cdb_mem_fs_free(&fs);
}

static const dd_test_case cases[] = {
	{"api_rejects_null_arguments", api_rejects_null_arguments},
	{"api_misuse_is_diagnosed", api_misuse_is_diagnosed},
	{"readonly_rejects_mutations", readonly_rejects_mutations},
	{"write_nosync_and_sync", write_nosync_and_sync},
	{"wait_prefetch_backup", wait_prefetch_backup},
	{"backup_refuses_its_own_file", backup_refuses_its_own_file},
	{"backup_only_publishes_complete_new_files", backup_only_publishes_complete_new_files},
	{"application_round_trip", application_round_trip},
};

const dd_test_suite cdb_api_suite = {"api", cases, sizeof cases / sizeof cases[0]};
