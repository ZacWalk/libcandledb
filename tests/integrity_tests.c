/* integrity_tests.c - cdb_verify, page checksums, the two CRC-32C paths, the handle's own invariants, files that are
   not databases, a verify that needs a free cache slot, and how failures are reported.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

#include "cdb_base.h"

static void verify_clean(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_verify_report report;
	uint8_t payload[64];
	uint64_t s;
	uint64_t i;
	uint64_t c50 = 0;
	uint64_t c51 = 0;
	uint64_t c52 = 0;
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
	/* Splits, mid-leaf inserts, ties, corrections and deletes, so verify has structure to walk. */
	memset(payload, 5, sizeof payload);
	for (s = 50; s < 53; ++s)
	{
		for (i = 0; i < 2000; ++i)
		{
			DD_EXPECT_OK(t, cdb_test_put(b, s, i, (uint32_t)(i % 3), payload, sizeof payload));
		}
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_batch_clear(b);
	for (i = 0; i < 2000; i += 7)
	{
		DD_EXPECT_OK(t, cdb_batch_del(b, 51, i, (uint32_t)(i % 3)));
	}
	for (i = 0; i < 500; i += 3)
	{
		DD_EXPECT_OK(t, cdb_test_put_over(b, 52, i, (uint32_t)(i % 3), "short", 5));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_truncate_before(f.db, 50, 400, NULL));
	DD_EXPECT_OK(t, cdb_delete_range(f.db, 52, 1000, 1200, NULL));
	if (!DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL)))
	{
		dd_test_note(t, report.first_error);
	}
	DD_EXPECT_EQ_U64(t, 0, report.errors);
	DD_EXPECT_EQ_U64(t, 0, (uint64_t)report.first_error[0]);
	DD_EXPECT_EQ_U64(t, 3, report.symbols);
	DD_EXPECT(t, report.leaves > 3);
	DD_EXPECT_OK(t, cdb_count(f.db, 50, &c50, NULL));
	DD_EXPECT_OK(t, cdb_count(f.db, 51, &c51, NULL));
	DD_EXPECT_OK(t, cdb_count(f.db, 52, &c52, NULL));
	DD_EXPECT_EQ_U64(t, c50 + c51 + c52, report.records);
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	}
	cdb_fixture_close(t, &f);
}

/* Pins directory pages 2 to 16, which fill slots 0 to 14 of a fresh handle, and then page 17, which takes the last slot.
   Pages 2 to 16 are let go, so a walk has slots of its own; page 17 stays pinned, and dirty when asked. */
static void hold_last_slot(dd_test* t, cdb_db* db, bool dirty)
{
	uint32_t page;
	for (page = 2; page < 17; ++page)
	{
		DD_EXPECT(t, cdb_debug_hold(db, page, false));
	}
	DD_EXPECT(t, cdb_debug_hold(db, 17, dirty));
	for (page = 2; page < 17; ++page)
	{
		cdb_debug_unpin(db, page);
	}
}

/* Verify maps each page's owner in cache slots it borrows, and a cache whose last slot is pinned or dirty has none to
   lend. Verify refuses with DD_LIMIT then, rather than pass with its ownership checks never made; with a free slot
   below the taken ones, it checks every page. */
static void verify_needs_a_free_cache_slot(dd_test* t)
{
	cdb_fixture f;
	cdb_verify_report report;
	uint64_t count = 0;
	if (!cdb_fixture_open(t, &f, CDB_MIN_CACHE_PAGES) || !DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 1, 0, 2000)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	if (cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, false))
	{
		hold_last_slot(t, f.db, false);
		DD_EXPECT_STATUS(t, DD_LIMIT, cdb_verify(f.db, &report, NULL));
		cdb_debug_unpin(f.db, 17);
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
		DD_EXPECT_EQ_U64(t, 0, report.errors);
		DD_EXPECT_OK(t, cdb_count(f.db, 1, &count, NULL));
		DD_EXPECT_EQ_U64(t, 2000, count);
	}
	if (cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, false))
	{
		hold_last_slot(t, f.db, true);
		cdb_debug_unpin(f.db, 17);
		DD_EXPECT_STATUS(t, DD_LIMIT, cdb_verify(f.db, &report, NULL));
	}
	if (cdb_fixture_reopen(t, &f, CDB_MIN_CACHE_PAGES, false))
	{
		DD_EXPECT(t, cdb_debug_hold(f.db, 2, false));
		DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
		DD_EXPECT_EQ_U64(t, 0, report.errors);
		DD_EXPECT_EQ_U64(t, 1, report.symbols);
		cdb_debug_unpin(f.db, 2);
	}
	cdb_fixture_close(t, &f);
}

