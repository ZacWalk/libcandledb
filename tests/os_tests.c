/* os_tests.c - the operating system's host (candledb_os.h) on real files, made in the test's own working folder and
   removed again: a round trip, two handles on one file, UTF-8 names, backups, files that are not databases, a folder
   that is refused, and an offset past INT64_MAX.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

#include "candledb_os.h"

static const char os_db[] = "candledb_os.dat";
static const char os_db_other_name[] = "./candledb_os.dat";
static const char os_copy[] = "candledb_os.bak";
/* e-acute and a CJK ideograph: a name the system's narrow API mangles on Windows. */
static const char utf8_db[] = "candledb_\xc3\xa9\xe6\xbc\xa2.dat";
static const char utf8_copy[] = "candledb_\xc3\xa9\xe6\xbc\xa2.bak";

static cdb_config os_config(cdb_os* os, const char* path, bool readonly)
{
	cdb_config config;
	memset(&config, 0, sizeof config);
	config.host = cdb_os_host(os);
	config.path = dd_string_cstr(path);
	config.cache_pages = cdb_test_cache_pages;
	config.readonly = readonly;
	return config;
}

static dd_status os_open_status(dd_test* t, cdb_os* os, const char* path, bool readonly, cdb_db** out)
{
	cdb_config config = os_config(os, path, readonly);
	dd_error e;
	dd_status s = cdb_db_create(&config, t->alloc, out, &e);
	if (s != DD_OK && s != DD_NOT_FOUND && s != DD_MALFORMED)
	{
		dd_test_note(t, e.text);
	}
	return s;
}

static cdb_db* os_open(dd_test* t, cdb_os* os, const char* path, bool readonly)
{
	cdb_db* db = NULL;
	if (!DD_EXPECT_OK(t, os_open_status(t, os, path, readonly, &db)))
	{
		return NULL;
	}
	return db;
}

static void os_clean(cdb_os* os, const char* path)
{
	(void)cdb_os_remove(os, dd_string_cstr(path), NULL);
}

/* The file's size through the host; UINT64_MAX when it is not there. */
static uint64_t os_size(cdb_os* os, const char* path)
{
	cdb_host host = cdb_os_host(os);
	cdb_file file;
	uint64_t size;
	if (host.open(host.ctx, dd_string_cstr(path), CDB_OPEN_READ, &file, NULL) != DD_OK)
	{
		return UINT64_MAX;
	}
	size = file.reader.size(file.reader.ctx);
	host.close(host.ctx, &file);
	return size;
}

/* Writes bytes as the whole of path, through the host. */
static bool os_put(cdb_os* os, const char* path, dd_view_u8 bytes)
{
	cdb_host host = cdb_os_host(os);
	cdb_file file;
	bool ok;
	if (host.open(host.ctx, dd_string_cstr(path), CDB_OPEN_WRITE, &file, NULL) != DD_OK)
	{
		return false;
	}
	ok = file.writer.resize(file.writer.ctx, 0) == DD_OK && file.writer.write_at(file.writer.ctx, 0, bytes) == DD_OK;
	host.close(host.ctx, &file);
	return ok;
}

static uint64_t os_count(dd_test* t, cdb_os* os, const char* path, uint64_t symbol)
{
	cdb_db* db = NULL;
	uint64_t count = UINT64_MAX;
	if (os_open_status(t, os, path, true, &db) != DD_OK)
	{
		return UINT64_MAX;
	}
	if (cdb_count(db, symbol, &count, NULL) != DD_OK)
	{
		count = UINT64_MAX;
	}
	cdb_db_destroy(db, t->alloc);
	return count;
}

static void os_round_trip(dd_test* t)
{
	cdb_os os;
	cdb_db* db;
	cdb_verify_report report;
	uint64_t count = 0;
	os.alloc = t->alloc;
	os_clean(&os, os_db);
	db = os_open(t, &os, os_db, false);
	if (db == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_test_seed(t, db, 1, 0, 2000));
	DD_EXPECT_OK(t, cdb_sync(db, NULL));
	cdb_test_close(t, db);
	DD_EXPECT(t, os_size(&os, os_db) >= (uint64_t)CDB_RESERVED_PAGES * CDB_PAGE_SIZE);
	db = os_open(t, &os, os_db, false);
	if (db != NULL)
	{
		DD_EXPECT_OK(t, cdb_count(db, 1, &count, NULL));
		DD_EXPECT_EQ_U64(t, 2000, count);
		DD_EXPECT(t, cdb_test_value_is(db, 1, 1999, 0, "0123456789abcdef"));
		DD_EXPECT_EQ_U64(t, 2000, cdb_test_scan_count(t, db, 1, 0, UINT64_MAX));
		DD_EXPECT_OK(t, cdb_verify(db, &report, NULL));
		cdb_test_close(t, db);
	}
	DD_EXPECT_EQ_U64(t, 2000, os_count(t, &os, os_db, 1));
	DD_EXPECT_OK(t, cdb_os_remove(&os, dd_string_cstr(os_db), NULL));
	DD_EXPECT_EQ_U64(t, UINT64_MAX, os_size(&os, os_db));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_os_remove(&os, dd_string_cstr(os_db), NULL));
}

