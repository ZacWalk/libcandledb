/* quickstart.c - write ticks, read as of a timestamp, and scan a range.
   SPDX-License-Identifier: MIT */

#include "candledb_os.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static const uint64_t symbol = 1;
static const uint64_t window_ns = UINT64_C(60000000000);

typedef struct example_tick
{
	uint64_t time;
	uint32_t seq;
	dd_string value;
} example_tick;

static const example_tick ticks[] = {
	{UINT64_C(5000000000), 0, DD_STR("101.25")},
	{UINT64_C(5000000000), 1, DD_STR("101.50")},
	{UINT64_C(8000000000), 0, DD_STR("102.00")},
};

static void* example_alloc(void* ctx, size_t size)
{
	(void)ctx;
	return malloc(size);
}

static void example_free(void* ctx, void* p, size_t size)
{
	(void)ctx;
	(void)size;
	free(p);
}

static dd_status ingest(cdb_db* db, const dd_allocator* alloc, dd_error* error)
{
	cdb_batch_config config = {.alloc = alloc};
	cdb_batch* batch = NULL;
	dd_status s = cdb_batch_create(&config, alloc, &batch);
	size_t i;
	for (i = 0; s == DD_OK && i < sizeof ticks / sizeof ticks[0]; ++i)
	{
		const example_tick* tick = &ticks[i];
		/* Only this demo replays the same sample on every run. With unique live keys, use flags = 0. */
		s = cdb_batch_put(batch, symbol, tick->time, tick->seq, dd_string_bytes(tick->value), CDB_PUT_OVERWRITE);
	}
	if (s != DD_OK)
	{
		(void)dd_fail(error, s, dd_status_name(s));
	}
	else
	{
		s = cdb_write(db, batch, 0, error);
	}
	cdb_batch_destroy(batch, alloc);
	return s;
}

static void print_tick(uint64_t time, uint32_t seq, dd_view_u8 value)
{
	(void)printf("%" PRIu64 "/%" PRIu32 ": ", time, seq);
	if (value.len != 0)
	{
		(void)fwrite(value.p, 1, value.len, stdout);
	}
	(void)putchar('\n');
}

static dd_status read_ticks(cdb_db* db, const dd_allocator* alloc, dd_error* error)
{
	uint8_t value[64];
	cdb_found found;
	uint64_t latest;
	cdb_iter* iter = NULL;
	cdb_record record;
	cdb_diagnostic diagnostic;
	size_t count = 0;
	dd_status s = cdb_get_le(db, symbol, ticks[0].time, dd_slice_of(value, sizeof value), &found, error);
	if (s != DD_OK)
	{
		return s;
	}
	(void)printf("As of first timestamp: ");
	print_tick(found.time, found.seq, dd_view_of(value, found.len));
	s = cdb_max_time(db, symbol, &latest, error);
	if (s == DD_OK)
	{
		cdb_scan scan = {.symbols = {&symbol, 1},
		                 .time_lo = latest > window_ns ? latest - window_ns : 0,
		                 .time_hi = latest,
		                 .flags = CDB_SCAN_NONBLOCKING};
		s = cdb_iter_create(db, &scan, alloc, &iter, error);
	}
	if (s != DD_OK)
	{
		return s;
	}
	while (cdb_iter_next(iter, &record))
	{
		print_tick(record.time, record.seq, record.value);
		count += 1;
	}
	s = cdb_iter_status(iter, &diagnostic);
	cdb_iter_destroy(iter, alloc);
	if (s != DD_OK)
	{
		*error = diagnostic.error;
		return s;
	}
	(void)printf("Sample trades: %zu\n", count);
	return DD_OK;
}

int main(int argc, char** argv)
{
	const dd_allocator alloc = {.alloc = example_alloc, .free = example_free};
	cdb_os os = {.alloc = &alloc};
	cdb_config config = {.host = cdb_os_host(&os), .cache_pages = CDB_MIN_CACHE_PAGES};
	cdb_db* db = NULL;
	dd_error error = {0};
	dd_status s;
	if (argc != 2)
	{
		(void)fputs("Usage: candledb_quickstart <path-to-dedicated-example-file>\n", stderr);
		return EXIT_FAILURE;
	}
	config.path = dd_string_cstr(argv[1]);
	s = cdb_db_create(&config, &alloc, &db, &error);
	if (s == DD_OK)
	{
		s = ingest(db, &alloc, &error);
	}
	if (s == DD_OK)
	{
		s = read_ticks(db, &alloc, &error);
	}
	cdb_db_destroy(db, &alloc);
	if (s != DD_OK)
	{
		(void)fprintf(stderr, "candledb: %s\n", error.text);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