static void page_checksum_detects_corruption(dd_test* t)
{
	cdb_fixture f;
	cdb_batch* b;
	cdb_verify_report report;
	cdb_diagnostic d;
	cdb_found found;
	cdb_iter* it;
	cdb_record r;
	uint8_t payload[64];
	uint64_t i;
	size_t seen = 0;
	dd_error e;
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
	memset(payload, 2, sizeof payload);
	for (i = 0; i < 3000; ++i)
	{
		DD_EXPECT_OK(t, cdb_test_put(b, 60, i, 0, payload, sizeof payload));
	}
	DD_EXPECT_OK(t, cdb_test_write(f.db, b));
	cdb_test_batch_free(t, b);
	DD_EXPECT_OK(t, cdb_verify(f.db, &report, NULL));
	cdb_test_close(t, f.db);
	f.db = NULL;
	/* Page 18 is the symbol's root, 19 its first leaf: damage the leaf's values, which a store without checksums
	   would serve as they are. */
	DD_EXPECT(t, cdb_mem_fs_damage(&f.fs, cdb_test_db, CDB_RESERVED_PAGES + 1, 40000));
	/* The meta pages are whole, so it opens. */
	f.db = cdb_test_open(t, &f.fs, cdb_test_db, cdb_test_cache_pages, false);
	if (f.db == NULL)
	{
		cdb_fixture_close(t, &f);
		return;
	}
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_verify(f.db, &report, NULL));
	DD_EXPECT(t, report.errors > 0);
	DD_EXPECT(t, report.first_error[0] != '\0');
	/* A read of the damaged page fails loudly rather than giving back garbage, and says which page. */
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_get(f.db, 60, 0, 0, dd_slice_u8_make(payload, sizeof payload), &found, &e));
	DD_EXPECT_STATUS(t, DD_MALFORMED, e.status);
	cdb_db_last_error(f.db, &d);
	DD_EXPECT_STATUS(t, DD_MALFORMED, d.error.status);
	DD_EXPECT_EQ_U64(t, CDB_RESERVED_PAGES + 1, d.page);
	/* A scan stops at the damaged page, and says so: the end of the data it is not, or a backtest runs on a series
	   cut short. */
	it = cdb_test_scan(t, f.db, 60, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		while (cdb_iter_next(it, &r))
		{
			seen += 1;
		}
		DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_iter_status(it, &d));
		DD_EXPECT_EQ_U64(t, CDB_RESERVED_PAGES + 1, d.page);
		cdb_test_iter_free(t, it);
	}
	DD_EXPECT(t, seen < 3000);
	cdb_fixture_close(t, &f);
}

/* Where the format keeps the links the tests below damage (the layouts in src/candledb.c): a meta's commit number and
   free-list head, a free-list page's count and entries, a root's first and last leaves and node page, a leaf's
   neighbours, index node and value slots, an index node's height and links, and a directory slot. */
enum
{
	META_TXN = 8,
	META_FREE_LIST = 24,
	FREE_COUNT = 4,
	FREE_ENTRIES = 16,
	ROOT_SYMBOL = 0,
	ROOT_FIRST_LEAF = 40,
	ROOT_LAST_LEAF = 44,
	ROOT_NODE_PAGE = 56,
	LEAF_PREV = 32,
	LEAF_NEXT = 36,
	LEAF_NODE = 40,
	SLOT_SIZE = 20,
	SLOT_OFFSET = 12,
	NODE_PAGE_HEADER = 16,
	NODE_SIZE = 148,
	NODE_LEVEL = 16,
	NODE_FORWARD = 20,
	DIR_SLOT_SIZE = 16
};

enum
{
	CYCLE_SYMBOL = 80,
	CYCLE_FIRST = 1000,
	CYCLE_END = 6000,     /* past the last record */
	CYCLE_BOUND = 1000000 /* records a scan may give before the test calls it endless */
};

static uint32_t file_u32(dd_slice_u8 file, uint32_t page, size_t offset)
{
	uint32_t v;
	memcpy(&v, file.p + (size_t)page * CDB_PAGE_SIZE + offset, sizeof v);
	return v;
}

static uint64_t file_u64(dd_slice_u8 file, uint32_t page, size_t offset)
{
	uint64_t v;
	memcpy(&v, file.p + (size_t)page * CDB_PAGE_SIZE + offset, sizeof v);
	return v;
}

/* Rewrites bytes of a closed store's page and restamps the page's checksum, so only the structure is damaged. */
static void file_put(dd_slice_u8 file, uint32_t page, size_t offset, const void* bytes, size_t len)
{
	uint8_t* p = file.p + (size_t)page * CDB_PAGE_SIZE;
	uint32_t crc;
	memcpy(p + offset, bytes, len);
	crc = cdb_crc32c_soft(dd_view_u8_make(p, CDB_PAGE_SIZE - 4));
	memcpy(p + CDB_PAGE_SIZE - 4, &crc, sizeof crc);
}

static void file_put_u32(dd_slice_u8 file, uint32_t page, size_t offset, uint32_t value)
{
	file_put(file, page, offset, &value, sizeof value);
}

static void file_put_u64(dd_slice_u8 file, uint32_t page, size_t offset, uint64_t value)
{
	file_put(file, page, offset, &value, sizeof value);
}

static bool file_holds_page(dd_slice_u8 file, uint32_t page)
{
	return page < file.len / CDB_PAGE_SIZE;
}