/* Two handles on one file, as two processes have, through the system's own locks. */
static void os_two_handles(dd_test* t)
{
	cdb_os os;
	cdb_db* writer;
	cdb_db* reader;
	cdb_batch* b;
	uint64_t i;
	os.alloc = t->alloc;
	os_clean(&os, os_db);
	writer = os_open(t, &os, os_db, false);
	reader = writer != NULL ? os_open(t, &os, os_db, false) : NULL;
	b = cdb_test_batch(t);
	for (i = 0; writer != NULL && reader != NULL && b != NULL && i < 100; ++i)
	{
		uint64_t max = 0;
		cdb_batch_clear(b);
		DD_EXPECT_OK(t, cdb_test_put(b, 1, i + 200, 0, &i, sizeof i));
		if (!DD_EXPECT_OK(t, cdb_write(writer, b, CDB_WRITE_NOSYNC, NULL)) ||
		    !DD_EXPECT_OK(t, cdb_max_time(reader, 1, &max, NULL)) || !DD_EXPECT_EQ_U64(t, i + 200, max))
		{
			break;
		}
	}
	cdb_test_batch_free(t, b);
	cdb_test_close(t, reader);
	cdb_test_close(t, writer);
	DD_EXPECT_EQ_U64(t, 100, os_count(t, &os, os_db, 1));
	os_clean(&os, os_db);
}

/* Names are UTF-8 everywhere; on Windows that takes the wide file API. */
static void os_utf8_paths(dd_test* t)
{
	cdb_os os;
	cdb_db* db;
	os.alloc = t->alloc;
	os_clean(&os, utf8_db);
	os_clean(&os, utf8_copy);
	db = os_open(t, &os, utf8_db, false);
	if (db == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_test_seed(t, db, 74, 0, 100));
	DD_EXPECT_OK(t, cdb_backup(db, dd_string_cstr(utf8_copy), NULL));
	cdb_test_close(t, db);
	DD_EXPECT(t, os_size(&os, utf8_db) != UINT64_MAX);
	DD_EXPECT(t, os_size(&os, utf8_copy) != UINT64_MAX);
	DD_EXPECT_EQ_U64(t, 100, os_count(t, &os, utf8_copy, 74));
	DD_EXPECT_OK(t, cdb_os_remove(&os, dd_string_cstr(utf8_db), NULL));
	DD_EXPECT_OK(t, cdb_os_remove(&os, dd_string_cstr(utf8_copy), NULL));
}

/* The system says whether two names are one file: a backup onto the live file under another spelling is refused. */
static void os_backup_refuses_its_own_file(dd_test* t)
{
	cdb_os os;
	cdb_db* db;
	cdb_stats stats;
	uint64_t size;
	os.alloc = t->alloc;
	os_clean(&os, os_db);
	os_clean(&os, os_copy);
	db = os_open(t, &os, os_db, false);
	if (db == NULL)
	{
		return;
	}
	DD_EXPECT_OK(t, cdb_test_seed(t, db, 71, 0, 1500));
	size = os_size(&os, os_db);
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_backup(db, dd_string_cstr(os_db), NULL));
	DD_EXPECT_STATUS(t, DD_EXISTS, cdb_backup(db, dd_string_cstr(os_db_other_name), NULL));
	DD_EXPECT_EQ_U64(t, size, os_size(&os, os_db));
	DD_EXPECT_EQ_U64(t, 1500, cdb_test_scan_count(t, db, 71, 0, UINT64_MAX));
	/* A destination created after staging starts must still not be replaced. */
	{
		cdb_host host = cdb_os_host(&os);
		cdb_file staged;
		dd_string path = dd_string_cstr(os_copy);
		if (DD_EXPECT_OK(t, host.open(host.ctx, path, CDB_OPEN_STAGE, &staged, NULL)))
		{
			DD_EXPECT_OK(t, staged.writer.write_at(staged.writer.ctx, 0, dd_string_bytes(dd_string_cstr("staged"))));
			DD_EXPECT(t, os_put(&os, os_copy, dd_string_bytes(dd_string_cstr("already here"))));
			DD_EXPECT_STATUS(t, DD_EXISTS, host.publish(host.ctx, &staged, path, NULL));
			host.close(host.ctx, &staged);
		}
		DD_EXPECT_STATUS(t, DD_EXISTS, cdb_backup(db, path, NULL));
		DD_EXPECT_EQ_U64(t, sizeof "already here" - 1, os_size(&os, os_copy));
		os_clean(&os, os_copy);
	}
	DD_EXPECT_OK(t, cdb_backup(db, dd_string_cstr(os_copy), NULL));
	cdb_stats_get(db, &stats);
	cdb_test_close(t, db);
	/* The extent alone: not the undo journal's space past it. */
	DD_EXPECT_EQ_U64(t, stats.total_pages * CDB_PAGE_SIZE, os_size(&os, os_copy));
	DD_EXPECT_EQ_U64(t, 1500, os_count(t, &os, os_copy, 71));
	DD_EXPECT_EQ_U64(t, 1500, os_count(t, &os, os_db, 71));
	os_clean(&os, os_db);
	os_clean(&os, os_copy);
}

