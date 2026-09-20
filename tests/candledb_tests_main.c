/* candledb_tests_main.c - runs libcandledb's suites. Beside dd_test.h's arguments it takes --cache PAGES, the page
   cache of every store a test opens, so a low-memory pass flushes out a leaked pin.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

static const dd_test_suite* const suites[] = {&cdb_basic_suite,     &cdb_retention_suite, &cdb_spill_suite,
                                              &cdb_keys_suite,      &cdb_scan_suite,      &cdb_fixed_suite,
                                              &cdb_integrity_suite, &cdb_api_suite,       &cdb_fault_suite,
                                              &cdb_crash_suite,     &cdb_memory_suite,    &cdb_host_suite,
                                              &cdb_os_suite};

enum
{
	MAX_ARGS = 64
};

/* text as a number of pages from CDB_MIN_CACHE_PAGES to 65536; 0 when it is not one. */
static uint32_t parse_pages(const char* text)
{
	uint32_t n = 0;
	const char* p;
	if (text == NULL || *text == '\0')
	{
		return 0;
	}
	for (p = text; *p != '\0'; ++p)
	{
		if (*p < '0' || *p > '9' || n > 65536)
		{
			return 0;
		}
		n = n * 10 + (uint32_t)(*p - '0');
	}
	return n >= CDB_MIN_CACHE_PAGES && n <= 65536 ? n : 0;
}

int main(int argc, char** argv)
{
	char* args[MAX_ARGS];
	int count = 0;
	int i;
	for (i = 0; i < argc; ++i)
	{
		if (strcmp(argv[i], "--cache") == 0)
		{
			uint32_t pages = i + 1 < argc ? parse_pages(argv[i + 1]) : 0;
			if (pages == 0)
			{
				(void)fprintf(stderr, "usage: candledb_tests [--cache PAGES] [--list] [--data DIR] [pattern...]\n"
				                      "  PAGES: 64 KB cache pages for each store, 16 to 65536 (default 512)\n");
				return 2;
			}
			cdb_test_cache_pages = pages;
			i += 1;
			continue;
		}
		if (count == MAX_ARGS)
		{
			(void)fprintf(stderr, "candledb_tests: too many arguments\n");
			return 2;
		}
		args[count] = argv[i];
		count += 1;
	}
	(void)printf("libcandledb %" PRIu32 ", file format %" PRIu32 ", %" PRIu32 "-page caches\n", cdb_version(),
	             cdb_format_version(), cdb_test_cache_pages);
	return dd_test_main(count, args, suites, sizeof suites / sizeof suites[0]);
}

/* The crash handlers, which need the system's headers. */
#define DD_TEST_MAIN 1
#include "dd_test.h"