/* The meta page a store opens on: the newer of the two, both being whole. */
static uint32_t file_active_meta(dd_slice_u8 file)
{
	uint64_t a;
	uint64_t b;
	memcpy(&a, file.p + (size_t)CDB_META_A_PAGE * CDB_PAGE_SIZE + META_TXN, sizeof a);
	memcpy(&b, file.p + (size_t)CDB_META_B_PAGE * CDB_PAGE_SIZE + META_TXN, sizeof b);
	return a >= b ? (uint32_t)CDB_META_A_PAGE : (uint32_t)CDB_META_B_PAGE;
}

/* Opens a store holding one symbol over several leaves, then closes it and links the last leaf forward to the first
   and the first back to the last: every page reads, but the leaf chain loops both ways. */
static bool leaf_cycle(dd_test* t, cdb_fixture* f)
{
	dd_slice_u8 file;
	uint32_t first;
	uint32_t last;
	if (!cdb_fixture_open(t, f, 0))
	{
		return false;
	}
	if (!DD_EXPECT_OK(t, cdb_test_seed(t, f->db, CYCLE_SYMBOL, CYCLE_FIRST, CYCLE_END)))
	{
		cdb_fixture_close(t, f);
		return false;
	}
	cdb_test_close(t, f->db);
	f->db = NULL;
	/* Page 18, the first page after the reserved ones, is the first symbol's root. */
	file = cdb_mem_fs_bytes(&f->fs, cdb_test_db);
	if (!DD_EXPECT(t, file_holds_page(file, CDB_RESERVED_PAGES)) ||
	    !DD_EXPECT_EQ_U64(t, CYCLE_SYMBOL, file_u32(file, CDB_RESERVED_PAGES, ROOT_SYMBOL)))
	{
		cdb_fixture_close(t, f);
		return false;
	}
	first = file_u32(file, CDB_RESERVED_PAGES, ROOT_FIRST_LEAF);
	last = file_u32(file, CDB_RESERVED_PAGES, ROOT_LAST_LEAF);
	if (!DD_EXPECT(t, first != last && file_holds_page(file, first) && file_holds_page(file, last)))
	{
		cdb_fixture_close(t, f);
		return false;
	}
	file_put_u32(file, last, LEAF_NEXT, first);
	file_put_u32(file, first, LEAF_PREV, last);
	if (!cdb_fixture_reopen(t, f, 0, false))
	{
		cdb_fixture_close(t, f);
		return false;
	}
	return true;
}

/* Reads a scan of the looping chain, and frees it: it must end, well short of the bound, saying the file is damaged
   and where. */
static void expect_scan_refused(dd_test* t, cdb_iter* it)
{
	cdb_record r;
	cdb_diagnostic d;
	size_t seen = 0;
	if (it == NULL)
	{
		return;
	}
	while (seen < CYCLE_BOUND && cdb_iter_next(it, &r))
	{
		seen += 1;
	}
	DD_EXPECT(t, seen < CYCLE_BOUND);
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_iter_status(it, &d));
	DD_EXPECT(t, d.page != CDB_INVALID_PAGE);
	cdb_test_iter_free(t, it);
}

/* A scan of a leaf chain that loops - forward, backward or merged - stops with DD_MALFORMED once it has followed more
   links than the file has pages, rather than giving the same records forever. */
static void leaf_cycle_ends_scans(dd_test* t)
{
	static const uint64_t symbols[1] = {CYCLE_SYMBOL};
	cdb_fixture f;
	if (!leaf_cycle(t, &f))
	{
		return;
	}
	expect_scan_refused(t, cdb_test_scan(t, f.db, CYCLE_SYMBOL, 0, UINT64_MAX, 0));
	expect_scan_refused(t, cdb_test_scan(t, f.db, CYCLE_SYMBOL, 0, UINT64_MAX, CDB_SCAN_REVERSE));
	expect_scan_refused(t, cdb_test_scan_merge(t, f.db, symbols, 1, 0, UINT64_MAX, 0));
	cdb_fixture_close(t, &f);
}

/* A lookup that walks the loop looking for a key it never meets stops the same way; one that meets its key is
   answered; and verify reports the chain. */
static void leaf_cycle_ends_lookups(dd_test* t)
{
	cdb_fixture f;
	cdb_verify_report report;
	cdb_found found;
	uint8_t value[16];
	dd_error e;
	if (!leaf_cycle(t, &f))
	{
		return;
	}
	DD_EXPECT_STATUS(t, DD_MALFORMED,
	                 cdb_get_ge(f.db, CYCLE_SYMBOL, CYCLE_END, dd_slice_u8_make(value, sizeof value), &found, &e));
	DD_EXPECT_STATUS(t, DD_MALFORMED, e.status);
	DD_EXPECT_STATUS(t, DD_MALFORMED,
	                 cdb_get_le(f.db, CYCLE_SYMBOL, CYCLE_FIRST - 1, dd_slice_u8_make(value, sizeof value), &found,
	                            &e));
	DD_EXPECT(t, cdb_test_value_is(f.db, CYCLE_SYMBOL, CYCLE_FIRST, 0, "0123456789abcdef"));
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_verify(f.db, &report, NULL));
	DD_EXPECT(t, report.errors > 0);
	cdb_fixture_close(t, &f);
}

/* A free list that names a page outside the data pages - here a directory page, by an entry or by its head - would
   hand that page out to be overwritten. The allocation is refused, naming the page that holds the bad link, before
   anything is written; and verify says which link is out of range. */