/* A read-only open of a missing file fails and creates nothing; a file that is not a database is left as it was. */
static void os_foreign_and_missing_files(dd_test* t)
{
	static const char text[] = "not a database\n";
	cdb_os os;
	cdb_db* db = NULL;
	os.alloc = t->alloc;
	os_clean(&os, os_db);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, os_open_status(t, &os, os_db, true, &db));
	DD_EXPECT(t, db == NULL);
	DD_EXPECT_EQ_U64(t, UINT64_MAX, os_size(&os, os_db));
	DD_EXPECT(t, os_put(&os, os_db, dd_view_u8_make((const uint8_t*)text, sizeof text - 1)));
	DD_EXPECT_STATUS(t, DD_MALFORMED, os_open_status(t, &os, os_db, false, &db));
	DD_EXPECT_STATUS(t, DD_MALFORMED, os_open_status(t, &os, os_db, true, &db));
	DD_EXPECT(t, db == NULL);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_os_remove(&os, dd_string_make(NULL, 1), NULL));
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT,
	                 cdb_os_remove(&os, dd_string_make((const uint8_t*)os_db, sizeof os_db), NULL));
	DD_EXPECT_EQ_U64(t, sizeof text - 1, os_size(&os, os_db));
	os_clean(&os, os_db);
}

/* A folder is DD_IS_DIRECTORY to open, read or write, through the host and as a store, and nothing is made of it. The
   test's own folder is one. */
static void os_folder_is_refused(dd_test* t)
{
	cdb_os os;
	cdb_host host;
	cdb_file file;
	cdb_db* db = NULL;
	os.alloc = t->alloc;
	host = cdb_os_host(&os);
	DD_EXPECT_STATUS(t, DD_IS_DIRECTORY, host.open(host.ctx, dd_string_cstr("."), CDB_OPEN_READ, &file, NULL));
	DD_EXPECT_STATUS(t, DD_IS_DIRECTORY, host.open(host.ctx, dd_string_cstr("."), CDB_OPEN_WRITE, &file, NULL));
	DD_EXPECT_STATUS(t, DD_IS_DIRECTORY, os_open_status(t, &os, ".", true, &db));
	DD_EXPECT_STATUS(t, DD_IS_DIRECTORY, os_open_status(t, &os, ".", false, &db));
	DD_EXPECT(t, db == NULL);
}

/* An offset past INT64_MAX is DD_TOO_LARGE for a read and for a write, before the system is asked anything. */
static void os_offset_beyond_int64_is_too_large(dd_test* t)
{
	cdb_os os;
	cdb_host host;
	cdb_file file;
	uint8_t byte = 0;
	size_t got = 0;
	os.alloc = t->alloc;
	os_clean(&os, os_db);
	host = cdb_os_host(&os);
	if (DD_EXPECT_OK(t, host.open(host.ctx, dd_string_cstr(os_db), CDB_OPEN_WRITE, &file, NULL)))
	{
		DD_EXPECT_STATUS(t, DD_TOO_LARGE,
		                 file.reader.read_at(file.reader.ctx, (uint64_t)INT64_MAX, dd_slice_u8_make(&byte, 1), &got));
		DD_EXPECT_STATUS(t, DD_TOO_LARGE,
		                 file.writer.write_at(file.writer.ctx, (uint64_t)INT64_MAX, dd_view_u8_make(&byte, 1)));
		host.close(host.ctx, &file);
	}
	os_clean(&os, os_db);
}

static const dd_test_case cases[] = {
	{"os_round_trip", os_round_trip},
	{"os_two_handles", os_two_handles},
	{"os_utf8_paths", os_utf8_paths},
	{"os_backup_refuses_its_own_file", os_backup_refuses_its_own_file},
	{"os_foreign_and_missing_files", os_foreign_and_missing_files},
	{"os_folder_is_refused", os_folder_is_refused},
	{"os_offset_beyond_int64_is_too_large", os_offset_beyond_int64_is_too_large},
};

const dd_test_suite cdb_os_suite = {"os", cases, sizeof cases / sizeof cases[0]};