static void free_list_out_of_range_is_refused(dd_test* t)
{
	static const uint32_t directory_page = CDB_SYMDIR_START + 1;
	uint32_t k;
	for (k = 0; k < 2; ++k)
	{
		cdb_fixture f;
		cdb_verify_report report;
		cdb_diagnostic d;
		dd_slice_u8 file;
		uint32_t meta;
		uint32_t head;
		uint32_t count;
		uint32_t named;
		uint64_t kept = 0;
		if (!cdb_fixture_open(t, &f, 0))
		{
			return;
		}
		DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 90, 0, 5000));
		DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 91, 0, 5000));
		DD_EXPECT_OK(t, cdb_symbol_drop(f.db, 90, NULL));
		cdb_test_close(t, f.db);
		f.db = NULL;
		file = cdb_mem_fs_bytes(&f.fs, cdb_test_db);
		meta = file_active_meta(file);
		head = file_u32(file, meta, META_FREE_LIST);
		if (!DD_EXPECT(t, head >= (uint32_t)CDB_RESERVED_PAGES && file_holds_page(file, head)))
		{
			cdb_fixture_close(t, &f);
			return;
		}
		count = file_u32(file, head, FREE_COUNT);
		if (!DD_EXPECT(t, count > 0))
		{
			cdb_fixture_close(t, &f);
			return;
		}
		if (k == 0)
		{
			/* The entry the next allocation takes. */
			file_put_u32(file, head, FREE_ENTRIES + (size_t)4 * (count - 1), directory_page);
			named = head;
		}
		else
		{
			file_put_u32(file, meta, META_FREE_LIST, directory_page);
			named = directory_page;
		}
		if (cdb_fixture_reopen(t, &f, 0, false))
		{
			DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_seed(t, f.db, 92, 0, 10));
			cdb_db_last_error(f.db, &d);
			DD_EXPECT_EQ_U64(t, named, d.page);
			DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_verify(f.db, &report, NULL));
			if (!DD_EXPECT(t, strstr(report.first_error, "out of range") != NULL))
			{
				dd_test_note(t, report.first_error);
			}
			/* The directory page was not overwritten: the symbol kept is still found, whole. */
			DD_EXPECT_OK(t, cdb_count(f.db, 91, &kept, NULL));
			DD_EXPECT_EQ_U64(t, 5000, kept);
			DD_EXPECT_EQ_U64(t, 5000, cdb_test_scan_count(t, f.db, 91, 0, UINT64_MAX));
		}
		cdb_fixture_close(t, &f);
	}
}

/* ---- Damage verify must find ------------------------------------------------------------------------------- */

enum
{
	DAMAGE_A = 91, /* seeded first: its root is page 18 */
	DAMAGE_B = 92,
	DAMAGE_DROPPED = 93, /* seeded and dropped, so the free list holds pages */
	DAMAGE_RECORDS = 10000
};

/* Opens a store holding DAMAGE_A and DAMAGE_B over many leaves, with a free list, closes it and gives its bytes. */
static bool damage_open(dd_test* t, cdb_fixture* f, dd_slice_u8* file)
{
	if (!cdb_fixture_open(t, f, 0))
	{
		return false;
	}
	if (!DD_EXPECT_OK(t, cdb_test_seed(t, f->db, DAMAGE_A, 0, DAMAGE_RECORDS)) ||
	    !DD_EXPECT_OK(t, cdb_test_seed(t, f->db, DAMAGE_B, 0, DAMAGE_RECORDS)) ||
	    !DD_EXPECT_OK(t, cdb_test_seed(t, f->db, DAMAGE_DROPPED, 0, DAMAGE_RECORDS)) ||
	    !DD_EXPECT_OK(t, cdb_symbol_drop(f->db, DAMAGE_DROPPED, NULL)))
	{
		cdb_fixture_close(t, f);
		return false;
	}
	cdb_test_close(t, f->db);
	f->db = NULL;
	*file = cdb_mem_fs_bytes(&f->fs, cdb_test_db);
	if (!DD_EXPECT(t, file_holds_page(*file, CDB_RESERVED_PAGES)) ||
	    !DD_EXPECT_EQ_U64(t, DAMAGE_A, file_u64(*file, CDB_RESERVED_PAGES, ROOT_SYMBOL)))
	{
		cdb_fixture_close(t, f);
		return false;
	}
	return true;
}

/* Reopens the damaged store, expects verify to refuse it with words in its first error, and closes it. */
static void damage_expect(dd_test* t, cdb_fixture* f, const char* words)
{
	cdb_verify_report report;
	if (cdb_fixture_reopen(t, f, 0, false))
	{
		DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_verify(f->db, &report, NULL));
		if (!DD_EXPECT(t, strstr(report.first_error, words) != NULL))
		{
			dd_test_note(t, report.first_error);
		}
	}
	cdb_fixture_close(t, f);
}

/* Where a symbol's directory slot lies; false when the directory has none. */
static bool file_dir_slot(dd_slice_u8 file, uint64_t symbol, uint32_t* page, uint32_t* slot)
{
	uint32_t p;
	for (p = CDB_SYMDIR_START; p < (uint32_t)(CDB_SYMDIR_START + CDB_SYMDIR_PAGES); ++p)
	{
		uint32_t s;
		for (s = 0; s < (CDB_PAGE_SIZE - 4) / DIR_SLOT_SIZE; ++s)
		{
			if (file_u64(file, p, (size_t)s * DIR_SLOT_SIZE) == symbol &&
			    file_u32(file, p, (size_t)s * DIR_SLOT_SIZE + 8) != UINT32_MAX)
			{
				*page = p;
				*slot = s;
				return true;
			}
		}
	}
	return false;
}

/* The page and offset of the index node a leaf names. */
static uint32_t file_node(dd_slice_u8 file, uint32_t leaf, size_t* offset)
{
	uint64_t ref = file_u64(file, leaf, LEAF_NODE);
	*offset = NODE_PAGE_HEADER + (size_t)((ref & 0xFFFFFF) - 1) * NODE_SIZE;
	return (uint32_t)(ref >> 24);
}

/* A free-list entry naming a symbol's root would hand the root out to be overwritten. */
static void verify_finds_free_page_in_use(dd_test* t)
{
	cdb_fixture f;
	dd_slice_u8 file;
	uint32_t meta;
	uint32_t head;
	uint32_t count;
	if (!damage_open(t, &f, &file))
	{
		return;
	}
	meta = file_active_meta(file);
	head = file_u32(file, meta, META_FREE_LIST);
	if (!DD_EXPECT(t, file_holds_page(file, head)) || !DD_EXPECT(t, (count = file_u32(file, head, FREE_COUNT)) > 0))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	file_put_u32(file, head, FREE_ENTRIES + (size_t)4 * (count - 1), CDB_RESERVED_PAGES);
	damage_expect(t, &f, "two owners");
}

/* Two leaves naming each other's index nodes: an unlink through either would cut the wrong one out. */
static void verify_finds_swapped_index_nodes(dd_test* t)
{
	cdb_fixture f;
	dd_slice_u8 file;
	uint32_t first;
	uint32_t second;
	uint64_t a;
	if (!damage_open(t, &f, &file))
	{
		return;
	}
	first = file_u32(file, CDB_RESERVED_PAGES, ROOT_FIRST_LEAF);
	second = file_u32(file, first, LEAF_NEXT);
	a = file_u64(file, first, LEAF_NODE);
	file_put_u64(file, first, LEAF_NODE, file_u64(file, second, LEAF_NODE));
	file_put_u64(file, second, LEAF_NODE, a);
	damage_expect(t, &f, "index node");
}

/* An index node of height 0, which no level links and an unlink would leave reachable. */
static void verify_finds_node_without_height(dd_test* t)
{
	cdb_fixture f;
	dd_slice_u8 file;
	uint8_t zero = 0;
	size_t offset;
	uint32_t page;
	if (!damage_open(t, &f, &file))
	{
		return;
	}
	page = file_node(file, file_u32(file, CDB_RESERVED_PAGES, ROOT_FIRST_LEAF), &offset);
	file_put(file, page, offset + NODE_LEVEL, &zero, sizeof zero);
	damage_expect(t, &f, "height 0");
}

/* Level 0 of the index skipping a leaf's node: a lookup for a key in that leaf lands on the leaf before it. */
static void verify_finds_node_left_out(dd_test* t)
{
	cdb_fixture f;
	dd_slice_u8 file;
	uint32_t first;
	uint32_t third;
	size_t offset;
	uint32_t page;
	if (!damage_open(t, &f, &file))
	{
		return;
	}
	first = file_u32(file, CDB_RESERVED_PAGES, ROOT_FIRST_LEAF);
	third = file_u32(file, file_u32(file, first, LEAF_NEXT), LEAF_NEXT);
	if (!DD_EXPECT(t, file_holds_page(file, third)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	page = file_node(file, first, &offset);
	file_put_u64(file, page, offset + NODE_FORWARD, file_u64(file, third, LEAF_NODE));
	damage_expect(t, &f, "index reaches");
}

/* Two values sharing bytes: a lookup of one key gives back another record's value. */
static void verify_finds_overlapping_values(dd_test* t)
{
	cdb_fixture f;
	dd_slice_u8 file;
	uint32_t first;
	if (!damage_open(t, &f, &file))
	{
		return;
	}
	first = file_u32(file, CDB_RESERVED_PAGES, ROOT_FIRST_LEAF);
	file_put_u32(file, first, 64 + SLOT_SIZE + SLOT_OFFSET, file_u32(file, first, 64 + SLOT_OFFSET));
	damage_expect(t, &f, "overlap");
}

/* A directory slot moved off its probe chain: a lookup misses the symbol, and a write would give it a second root. */
static void verify_finds_directory_slot_out_of_place(dd_test* t)
{
	cdb_fixture f;
	dd_slice_u8 file;
	uint8_t moved[DIR_SLOT_SIZE];
	uint8_t empty[DIR_SLOT_SIZE] = {0};
	uint32_t page = 0;
	uint32_t slot = 0;
	uint32_t to;
	if (!damage_open(t, &f, &file))
	{
		return;
	}
	if (!DD_EXPECT(t, file_dir_slot(file, DAMAGE_A, &page, &slot)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	to = slot > 0 ? slot - 1 : slot + 1;
	if (!DD_EXPECT(t, memcmp(file.p + (size_t)page * CDB_PAGE_SIZE + (size_t)to * DIR_SLOT_SIZE, empty, sizeof empty) ==
	                      0))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	memcpy(moved, file.p + (size_t)page * CDB_PAGE_SIZE + (size_t)slot * DIR_SLOT_SIZE, sizeof moved);
	file_put(file, page, (size_t)to * DIR_SLOT_SIZE, moved, sizeof moved);
	file_put(file, page, (size_t)slot * DIR_SLOT_SIZE, empty, sizeof empty);
	damage_expect(t, &f, "lookup stops");
}

/* A root whose node pages are another symbol's: a drop is refused before it frees them, and the other symbol keeps
   its index. */
static void drop_refuses_another_symbols_nodes(dd_test* t)
{
	cdb_fixture f;
	dd_slice_u8 file;
	cdb_verify_report report;
	uint32_t page = 0;
	uint32_t slot = 0;
	uint32_t root_b;
	size_t offset;
	uint64_t kept = 0;
	if (!damage_open(t, &f, &file))
	{
		return;
	}
	if (!DD_EXPECT(t, file_dir_slot(file, DAMAGE_B, &page, &slot)))
	{
		cdb_fixture_close(t, &f);
		return;
	}
	root_b = file_u32(file, page, (size_t)slot * DIR_SLOT_SIZE + 8);
	file_put_u32(file, CDB_RESERVED_PAGES, ROOT_NODE_PAGE,
	             file_node(file, file_u32(file, root_b, ROOT_FIRST_LEAF), &offset));
	if (cdb_fixture_reopen(t, &f, 0, false))
	{
		DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_verify(f.db, &report, NULL));
		DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_symbol_drop(f.db, DAMAGE_A, NULL));
		DD_EXPECT_OK(t, cdb_count(f.db, DAMAGE_B, &kept, NULL));
		DD_EXPECT_EQ_U64(t, DAMAGE_RECORDS, kept);
		DD_EXPECT_EQ_U64(t, DAMAGE_RECORDS, cdb_test_scan_count(t, f.db, DAMAGE_B, 0, UINT64_MAX));
		DD_EXPECT(t, cdb_test_value_is(f.db, DAMAGE_B, DAMAGE_RECORDS - 1, 0, "0123456789abcdef"));
	}
	cdb_fixture_close(t, &f);
}

/* If the two paths ever disagree, every file written on a machine with the instruction is unreadable on one without,
   and the other way round. */
static void crc32_paths_agree(dd_test* t)
{
	static uint8_t buf[600];
	static const char check[] = "123456789";
	size_t off;
	size_t len;
	size_t i;
	/* The standard CRC-32C check value: the polynomial cannot drift without making every file unreadable. */
	DD_EXPECT_EQ_U64(t, 0xE3069283u, cdb_crc32c_soft(dd_view_u8_make((const uint8_t*)check, 9)));
	if (!cdb_crc32c_hw_present())
	{
		dd_test_skip(t, "no CRC-32C instruction here: the store uses the table alone");
		return;
	}
	for (i = 0; i < sizeof buf; ++i)
	{
		buf[i] = (uint8_t)(i * 37u + (i >> 5));
	}
	/* The offsets reach the unaligned start, and the lengths the 8-byte and 1-byte tails. */
	for (off = 0; off < 8; ++off)
	{
		for (len = 0; off + len <= sizeof buf; ++len)
		{
			dd_view_u8 v = dd_view_u8_make(buf + off, len);
			if (!DD_EXPECT_EQ_U64(t, cdb_crc32c_soft(v), cdb_crc32c_hw(v)))
			{
				return;
			}
		}
	}
	DD_EXPECT_EQ_U64(t, 0xE3069283u, cdb_crc32c_hw(dd_view_u8_make((const uint8_t*)check, 9)));
}

/* Whether the handle's own invariants hold; when not, the test fails with the first problem. */
static bool handle_sound(dd_test* t, const cdb_db* db, const char* when)
{
	dd_error first;
	uint32_t problems = cdb_debug_check(db, &first);
	if (!DD_EXPECT_EQ_U64(t, 0, problems))
	{
		dd_test_note(t, when);
		dd_test_note(t, first.text);
		return false;
	}
	return true;
}

static void handle_invariants_hold(dd_test* t)
{
	cdb_fixture f;
	cdb_iter* it;
	cdb_record r;
	uint32_t i;
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	(void)handle_sound(t, f.db, "after the open");
	DD_EXPECT_OK(t, cdb_test_seed(t, f.db, 35, 0, 5000));
	(void)handle_sound(t, f.db, "after a write");
	/* An open iterator pins pages; closing it gives every one back. */
	it = cdb_test_scan(t, f.db, 35, 0, UINT64_MAX, 0);
	if (it != NULL)
	{
		for (i = 0; i < 100 && cdb_iter_next(it, &r); ++i)
		{
		}
		cdb_test_iter_free(t, it);
	}
	(void)handle_sound(t, f.db, "after a scan");
	DD_EXPECT_OK(t, cdb_truncate_before(f.db, 35, 1000, NULL));
	(void)handle_sound(t, f.db, "after a truncation");
	DD_EXPECT_OK(t, cdb_delete_range(f.db, 35, 2000, 2500, NULL));
	(void)handle_sound(t, f.db, "after a range delete");
	DD_EXPECT_OK(t, cdb_symbol_drop(f.db, 35, NULL));
	(void)handle_sound(t, f.db, "after a drop");
	/* A failed transaction unwinds as cleanly as one that commits. */
	cdb_mem_fs_fault(&f.fs, CDB_MEM_WRITE, 2);
	DD_EXPECT(t, cdb_test_seed(t, f.db, 36, 0, 4000) != DD_OK);
	cdb_mem_fs_fault(&f.fs, CDB_MEM_NONE, 0);
	(void)handle_sound(t, f.db, "after an aborted write");
	DD_EXPECT_EQ_U64(t, 1, cdb_debug_check(NULL, NULL));
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&f.fs, cdb_test_db));
	cdb_fixture_close(t, &f);
}

/* Opening the wrong path never formats someone else's file; a database cut short never comes back empty. */
static void open_preserves_foreign_files(dd_test* t)
{
	static const char text[] = "not a database\n";
	static uint8_t zeros[3 * CDB_PAGE_SIZE];
	static uint8_t headed[CDB_PAGE_SIZE + sizeof text - 1];
	cdb_mem_fs fs;
	cdb_db* db;
	cdb_mem_fs_init(&fs, t->alloc);
	/* A text file. */
	DD_EXPECT(t, cdb_mem_fs_put(&fs, cdb_test_db, dd_view_u8_make((const uint8_t*)text, sizeof text - 1)));
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	DD_EXPECT_EQ_U64(t, sizeof text - 1, cdb_mem_fs_size(&fs, cdb_test_db));
	/* A database cut short of its reserved pages. */
	DD_EXPECT(t, cdb_mem_fs_put(&fs, cdb_test_db, dd_view_u8_make(NULL, 0)));
	db = cdb_test_open(t, &fs, cdb_test_db, cdb_test_cache_pages, false);
	if (db != NULL)
	{
		DD_EXPECT_OK(t, cdb_test_seed(t, db, 70, 0, 2000));
		cdb_test_close(t, db);
	}
	cdb_mem_fs_cut(&fs, cdb_test_db, 4 * (size_t)CDB_PAGE_SIZE);
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	DD_EXPECT_EQ_U64(t, 4 * (uint64_t)CDB_PAGE_SIZE, cdb_mem_fs_size(&fs, cdb_test_db));
	/* An empty file is formatted as a missing one is, except read-only. */
	DD_EXPECT(t, cdb_mem_fs_put(&fs, cdb_test_db, dd_view_u8_make(NULL, 0)));
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, true));
	DD_EXPECT_OK(t, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	/* A file of zeros alone cannot be identified as an interrupted format. */
	DD_EXPECT(t, cdb_mem_fs_put(&fs, cdb_test_db, dd_view_u8_make(zeros, sizeof zeros)));
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	DD_EXPECT_EQ_U64(t, sizeof zeros, cdb_mem_fs_size(&fs, cdb_test_db));
	/* A format that reached some checksummed directory pages before the metas can be retried. */
	DD_EXPECT(t, cdb_mem_fs_put(&fs, cdb_test_db, dd_view_u8_make(NULL, 0)));
	DD_EXPECT_OK(t, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	cdb_mem_fs_cut(&fs, cdb_test_db, 5 * (size_t)CDB_PAGE_SIZE);
	{
		dd_slice_u8 bytes = cdb_mem_fs_bytes(&fs, cdb_test_db);
		if (DD_EXPECT(t, bytes.len == 5 * (size_t)CDB_PAGE_SIZE))
		{
			memset(bytes.p, 0, 2 * (size_t)CDB_PAGE_SIZE);
		}
	}
	DD_EXPECT_OK(t, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	/* A short file that is not a database keeps its bytes, even when its first page happens to be zero. */
	memset(headed, 0, CDB_PAGE_SIZE);
	memcpy(headed + CDB_PAGE_SIZE, text, sizeof text - 1);
	DD_EXPECT(t, cdb_mem_fs_put(&fs, cdb_test_db, dd_view_u8_make(headed, sizeof headed)));
	DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	DD_EXPECT_EQ_U64(t, sizeof headed, cdb_mem_fs_size(&fs, cdb_test_db));
	cdb_mem_fs_free(&fs);
}

static void open_checks_extent_and_retries_format(dd_test* t)
{
	cdb_mem_fs fs;
	cdb_db* db;
	cdb_stats stats;
	size_t length;
	cdb_mem_fs_init(&fs, t->alloc);
	cdb_mem_fs_fault(&fs, CDB_MEM_SIZE, 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	DD_EXPECT_EQ_U64(t, 0, fs.writes);
	DD_EXPECT_EQ_U64(t, 0, cdb_mem_fs_locks_held(&fs, cdb_test_db));
	cdb_mem_fs_fault(&fs, CDB_MEM_WRITE, CDB_SYMDIR_PAGES + 1);
	DD_EXPECT_STATUS(t, DD_IO, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
	DD_EXPECT_EQ_U64(t, (uint64_t)CDB_RESERVED_PAGES * CDB_PAGE_SIZE, cdb_mem_fs_size(&fs, cdb_test_db));
	cdb_mem_fs_fault(&fs, CDB_MEM_NONE, 0);
	db = cdb_test_open(t, &fs, cdb_test_db, cdb_test_cache_pages, false);
	if (db != NULL)
	{
		DD_EXPECT_OK(t, cdb_test_seed(t, db, 1, 0, 1));
		cdb_stats_get(db, &stats);
		cdb_test_close(t, db);
		/* The undo journal's space past the extent is no part of the store: only a cut into the extent damages it. */
		length = (size_t)stats.total_pages * CDB_PAGE_SIZE;
		cdb_mem_fs_cut(&fs, cdb_test_db, length);
		DD_EXPECT_OK(t, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, true));
		length -= 1;
		cdb_mem_fs_cut(&fs, cdb_test_db, length);
		DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, true));
		DD_EXPECT_STATUS(t, DD_MALFORMED, cdb_test_open_status(t, &fs, cdb_test_db, cdb_test_cache_pages, false));
		DD_EXPECT_EQ_U64(t, length, cdb_mem_fs_size(&fs, cdb_test_db));
	}
	cdb_mem_fs_free(&fs);
}

static void error_reporting(dd_test* t)
{
	cdb_fixture f;
	cdb_diagnostic d;
	cdb_config config;
	cdb_db* db = NULL;
	dd_error e;
	uint8_t value[8];
	cdb_found found;
	DD_EXPECT(t, dd_status_name(DD_OK).len != 0);
	DD_EXPECT(t, !dd_string_eq(dd_status_name(DD_NOT_FOUND), dd_status_name(DD_MALFORMED)));
	DD_EXPECT_EQ_U64(t, 7, cdb_format_version());
	DD_EXPECT_EQ_U64(t, CDB_FORMAT_VERSION, cdb_format_version());
	DD_EXPECT_EQ_U64(t, CDB_VERSION, cdb_version());
	DD_EXPECT(t, cdb_version() >= 800);
	DD_EXPECT_EQ_U64(t, CDB_MAGIC & 0xFFu, CDB_FORMAT_VERSION);
	if (!cdb_fixture_open(t, &f, 0))
	{
		return;
	}
	/* Nothing has failed yet. */
	cdb_db_last_error(f.db, &d);
	DD_EXPECT_OK(t, d.error.status);
	DD_EXPECT_EQ_U64(t, CDB_INVALID_PAGE, d.page);
	cdb_db_last_error(NULL, &d);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, d.error.status);
	DD_EXPECT(t, d.error.text[0] != '\0');
	/* A miss fills the caller's error with its status and words. */
	memset(&e, 0, sizeof e);
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, cdb_get(f.db, 1, 1, 0, dd_slice_u8_make(value, sizeof value), &found, &e));
	DD_EXPECT_STATUS(t, DD_NOT_FOUND, e.status);
	DD_EXPECT(t, e.text[0] != '\0');
	/* A config without a host or a path is refused before anything is opened. */
	memset(&config, 0, sizeof config);
	config.path = dd_string_cstr(cdb_test_db);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_db_create(&config, t->alloc, &db, &e));
	DD_EXPECT(t, db == NULL);
	config.host = cdb_mem_host(&f.fs);
	config.path = dd_string_make(NULL, 0);
	DD_EXPECT_STATUS(t, DD_INVALID_ARGUMENT, cdb_db_create(&config, t->alloc, &db, &e));
	DD_EXPECT(t, db == NULL);
	cdb_fixture_close(t, &f);
}

static const dd_test_case cases[] = {
	{"verify_clean", verify_clean},
	{"verify_needs_a_free_cache_slot", verify_needs_a_free_cache_slot},
	{"page_checksum_detects_corruption", page_checksum_detects_corruption},
	{"leaf_cycle_ends_scans", leaf_cycle_ends_scans},
	{"leaf_cycle_ends_lookups", leaf_cycle_ends_lookups},
	{"free_list_out_of_range_is_refused", free_list_out_of_range_is_refused},
	{"verify_finds_free_page_in_use", verify_finds_free_page_in_use},
	{"verify_finds_swapped_index_nodes", verify_finds_swapped_index_nodes},
	{"verify_finds_node_without_height", verify_finds_node_without_height},
	{"verify_finds_node_left_out", verify_finds_node_left_out},
	{"verify_finds_overlapping_values", verify_finds_overlapping_values},
	{"verify_finds_directory_slot_out_of_place", verify_finds_directory_slot_out_of_place},
	{"drop_refuses_another_symbols_nodes", drop_refuses_another_symbols_nodes},
	{"crc32_paths_agree", crc32_paths_agree},
	{"handle_invariants_hold", handle_invariants_hold},
	{"open_preserves_foreign_files", open_preserves_foreign_files},
	{"open_checks_extent_and_retries_format", open_checks_extent_and_retries_format},
	{"error_reporting", error_reporting},
};

const dd_test_suite cdb_integrity_suite = {"integrity", cases, sizeof cases / sizeof cases[0]};
