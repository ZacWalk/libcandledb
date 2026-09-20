/* candledb.c - libcandledb's engine: the page cache, transactions, the symbol directory, the skip lists and their
   leaves, batches, scans, and the checks.
   SPDX-License-Identifier: MIT

   docs/design.md describes it. Pages are held through page_pin, symdir_pin or page_pin_zero, marked with page_dirty
   and released with page_unpin. Every read, write, flush and lock goes through the host; page_write_checked stamps
   the checksum on each non-meta page before writing it. The on-disk records are read and written as the structs
   below where they lie aligned in a page, and field by field, through get_u64 and its kin, where they do not:
   skip-list nodes and leaf slots. */

#include "candledb.h"

#include "cdb_base.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* ---- The file's layout -------------------------------------------------------------------------------------- */

/* Every page keeps its last 4 bytes for a CRC-32C of the bytes before them, so every size and offset in a page stops
   at PAGE_BODY: a layout that ran to the end of the page would eat the checksum. */
enum
{
	PAGE_CRC_OFF = CDB_PAGE_SIZE - 4,
	PAGE_BODY = CDB_PAGE_SIZE - 4
};

typedef struct meta_page
{
	uint64_t magic;
	uint64_t txn_id;
	uint64_t total_pages; /* the bump allocator's watermark */
	uint32_t freelist_head;
	uint32_t symbol_count;
	uint64_t reader_epoch; /* legacy field maintained for v7; the engine uses txn_id */
	uint32_t user_meta_len;
	uint8_t user_meta[CDB_META_CAPACITY]; /* [u16 klen][u16 vlen][key][value]... */
	uint8_t reserved[CDB_PAGE_SIZE - 44 - CDB_META_CAPACITY - 4];
	uint32_t crc32; /* of bytes [0, PAGE_CRC_OFF) */
} meta_page;

_Static_assert(sizeof(meta_page) == CDB_PAGE_SIZE, "a meta page is a page");
_Static_assert(offsetof(meta_page, user_meta) == 44, "the meta page's layout is the format's");
_Static_assert(offsetof(meta_page, crc32) == PAGE_CRC_OFF, "the meta page's checksum is the page's");

/* A symbol directory slot: an open-addressed hash over the reserved pages. */
typedef struct symdir_slot
{
	uint64_t symbol;
	uint32_t root_page;
	uint32_t pad;
} symdir_slot;

_Static_assert(sizeof(symdir_slot) == 16, "a directory slot is 16 bytes");

enum
{
	SYMDIR_SLOTS_PER_PAGE = PAGE_BODY / 16,
	SYMDIR_TOTAL_SLOTS = CDB_SYMDIR_PAGES * SYMDIR_SLOTS_PER_PAGE
};

/* The undo journal: the pages a commit is about to change in place, as the last commit left them. It lies past the
   extent, outside the format: the images, then the directory pages that list them, the last of them the file's last
   page, where the next open looks. It undoes one commit, the one on top of the meta it names. */
static const uint64_t UNDO_MAGIC = UINT64_C(0x5350494B45554E01); /* "SPIKEUN", 1 */

typedef struct undo_entry
{
	uint32_t page_id;
	uint32_t check; /* undo_check of the image: a page's own checksum may be stale in one the free list holds */
} undo_entry;

enum
{
	UNDO_HEAD = 32,
	UNDO_ENTRIES = (PAGE_BODY - UNDO_HEAD) / 8
};

typedef struct undo_page
{
	uint64_t magic;
	uint64_t txn_id; /* the meta to return to, and its checksum */
	uint32_t meta_crc;
	uint32_t count; /* the images, over every directory page */
	uint32_t index; /* this directory page's place, from 0 */
	uint32_t pad;
	undo_entry entries[UNDO_ENTRIES]; /* ascending by page */
	uint32_t pad2;
	uint32_t crc32;
} undo_page;

_Static_assert(sizeof(undo_page) == CDB_PAGE_SIZE, "an undo directory page is a page");
_Static_assert(offsetof(undo_page, entries) == UNDO_HEAD, "an undo directory's entries follow its head");
_Static_assert(offsetof(undo_page, crc32) == PAGE_CRC_OFF, "an undo directory's checksum is the page's");

/* A dropped symbol leaves a tombstone: clearing its slot would cut the probe chain of any symbol that collided with
   it. */
static const uint32_t SYMDIR_TOMBSTONE = UINT32_C(0xFFFFFFFF);

/* A free-list page: this header, then count page ids. */
typedef struct freelist_header
{
	uint32_t next_page; /* CDB_INVALID_PAGE when last */
	uint32_t count;
	uint8_t pad[8];
} freelist_header;

enum
{
	FREELIST_CAPACITY = (PAGE_BODY - 16) / 4
};

_Static_assert(sizeof(freelist_header) == 16, "a free-list header is 16 bytes");

/* A node page: this header, then skip-list nodes of NODE_SIZE bytes in slots 1 to NODE_PAGE_CAPACITY. A node is
   packed - its u64s lie unaligned - so it is read and written field by field. */
typedef struct node_page_header
{
	uint32_t used_count;     /* slots [1, used_count] are taken */
	uint32_t next_node_page; /* the symbol's node pages, chained, so a drop can free them */
	uint8_t pad[8];
} node_page_header;

_Static_assert(sizeof(node_page_header) == 16, "a node page header is 16 bytes");

enum
{
	NODE_FIRST_TIME = 0, /* u64: the first time of the leaf it points at */
	NODE_FIRST_SEQ = 8,  /* u32: that leaf's first seq */
	NODE_LEAF_PAGE = 12, /* u32: the leaf; CDB_INVALID_PAGE once unlinked */
	NODE_LEVEL = 16,     /* u8: its tower's height, 1 to CDB_MAX_LEVEL */
	NODE_FORWARD = 20,   /* u64[CDB_MAX_LEVEL]: node refs, 0 for none */
	NODE_SIZE = 148,
	NODE_PAGE_HDR = 16,
	NODE_PAGE_CAPACITY = (PAGE_BODY - NODE_PAGE_HDR) / NODE_SIZE
};

_Static_assert(NODE_FORWARD + 8 * CDB_MAX_LEVEL == NODE_SIZE, "a node is its fields");
_Static_assert(NODE_PAGE_HDR + NODE_PAGE_CAPACITY * NODE_SIZE <= PAGE_BODY, "a node page stops at the checksum");

/* A symbol's root page. */
typedef struct root_page
{
	uint64_t symbol;
	uint64_t min_time; /* UINT64_MAX when empty */
	uint64_t max_time; /* 0 when empty */
	uint64_t record_count;
	uint64_t leaf_count;
	uint32_t first_leaf; /* CDB_INVALID_PAGE when empty */
	uint32_t last_leaf;
	uint8_t current_max_level; /* the tallest level in use */
	uint8_t pad[3];
	uint32_t rng_state;
	uint32_t current_node_page; /* the node page being filled, or CDB_INVALID_PAGE */
	uint32_t record_size;       /* 0: variable-width; else the fixed columnar layout */
	uint64_t head_forward[CDB_MAX_LEVEL];
} root_page;

_Static_assert(sizeof(root_page) == 192, "a root page's header is 192 bytes");
_Static_assert(offsetof(root_page, head_forward) == 64, "the root page's layout is the format's");

/* A leaf's header. A variable-width leaf (record_size 0) follows it with a slot directory growing up and a value heap
   growing down from PAGE_BODY; a fixed-width one with three columns of fixed capacity - times, seqs, payloads - and no
   slots, so a range read is one copy out of the payload column. */
typedef struct leaf_header
{
	uint64_t symbol;
	uint64_t min_time;
	uint64_t max_time;
	uint32_t record_count;
	uint32_t value_heap_bottom; /* variable-width only */
	uint32_t prev_leaf;
	uint32_t next_leaf;
	uint64_t skiplist_node_ref; /* this leaf's index node */
	uint32_t record_size;
	uint8_t pad[12];
} leaf_header;

_Static_assert(sizeof(leaf_header) == 64, "a leaf header is 64 bytes, keeping the columns after it aligned");

/* A variable-width leaf's slot: packed, 20 bytes, read and written field by field. */
enum
{
	LEAF_HDR = 64,
	SLOT_TIME = 0,    /* u64 */
	SLOT_SEQ = 8,     /* u32 */
	SLOT_OFFSET = 12, /* u32: the value's offset in the page */
	SLOT_LEN = 16,    /* u16: its length */
	SLOT_SIZE = 20,
	/* The least a fixed-width leaf must hold, which bounds the record size a symbol declares. */
	FIXED_MIN_ROWS = 4,
	/* Node refs: the page in the high 40 bits, the 1-based slot in the low 24. */
	NODE_REF_SLOT_BITS = 24
};

_Static_assert(LEAF_HDR + ((PAGE_BODY - LEAF_HDR) / (12 + 1)) * (12 + 1) <= PAGE_BODY,
               "a fixed leaf of 1-byte records");
_Static_assert(LEAF_HDR + ((PAGE_BODY - LEAF_HDR) / (12 + CDB_MAX_RECORD_SIZE)) * (12 + CDB_MAX_RECORD_SIZE) <=
                   PAGE_BODY,
               "a fixed leaf of the largest records");
_Static_assert((PAGE_BODY - LEAF_HDR) / (12 + CDB_MAX_RECORD_SIZE) >= FIXED_MIN_ROWS,
               "the largest record size leaves room for the least rows");

static const uint64_t NODE_REF_NIL = 0;

/* The iterator's chunk. */
enum
{
	ITER_CHUNK_RECS = 1024,
	ITER_CHUNK_BYTES = 256 * 1024,
	ITER_REC_HDR = 24, /* u64 symbol, u64 time, u32 seq, u32 len */
	/* A chunk is filled while it holds less than ITER_CHUNK_BYTES, so it never holds more than that and one record. */
	ITER_CHUNK_CAP = ITER_CHUNK_BYTES + ITER_REC_HDR + 65536
};

/* ---- Bytes as values ---------------------------------------------------------------------------------------- */

static uint64_t get_u64(const uint8_t* p)
{
	uint64_t v;
	memcpy(&v, p, 8);
	return v;
}

static uint32_t get_u32(const uint8_t* p)
{
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}

static uint16_t get_u16(const uint8_t* p)
{
	uint16_t v;
	memcpy(&v, p, 2);
	return v;
}

static void put_u64(uint8_t* p, uint64_t v)
{
	memcpy(p, &v, 8);
}

static void put_u32(uint8_t* p, uint32_t v)
{
	memcpy(p, &v, 4);
}

static void put_u16(uint8_t* p, uint16_t v)
{
	memcpy(p, &v, 2);
}

static uint64_t mix64(uint64_t x)
{
	x ^= x >> 33;
	x *= UINT64_C(0xff51afd7ed558ccd);
	x ^= x >> 33;
	x *= UINT64_C(0xc4ceb9fe1a85ec53);
	x ^= x >> 33;
	return x;
}

static uint32_t min_u32(uint32_t a, uint32_t b)
{
	return a < b ? a : b;
}

/* The total order on the (time, seq) part of the key: -1, 0 or 1. */
static int32_t key_cmp(uint64_t t1, uint32_t s1, uint64_t t2, uint32_t s2)
{
	if (t1 != t2)
	{
		return t1 < t2 ? -1 : 1;
	}
	if (s1 != s2)
	{
		return s1 < s2 ? -1 : 1;
	}
	return 0;
}

static uint64_t node_ref(uint32_t page, uint32_t slot)
{
	return ((uint64_t)page << NODE_REF_SLOT_BITS) | (uint64_t)slot;
}

static uint32_t node_ref_page(uint64_t ref)
{
	return (uint32_t)(ref >> NODE_REF_SLOT_BITS);
}

static uint32_t node_ref_slot(uint64_t ref)
{
	return (uint32_t)(ref & UINT64_C(0xFFFFFF));
}

static uint64_t node_first_time(const uint8_t* node)
{
	return get_u64(node + NODE_FIRST_TIME);
}

static uint32_t node_first_seq(const uint8_t* node)
{
	return get_u32(node + NODE_FIRST_SEQ);
}

static uint32_t node_leaf(const uint8_t* node)
{
	return get_u32(node + NODE_LEAF_PAGE);
}

/* The node's tower height, held to what a node has room for. */
static uint32_t node_level(const uint8_t* node)
{
	uint32_t level = node[NODE_LEVEL];
	return level < CDB_MAX_LEVEL ? level : CDB_MAX_LEVEL;
}

/* Whether the node's stored height is one a node can have: 1 to CDB_MAX_LEVEL. */
static bool node_level_valid(const uint8_t* node)
{
	return node[NODE_LEVEL] >= 1 && node[NODE_LEVEL] <= CDB_MAX_LEVEL;
}

static uint64_t node_forward(const uint8_t* node, uint32_t level)
{
	CDB_CHECK(level < CDB_MAX_LEVEL);
	return get_u64(node + NODE_FORWARD + (size_t)8 * level);
}

static void node_set_forward(uint8_t* node, uint32_t level, uint64_t ref)
{
	CDB_CHECK(level < CDB_MAX_LEVEL);
	put_u64(node + NODE_FORWARD + (size_t)8 * level, ref);
}

static void node_set_key(uint8_t* node, uint64_t first_time, uint32_t first_seq)
{
	put_u64(node + NODE_FIRST_TIME, first_time);
	put_u32(node + NODE_FIRST_SEQ, first_seq);
}

/* A root's tallest level, held to [1, CDB_MAX_LEVEL]. */
static uint32_t root_levels(const root_page* root)
{
	uint32_t level = root->current_max_level;
	if (level < 1)
	{
		return 1;
	}
	return level < CDB_MAX_LEVEL ? level : CDB_MAX_LEVEL;
}

/* ---- The handle --------------------------------------------------------------------------------------------- */

typedef struct cache_slot
{
	uint8_t* bytes;
	uint32_t page_id; /* CDB_INVALID_PAGE: empty */
	uint32_t pin_count;
	bool dirty;
	bool valid;
	/* Beyond the committed watermark. A recycled page may still belong to the committed tree or free list. */
	bool fresh;
} cache_slot;

struct cdb_db
{
	size_t size; /* the block's, as cdb_db_size gave it */
	cdb_host host;
	cdb_file file;
	bool file_open;
	bool readonly;
	bool crc_hw; /* the processor has the CRC-32C instruction: cdb_crc32c_hw_present, asked once as the store opens */
	bool in_txn;
	size_t shared_locks;
	uint32_t cache_capacity;
	cache_slot* slots;
	uint8_t* storage; /* cache_capacity pages */
	uint32_t* ht;     /* page id to slot, open addressing, ht_mask + 1 entries */
	uint32_t ht_mask;
	uint64_t* flush_keys; /* cache_capacity of (page << 32) | slot, sorted for a flush */
	uint8_t* scratch;     /* a page: compaction, formatting, the blank check, backup, the journal's images */
	undo_page* undo;      /* the undo directory page undo_index, or one being written */
	uint32_t undo_index;  /* CDB_INVALID_PAGE: none */
	uint32_t undo_count;  /* the pages an interrupted commit left to undo; 0 when there is none */
	uint32_t undo_end;    /* the page after the pending journal's last */
	uint32_t undo_crc;    /* its last directory page's checksum */
	uint64_t unsettled;   /* the commit whose meta may not be durable, or 0 */
	uint32_t clock_hand;
	uint32_t active_meta; /* 0 or 1 */
	uint64_t cache_hits;
	uint64_t cache_misses;
	uint64_t cache_spills;
	cdb_diagnostic last;
	/* Bumped by every recorded failure, so a helper that answers only "nothing" - a scan's positioning - can be told
	   from one that stopped at a page it could not read. */
	uint64_t err_gen;
	meta_page meta[2];
	meta_page meta_read[2]; /* what a refresh reads the file's meta pages into */
};

/* ---- Errors ------------------------------------------------------------------------------------------------- */

/* Records a failure for cdb_db_last_error and the caller's dd_error: its status, the page and the host's system code
   where there are ones, and what failed. Returns status. */
static dd_status note(cdb_db* db, dd_status status, uint32_t page, uint32_t os_error, const char* what)
{
	char text[256];
	if (page != CDB_INVALID_PAGE && os_error != 0)
	{
		(void)snprintf(text, sizeof text, "page %" PRIu32 ": %s (system error %" PRIu32 ")", page, what, os_error);
	}
	else if (page != CDB_INVALID_PAGE)
	{
		(void)snprintf(text, sizeof text, "page %" PRIu32 ": %s", page, what);
	}
	else if (os_error != 0)
	{
		(void)snprintf(text, sizeof text, "%s (system error %" PRIu32 ")", what, os_error);
	}
	else
	{
		(void)snprintf(text, sizeof text, "%s", what);
	}
	(void)dd_fail(&db->last.error, status, dd_string_cstr(text));
	db->last.page = page;
	db->last.os_error = os_error;
	db->err_gen += 1;
	return status;
}

/* Ends a public call: a failure fills the caller's error with what the call recorded or, when it recorded nothing - a
   key that is not there, a buffer too small - with its status's name. Returns status. */
static dd_status finish(cdb_db* db, uint64_t gen, dd_status status, dd_error* error)
{
	if (status == DD_OK || error == NULL)
	{
		return status;
	}
	if (db->err_gen != gen)
	{
		*error = db->last.error;
		error->status = status;
	}
	else
	{
		(void)dd_fail(error, status, dd_status_name(status));
	}
	return status;
}

/* What a failed pin recorded: a read's failure, a checksum's, or a full cache's. */
static dd_status pin_failure(const cdb_db* db)
{
	return db->last.error.status != DD_OK ? db->last.error.status : DD_IO;
}

static uint32_t host_os_error(const cdb_db* db)
{
	return db->host.os_error != NULL ? db->host.os_error(db->host.ctx, &db->file) : 0;
}

/* ---- I/O through the host ----------------------------------------------------------------------------------- */

/* The page as the file has it. Only the interrupted-format check may zero-pad a short read. */
static dd_status io_read_raw(cdb_db* db, uint32_t page_id, uint8_t* buf, bool allow_short)
{
	uint64_t offset = (uint64_t)page_id * CDB_PAGE_SIZE;
	size_t got = 0;
	dd_status s = db->file.reader.read_at(db->file.reader.ctx, offset, dd_slice_u8_make(buf, CDB_PAGE_SIZE), &got);
	if (s != DD_OK)
	{
		return note(db, s, page_id, host_os_error(db), "page read failed");
	}
	CDB_CHECK(got <= CDB_PAGE_SIZE);
	if (got < CDB_PAGE_SIZE)
	{
		if (!allow_short)
		{
			return note(db, DD_MALFORMED, page_id, 0, "the file ends inside or before this page");
		}
		memset(buf + got, 0, CDB_PAGE_SIZE - got);
	}
	return DD_OK;
}

static dd_status undo_lookup(cdb_db* db, uint32_t page_id, const undo_entry** entry, uint32_t* image);
static uint32_t undo_check(const cdb_db* db, const uint8_t* image);

/* The page as the last commit left it: from the undo journal while an interrupted commit waits to be undone. */
static dd_status io_read(cdb_db* db, uint32_t page_id, uint8_t* buf, bool allow_short)
{
	if (db->undo_count != 0 && page_id >= (uint32_t)CDB_SYMDIR_START)
	{
		const undo_entry* entry = NULL;
		uint32_t image = 0;
		dd_status s = undo_lookup(db, page_id, &entry, &image);
		if (s != DD_OK)
		{
			return s;
		}
		if (entry != NULL)
		{
			s = io_read_raw(db, image, buf, false);
			if (s == DD_OK && undo_check(db, buf) != entry->check)
			{
				s = note(db, DD_MALFORMED, page_id, 0, "the undo journal's copy of this page is damaged");
			}
			return s;
		}
	}
	return io_read_raw(db, page_id, buf, allow_short);
}

static dd_status io_write(cdb_db* db, uint32_t page_id, const uint8_t* buf)
{
	uint64_t offset = (uint64_t)page_id * CDB_PAGE_SIZE;
	dd_status s;
	CDB_CHECK(db->file.writer.write_at != NULL);
	s = db->file.writer.write_at(db->file.writer.ctx, offset, dd_view_u8_make(buf, CDB_PAGE_SIZE));
	if (s != DD_OK)
	{
		return note(db, s, page_id, host_os_error(db), "page write failed");
	}
	return DD_OK;
}

static dd_status io_fsync(cdb_db* db)
{
	dd_status s;
	if (db->file.writer.flush == NULL)
	{
		return DD_OK;
	}
	s = db->file.writer.flush(db->file.writer.ctx);
	if (s != DD_OK)
	{
		return note(db, s, CDB_INVALID_PAGE, host_os_error(db), "flush failed");
	}
	return DD_OK;
}

/* The store's lock, through the host: shared for readers, exclusive for the writer. */
static dd_status file_lock(cdb_db* db, bool exclusive)
{
	dd_status s;
	if (db->shared_locks != 0)
	{
		if (exclusive)
		{
			return note(db, DD_ACCESS_DENIED, CDB_INVALID_PAGE, 0, "close this handle's blocking scans before writing");
		}
		if (db->shared_locks == SIZE_MAX)
		{
			return note(db, DD_LIMIT, CDB_INVALID_PAGE, 0, "too many shared locks on this handle");
		}
		db->shared_locks += 1;
		return DD_OK;
	}
	s = db->host.lock(db->host.ctx, &db->file, exclusive);
	if (s != DD_OK)
	{
		return note(db, s, CDB_INVALID_PAGE, host_os_error(db),
		            exclusive ? "exclusive file lock failed" : "shared file lock failed");
	}
	if (!exclusive)
	{
		db->shared_locks = 1;
	}
	return DD_OK;
}

static void file_unlock(cdb_db* db)
{
	if (db->shared_locks != 0)
	{
		db->shared_locks -= 1;
		if (db->shared_locks != 0)
		{
			return;
		}
	}
	db->host.unlock(db->host.ctx, &db->file);
}

/* ---- Checksums and the meta pages --------------------------------------------------------------------------- */

/* A checksum: with the processor's instruction where the store found one as it opened, or the table. */
static uint32_t bytes_crc(const cdb_db* db, dd_view_u8 bytes)
{
	return db->crc_hw ? cdb_crc32c_hw(bytes) : cdb_crc32c_soft(bytes);
}

static uint32_t page_crc(const cdb_db* db, const uint8_t* bytes)
{
	return bytes_crc(db, dd_view_u8_make(bytes, PAGE_CRC_OFF));
}

static bool meta_valid(const cdb_db* db, const meta_page* m)
{
	return m->magic == CDB_MAGIC && m->crc32 == page_crc(db, (const uint8_t*)m);
}

static void ht_remove(cdb_db* db, uint32_t page_id);

/* Which of two meta pages is the newer valid one: 0 or 1; false when neither is valid. */
static bool meta_pick(const cdb_db* db, const meta_page* a, const meta_page* b, uint32_t* out)
{
	bool va = meta_valid(db, a);
	bool vb = meta_valid(db, b);
	if (!va && !vb)
	{
		return false;
	}
	if (va && vb)
	{
		*out = a->txn_id >= b->txn_id ? 0u : 1u;
	}
	else
	{
		*out = va ? 0u : 1u;
	}
	return true;
}

/* Checks the chosen meta's page count against the file's length: at least the reserved pages, no more than a page id
   can name, and none past the file's end. */
static dd_status meta_check_extent(cdb_db* db, uint32_t active, uint64_t size)
{
	uint64_t pages = db->meta_read[active].total_pages;
	if (size == UINT64_MAX)
	{
		return note(db, DD_IO, CDB_INVALID_PAGE, host_os_error(db), "the file size could not be read");
	}
	if (pages < CDB_RESERVED_PAGES || pages > CDB_INVALID_PAGE || pages > size / CDB_PAGE_SIZE)
	{
		return note(db, DD_MALFORMED, active, 0, "the committed page count does not fit the file");
	}
	return DD_OK;
}

/* Reads both meta pages and takes the newer valid one. When another handle has committed since, the clean, unpinned
   cache slots are dropped: another process may have rewritten what they hold. Dirty and pinned slots stay: only the
   writer, holding the exclusive lock, has them. */
static dd_status meta_reload(cdb_db* db)
{
	uint32_t active = 0;
	uint32_t i;
	dd_status s = io_read(db, CDB_META_A_PAGE, (uint8_t*)&db->meta_read[0], false);
	if (s != DD_OK)
	{
		return s;
	}
	s = io_read(db, CDB_META_B_PAGE, (uint8_t*)&db->meta_read[1], false);
	if (s != DD_OK)
	{
		return s;
	}
	if (!meta_pick(db, &db->meta_read[0], &db->meta_read[1], &active))
	{
		return note(db, DD_MALFORMED, CDB_INVALID_PAGE, 0, "no valid meta page");
	}
	if (active == db->active_meta && db->meta_read[active].txn_id == db->meta[db->active_meta].txn_id)
	{
		return DD_OK;
	}
	/* Another handle committed: its meta is held to the file as the open's was, before a page is pinned by it. */
	s = meta_check_extent(db, active, db->file.reader.size(db->file.reader.ctx));
	if (s != DD_OK)
	{
		return s;
	}
	db->meta[0] = db->meta_read[0];
	db->meta[1] = db->meta_read[1];
	db->active_meta = active;
	for (i = 0; i < db->cache_capacity; ++i)
	{
		cache_slot* slot = &db->slots[i];
		if (!slot->valid || slot->pin_count > 0 || slot->dirty)
		{
			continue;
		}
		ht_remove(db, slot->page_id);
		slot->valid = false;
		slot->page_id = CDB_INVALID_PAGE;
	}
	return DD_OK;
}

static meta_page* meta_active(cdb_db* db)
{
	return &db->meta[db->active_meta];
}

/* ---- The undo journal --------------------------------------------------------------------------------------- */

/* Tells one image from another, all 64 KB of it. A checksum over the whole page would not: a page ends with its own, and
   a CRC run over data and then its CRC comes to the same value for every sound page, so an older journal's image in the
   same place would pass. */
static uint32_t undo_check(const cdb_db* db, const uint8_t* image)
{
	uint32_t own = get_u32(image + PAGE_CRC_OFF);
	return page_crc(db, image) ^ (own << 1 | own >> 31);
}

static uint32_t undo_dirs(uint32_t count)
{
	return count / UNDO_ENTRIES + (count % UNDO_ENTRIES != 0 ? 1u : 0u);
}

/* How many entries the directory page at index lists, of count. */
static uint32_t undo_listed(uint32_t count, uint32_t index)
{
	return min_u32(count - index * UNDO_ENTRIES, UNDO_ENTRIES);
}

/* Whether a directory page's head is one of a journal of count images that undoes a commit on the active meta. */
static bool undo_head_valid(cdb_db* db, const undo_page* u, uint32_t count, uint32_t index)
{
	const meta_page* m = meta_active(db);
	return u->magic == UNDO_MAGIC && u->txn_id == m->txn_id && u->meta_crc == m->crc32 && u->count == count &&
	       u->index == index;
}

/* Reads the directory page at index of the journal of count images ending at end; *valid is false, with nothing
   recorded, when what is there is not one. */
static dd_status undo_load(cdb_db* db, uint32_t end, uint32_t count, uint32_t index, bool* valid)
{
	dd_status s;
	*valid = true;
	if (db->undo_index == index)
	{
		return DD_OK;
	}
	db->undo_index = CDB_INVALID_PAGE;
	s = io_read_raw(db, end - undo_dirs(count) + index, (uint8_t*)db->undo, false);
	if (s != DD_OK)
	{
		return s;
	}
	*valid = undo_head_valid(db, db->undo, count, index) && db->undo->crc32 == page_crc(db, (const uint8_t*)db->undo);
	if (*valid)
	{
		db->undo_index = index;
	}
	return DD_OK;
}

/* The pending journal's entry for page_id and the page its image is at; *entry is null when it has none. */
static dd_status undo_lookup(cdb_db* db, uint32_t page_id, const undo_entry** entry, uint32_t* image)
{
	uint32_t count = db->undo_count;
	uint32_t dirs = undo_dirs(count);
	uint32_t d;
	*entry = NULL;
	for (d = 0; d < dirs; ++d)
	{
		bool valid;
		uint32_t lo = 0;
		uint32_t hi = undo_listed(count, d);
		dd_status s = undo_load(db, db->undo_end, count, d, &valid);
		if (s != DD_OK)
		{
			return s;
		}
		if (!valid)
		{
			return note(db, DD_MALFORMED, page_id, 0, "the undo journal is damaged");
		}
		while (lo < hi)
		{
			uint32_t mid = lo + (hi - lo) / 2;
			if (db->undo->entries[mid].page_id < page_id)
			{
				lo = mid + 1;
			}
			else
			{
				hi = mid;
			}
		}
		if (lo < undo_listed(count, d))
		{
			if (db->undo->entries[lo].page_id == page_id)
			{
				*entry = &db->undo->entries[lo];
				*image = db->undo_end - dirs - count + d * UNDO_ENTRIES + lo;
			}
			return DD_OK;
		}
	}
	return DD_OK;
}

/* Whether every image of the journal is there, for a page the active meta can reach. */
static dd_status undo_whole(cdb_db* db, uint32_t end, uint32_t count, bool* whole)
{
	uint64_t total = meta_active(db)->total_pages;
	uint32_t dirs = undo_dirs(count);
	uint32_t last = CDB_SYMDIR_START - 1;
	uint32_t image = end - dirs - count;
	uint32_t d;
	for (d = 0; d < dirs; ++d)
	{
		uint32_t listed = undo_listed(count, d);
		uint32_t i;
		dd_status s = undo_load(db, end, count, d, whole);
		if (s != DD_OK || !*whole)
		{
			return s;
		}
		for (i = 0; i < listed; ++i)
		{
			undo_entry e = db->undo->entries[i];
			*whole = e.page_id > last && e.page_id < total;
			if (!*whole)
			{
				return DD_OK;
			}
			last = e.page_id;
			s = io_read_raw(db, image, db->scratch, false);
			if (s != DD_OK)
			{
				return s;
			}
			*whole = undo_check(db, db->scratch) == e.check;
			if (!*whole)
			{
				return DD_OK;
			}
			image += 1;
		}
	}
	return DD_OK;
}

/* Looks for the journal of a commit that stopped between changing pages in place and publishing its meta. A journal
   that is not whole is ignored: a commit changes no page before its journal is flushed. */
static dd_status undo_find(cdb_db* db)
{
	uint64_t size = db->file.reader.size(db->file.reader.ctx);
	uint64_t pages = size / CDB_PAGE_SIZE;
	uint64_t total = meta_active(db)->total_pages;
	uint32_t was = db->undo_count;
	uint64_t head[UNDO_HEAD / 8];
	uint32_t count;
	uint32_t end;
	size_t got = 0;
	bool valid = false;
	dd_status s;
	db->undo_count = 0;
	if (size == UINT64_MAX)
	{
		return note(db, DD_IO, CDB_INVALID_PAGE, host_os_error(db), "the file size could not be read");
	}
	if (size % CDB_PAGE_SIZE != 0 || pages <= total || pages > CDB_INVALID_PAGE)
	{
		return DD_OK;
	}
	end = (uint32_t)pages;
	s = db->file.reader.read_at(db->file.reader.ctx, (uint64_t)(end - 1) * CDB_PAGE_SIZE,
	                            dd_slice_u8_make((uint8_t*)head, sizeof head), &got);
	if (s != DD_OK)
	{
		return note(db, s, end - 1, host_os_error(db), "the undo journal could not be read");
	}
	if (got != sizeof head || head[0] != UNDO_MAGIC || head[1] != meta_active(db)->txn_id)
	{
		return DD_OK;
	}
	count = (uint32_t)(head[2] >> 32);
	if (count == 0 || (uint64_t)count + undo_dirs(count) > pages - total)
	{
		return DD_OK;
	}
	db->undo_index = CDB_INVALID_PAGE;
	s = undo_load(db, end, count, undo_dirs(count) - 1, &valid);
	if (s != DD_OK || !valid)
	{
		return s;
	}
	if (was != count || db->undo_end != end || db->undo_crc != db->undo->crc32)
	{
		uint32_t crc = db->undo->crc32;
		s = undo_whole(db, end, count, &valid);
		if (s != DD_OK || !valid)
		{
			return s;
		}
		db->undo_end = end;
		db->undo_crc = crc;
	}
	db->undo_count = count;
	return DD_OK;
}

/* Puts back the pages the interrupted commit changed, then retires its journal. The caller holds the exclusive lock.
   The journal is flushed first: the pages must not change before it is durable, and a failed commit may not have
   got that far. Interrupted, it is done again. */
static dd_status undo_apply(cdb_db* db)
{
	uint32_t count = db->undo_count;
	uint32_t dirs = undo_dirs(count);
	uint32_t d;
	dd_status s = io_fsync(db);
	for (d = 0; d < dirs && s == DD_OK; ++d)
	{
		uint32_t i;
		bool valid;
		s = undo_load(db, db->undo_end, count, d, &valid);
		if (s == DD_OK && !valid)
		{
			s = note(db, DD_MALFORMED, CDB_INVALID_PAGE, 0, "the undo journal is damaged");
		}
		for (i = 0; s == DD_OK && i < undo_listed(count, d); ++i)
		{
			uint32_t page_id = db->undo->entries[i].page_id;
			s = io_read(db, page_id, db->scratch, false);
			if (s == DD_OK)
			{
				s = io_write(db, page_id, db->scratch);
			}
		}
	}
	if (s == DD_OK)
	{
		s = io_fsync(db);
	}
	if (s == DD_OK)
	{
		memset(db->scratch, 0, CDB_PAGE_SIZE);
		s = io_write(db, db->undo_end - 1, db->scratch);
	}
	if (s == DD_OK)
	{
		db->undo_count = 0;
	}
	return s;
}

/* Writes the journal of the first count pages in flush_keys, as the file has them, to end at the file's last page. */
static dd_status undo_write(cdb_db* db, uint32_t count)
{
	const meta_page* base = &db->meta_read[db->active_meta];
	uint64_t size = db->file.reader.size(db->file.reader.ctx);
	uint64_t pages = size / CDB_PAGE_SIZE + (size % CDB_PAGE_SIZE != 0 ? 1u : 0u);
	uint32_t dirs = undo_dirs(count);
	uint64_t end = meta_active(db)->total_pages + count + dirs;
	uint32_t image;
	uint32_t d;
	if (size == UINT64_MAX)
	{
		return note(db, DD_IO, CDB_INVALID_PAGE, host_os_error(db), "the file size could not be read");
	}
	end = end > pages ? end : pages;
	if (end > CDB_INVALID_PAGE)
	{
		return note(db, DD_LIMIT, CDB_INVALID_PAGE, 0, "the file has no room for the undo journal");
	}
	image = (uint32_t)end - dirs - count;
	db->undo_index = CDB_INVALID_PAGE;
	for (d = 0; d < dirs; ++d)
	{
		undo_page* u = db->undo;
		uint32_t listed = undo_listed(count, d);
		uint32_t i;
		dd_status s;
		memset(u, 0, sizeof *u);
		u->magic = UNDO_MAGIC;
		u->txn_id = base->txn_id;
		u->meta_crc = base->crc32;
		u->count = count;
		u->index = d;
		for (i = 0; i < listed; ++i)
		{
			uint32_t page_id = (uint32_t)(db->flush_keys[d * UNDO_ENTRIES + i] >> 32);
			s = io_read_raw(db, page_id, db->scratch, false);
			if (s == DD_OK)
			{
				s = io_write(db, image, db->scratch);
			}
			if (s != DD_OK)
			{
				return s;
			}
			u->entries[i].page_id = page_id;
			u->entries[i].check = undo_check(db, db->scratch);
			image += 1;
		}
		u->crc32 = page_crc(db, (const uint8_t*)u);
		s = io_write(db, (uint32_t)end - dirs + d, (const uint8_t*)u);
		if (s != DD_OK)
		{
			return s;
		}
	}
	return DD_OK;
}

/* What every call begins with, once it has the lock: the newest meta, and whether a commit on it was interrupted. */
static dd_status db_refresh_meta(cdb_db* db)
{
	dd_status s = meta_reload(db);
	return s == DD_OK ? undo_find(db) : s;
}

/* Counts one more step along a chain of page links, at page: false, with DD_MALFORMED recorded, once the walk has
   taken more steps than the file has pages, which only links that loop can make it do. */
static bool chain_step(cdb_db* db, uint64_t* steps, uint32_t page)
{
	*steps += 1;
	if (*steps <= meta_active(db)->total_pages)
	{
		return true;
	}
	(void)note(db, DD_MALFORMED, page, 0, "a page chain is longer than the file (a cycle?)");
	return false;
}

/* ---- The page cache ----------------------------------------------------------------------------------------- */

static const uint32_t HT_EMPTY = UINT32_C(0xFFFFFFFF);

/* Stamps the page's checksum and writes it: the one place a data page goes out. */
static dd_status page_write_checked(cdb_db* db, uint32_t page_id, uint8_t* bytes)
{
	put_u32(bytes + PAGE_CRC_OFF, page_crc(db, bytes));
	return io_write(db, page_id, bytes);
}

static dd_status page_read_checked(cdb_db* db, uint32_t page_id, uint8_t* bytes)
{
	dd_status s = io_read(db, page_id, bytes, false);
	if (s != DD_OK)
	{
		return s;
	}
	if (get_u32(bytes + PAGE_CRC_OFF) != page_crc(db, bytes))
	{
		return note(db, DD_MALFORMED, page_id, 0, "page checksum mismatch");
	}
	return DD_OK;
}

static uint32_t ht_home(const cdb_db* db, uint32_t page_id)
{
	return (uint32_t)(mix64(page_id) & db->ht_mask);
}

/* The entry holding page_id, or the empty one where it would go. */
static uint32_t ht_probe(const cdb_db* db, uint32_t page_id)
{
	uint32_t i = ht_home(db, page_id);
	while (db->ht[i] != HT_EMPTY && db->slots[db->ht[i]].page_id != page_id)
	{
		i = (i + 1) & db->ht_mask;
	}
	return i;
}

static void ht_insert(cdb_db* db, uint32_t page_id, uint32_t slot)
{
	uint32_t i = ht_home(db, page_id);
	while (db->ht[i] != HT_EMPTY)
	{
		i = (i + 1) & db->ht_mask;
	}
	db->ht[i] = slot;
}

static void ht_remove(cdb_db* db, uint32_t page_id)
{
	uint32_t mask = db->ht_mask;
	uint32_t i = ht_probe(db, page_id);
	uint32_t j;
	if (db->ht[i] == HT_EMPTY)
	{
		return;
	}
	db->ht[i] = HT_EMPTY;
	/* Shift what follows back, keeping every probe chain intact. */
	j = (i + 1) & mask;
	while (db->ht[j] != HT_EMPTY)
	{
		uint32_t home = ht_home(db, db->slots[db->ht[j]].page_id);
		bool move = home <= j ? (i >= home && i < j) : (i >= home || i < j);
		if (move)
		{
			db->ht[i] = db->ht[j];
			db->ht[j] = HT_EMPTY;
			i = j;
		}
		j = (j + 1) & mask;
	}
}

/* A slot to reuse, by a clock sweep: first a clean unpinned one, needing no I/O; then a dirty one beyond the committed
   watermark, written out early. Spilling is safe only for those: a page that existed before the transaction is
   modified in place, and writing its mid-transaction bytes would destroy the copy that a rollback, or a reader on the
   older meta, still needs. Spilled pages remain unreachable until commit starts writing pre-existing pages.
   UINT32_MAX when every slot is pinned, unsafe to spill, or the spill failed. */
static uint32_t cache_evict(cdb_db* db)
{
	uint32_t pass;
	for (pass = 0; pass < 2; ++pass)
	{
		uint32_t scan;
		for (scan = 0; scan < db->cache_capacity; ++scan)
		{
			uint32_t i = db->clock_hand;
			cache_slot* slot = &db->slots[i];
			db->clock_hand = (db->clock_hand + 1) % db->cache_capacity;
			if (!slot->valid)
			{
				return i;
			}
			if (slot->pin_count > 0)
			{
				continue;
			}
			if (slot->dirty)
			{
				if (pass == 0 || !slot->fresh)
				{
					continue;
				}
				if (page_write_checked(db, slot->page_id, slot->bytes) != DD_OK)
				{
					return UINT32_MAX;
				}
				slot->dirty = false;
				db->cache_spills += 1;
			}
			ht_remove(db, slot->page_id);
			slot->valid = false;
			slot->fresh = false;
			slot->page_id = CDB_INVALID_PAGE;
			return i;
		}
	}
	return UINT32_MAX;
}

static uint32_t cache_claim(cdb_db* db)
{
	uint64_t gen = db->err_gen;
	uint32_t s = cache_evict(db);
	if (s == UINT32_MAX && gen == db->err_gen)
	{
		(void)note(db, DD_LIMIT, CDB_INVALID_PAGE, 0, "every cache page is pinned or unsafe to spill");
	}
	return s;
}

static bool page_is_fresh(const cdb_db* db, uint32_t page_id)
{
	return db->in_txn && page_id >= db->meta_read[db->active_meta].total_pages;
}

/* A page pinned in the cache, read and checked when it is not there; null, with the cause recorded, when it cannot
   be had. The bytes stay valid only while it is pinned: any other pin may reuse an unpinned slot. */
static uint8_t* page_pin_cached(cdb_db* db, uint32_t page_id)
{
	uint32_t i;
	uint32_t s;
	cache_slot* slot;
	if (page_id >= db->meta[db->active_meta].total_pages)
	{
		(void)note(db, DD_MALFORMED, page_id, 0, "a page link is outside the current extent");
		return NULL;
	}
	i = ht_probe(db, page_id);
	if (db->ht[i] != HT_EMPTY)
	{
		slot = &db->slots[db->ht[i]];
		slot->pin_count += 1;
		db->cache_hits += 1;
		return slot->bytes;
	}
	db->cache_misses += 1;
	s = cache_claim(db);
	if (s == UINT32_MAX)
	{
		return NULL;
	}
	slot = &db->slots[s];
	if (page_read_checked(db, page_id, slot->bytes) != DD_OK)
	{
		return NULL;
	}
	slot->page_id = page_id;
	slot->pin_count = 1;
	slot->dirty = false;
	slot->valid = true;
	slot->fresh = page_is_fresh(db, page_id);
	ht_insert(db, page_id, s);
	return slot->bytes;
}

static uint8_t* page_pin(cdb_db* db, uint32_t page_id)
{
	if (page_id < CDB_RESERVED_PAGES)
	{
		(void)note(db, DD_MALFORMED, page_id, 0, "a data page link points to a reserved page");
		return NULL;
	}
	return page_pin_cached(db, page_id);
}

static uint8_t* symdir_pin(cdb_db* db, uint32_t page_id)
{
	CDB_CHECK(page_id >= CDB_SYMDIR_START && page_id < CDB_RESERVED_PAGES);
	return page_pin_cached(db, page_id);
}

/* A page pinned without reading it, zeroed and dirty: for a page just allocated, which the caller fills. */
static uint8_t* page_pin_zero(cdb_db* db, uint32_t page_id)
{
	uint32_t i;
	uint32_t s;
	cache_slot* slot;
	CDB_CHECK(page_id != CDB_INVALID_PAGE);
	i = ht_probe(db, page_id);
	if (db->ht[i] != HT_EMPTY)
	{
		slot = &db->slots[db->ht[i]];
		slot->pin_count += 1;
		memset(slot->bytes, 0, CDB_PAGE_SIZE);
		slot->dirty = true;
		slot->fresh = page_is_fresh(db, page_id);
		return slot->bytes;
	}
	s = cache_claim(db);
	if (s == UINT32_MAX)
	{
		return NULL;
	}
	slot = &db->slots[s];
	memset(slot->bytes, 0, CDB_PAGE_SIZE);
	slot->page_id = page_id;
	slot->pin_count = 1;
	slot->dirty = true;
	slot->valid = true;
	slot->fresh = page_is_fresh(db, page_id);
	ht_insert(db, page_id, s);
	return slot->bytes;
}

static void page_unpin(cdb_db* db, uint32_t page_id)
{
	uint32_t i = ht_probe(db, page_id);
	cache_slot* slot;
	if (db->ht[i] == HT_EMPTY)
	{
		return;
	}
	slot = &db->slots[db->ht[i]];
	if (slot->pin_count > 0)
	{
		slot->pin_count -= 1;
	}
}

static void page_dirty(cdb_db* db, uint32_t page_id)
{
	uint32_t i = ht_probe(db, page_id);
	if (db->ht[i] == HT_EMPTY)
	{
		return;
	}
	db->slots[db->ht[i]].dirty = true;
}

/* Lists the dirty pages in flush_keys, in page order so the storage sees sequential writes it can coalesce: how many.
 */
static uint32_t cache_dirty(cdb_db* db)
{
	uint32_t count = 0;
	uint32_t i;
	for (i = 0; i < db->cache_capacity; ++i)
	{
		const cache_slot* slot = &db->slots[i];
		if (slot->valid && slot->dirty)
		{
			db->flush_keys[count] = ((uint64_t)slot->page_id << 32) | (uint64_t)i;
			count += 1;
		}
	}
	for (i = 1; i < count; ++i)
	{
		uint64_t key = db->flush_keys[i];
		uint32_t j = i;
		while (j > 0 && db->flush_keys[j - 1] > key)
		{
			db->flush_keys[j] = db->flush_keys[j - 1];
			j -= 1;
		}
		db->flush_keys[j] = key;
	}
	return count;
}

/* Writes the pages flush_keys lists from from up to to. */
static dd_status cache_flush(cdb_db* db, uint32_t from, uint32_t to)
{
	uint32_t i;
	for (i = from; i < to; ++i)
	{
		cache_slot* slot = &db->slots[(uint32_t)(db->flush_keys[i] & UINT64_C(0xFFFFFFFF))];
		dd_status s = page_write_checked(db, slot->page_id, slot->bytes);
		if (s != DD_OK)
		{
			return s;
		}
		slot->dirty = false;
	}
	return DD_OK;
}

/* Discard speculative pages, or drop the whole cache after an incomplete commit that may have changed the file. */
static void cache_discard(cdb_db* db, bool all)
{
	uint32_t i;
	for (i = 0; i < db->cache_capacity; ++i)
	{
		cache_slot* slot = &db->slots[i];
		if (!slot->valid)
		{
			continue;
		}
		if (slot->pin_count != 0)
		{
			slot->fresh = false;
			continue;
		}
		if (!all && !slot->dirty && !slot->fresh)
		{
			continue;
		}
		ht_remove(db, slot->page_id);
		slot->valid = false;
		slot->dirty = false;
		slot->fresh = false;
		slot->page_id = CDB_INVALID_PAGE;
	}
}

/* ---- The page allocator: the free list, then the bump watermark --------------------------------------------- */

/* Whether page_id names a data page: past the reserved pages and inside the extent. The free list holds only these. */
static bool page_is_data(cdb_db* db, uint32_t page_id)
{
	return page_id >= (uint32_t)CDB_RESERVED_PAGES && page_id < meta_active(db)->total_pages;
}

static dd_status page_alloc(cdb_db* db, uint32_t* out)
{
	meta_page* m = meta_active(db);
	uint32_t pid = CDB_INVALID_PAGE;
	if (m->freelist_head != CDB_INVALID_PAGE)
	{
		uint32_t fl = m->freelist_head;
		uint8_t* bytes;
		freelist_header* fp;
		if (!page_is_data(db, fl))
		{
			return note(db, DD_MALFORMED, fl, 0, "the free list starts outside the file's data pages");
		}
		bytes = page_pin(db, fl);
		if (bytes == NULL)
		{
			return pin_failure(db);
		}
		fp = (freelist_header*)bytes;
		if (fp->count > FREELIST_CAPACITY)
		{
			page_unpin(db, fl);
			return note(db, DD_MALFORMED, fl, 0, "free-list page holds more than it can");
		}
		if (fp->count > 0)
		{
			pid = get_u32(bytes + sizeof(freelist_header) + (size_t)4 * (fp->count - 1));
			if (!page_is_data(db, pid))
			{
				page_unpin(db, fl);
				return note(db, DD_MALFORMED, fl, 0, "a free-list entry lies outside the file's data pages");
			}
			fp->count -= 1;
			page_dirty(db, fl);
			page_unpin(db, fl);
		}
		else
		{
			/* An empty list page is itself the allocation. */
			m->freelist_head = fp->next_page;
			page_unpin(db, fl);
			pid = fl;
		}
	}
	if (pid == CDB_INVALID_PAGE)
	{
		if (m->total_pages >= (uint64_t)CDB_INVALID_PAGE)
		{
			return note(db, DD_LIMIT, CDB_INVALID_PAGE, 0, "the file has as many pages as a page id can name");
		}
		pid = (uint32_t)m->total_pages;
		m->total_pages += 1;
	}
	*out = pid;
	return DD_OK;
}

/* Returns a page to the free list: on truncation and drops. */
static dd_status page_free(cdb_db* db, uint32_t page_id)
{
	meta_page* m = meta_active(db);
	uint32_t head = m->freelist_head;
	uint8_t* nb;
	freelist_header* nf;
	if (!page_is_data(db, page_id))
	{
		return note(db, DD_MALFORMED, page_id, 0, "a freed page lies outside the file's data pages");
	}
	if (head != CDB_INVALID_PAGE)
	{
		uint8_t* bytes;
		freelist_header* fp;
		if (!page_is_data(db, head))
		{
			return note(db, DD_MALFORMED, head, 0, "the free list starts outside the file's data pages");
		}
		bytes = page_pin(db, head);
		if (bytes == NULL)
		{
			return pin_failure(db);
		}
		fp = (freelist_header*)bytes;
		if (fp->count < FREELIST_CAPACITY)
		{
			put_u32(bytes + sizeof(freelist_header) + (size_t)4 * fp->count, page_id);
			fp->count += 1;
			page_dirty(db, head);
			page_unpin(db, head);
			return DD_OK;
		}
		page_unpin(db, head);
	}
	/* A new list head: the freed page itself, which needs no allocation. */
	nb = page_pin_zero(db, page_id);
	if (nb == NULL)
	{
		return pin_failure(db);
	}
	nf = (freelist_header*)nb;
	nf->next_page = head;
	nf->count = 0;
	page_unpin(db, page_id);
	m->freelist_head = page_id;
	return DD_OK;
}

/* ---- Transactions ------------------------------------------------------------------------------------------- */

static dd_status txn_begin(cdb_db* db)
{
	if (db->in_txn)
	{
		return note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0, "a transaction is already in flight");
	}
	db->in_txn = true;
	return DD_OK;
}

static dd_status meta_write(cdb_db* db, uint32_t which)
{
	meta_page* m = &db->meta[which];
	m->magic = CDB_MAGIC;
	m->crc32 = page_crc(db, (const uint8_t*)m);
	/* Straight to the file: meta pages are never cached as pages. */
	return io_write(db, which == 0 ? (uint32_t)CDB_META_A_PAGE : (uint32_t)CDB_META_B_PAGE, (const uint8_t*)m);
}

/* The meta read under the exclusive lock is the rollback image. Once the commit started, reread the file, which
   may now have a different valid meta, and undo what was written if it has not, without replacing the original failure
   in the diagnostics. An undo that fails too is left to the next write; reads go through the journal until then. */
static void txn_discard(cdb_db* db, bool commit_started)
{
	cache_discard(db, commit_started);
	db->meta[db->active_meta] = db->meta_read[db->active_meta];
	db->in_txn = false;
	if (commit_started)
	{
		cdb_diagnostic failure = db->last;
		uint64_t gen = db->err_gen;
		if (db_refresh_meta(db) == DD_OK && db->undo_count != 0)
		{
			(void)undo_apply(db);
		}
		db->last = failure;
		db->err_gen = gen;
	}
}

/* Writes the dirty pages. A synchronous commit first makes the new pages, which nothing reaches yet, and the journal
   of the existing ones durable, so from its first change in place to its meta the file can be returned to the last
   commit. */
static dd_status txn_flush(cdb_db* db, bool sync)
{
	uint64_t base = db->meta_read[db->active_meta].total_pages;
	uint32_t count = cache_dirty(db);
	uint32_t existing = 0;
	uint32_t i;
	dd_status s;
	while (existing < count && (db->flush_keys[existing] >> 32) < base)
	{
		existing += 1;
	}
	s = cache_flush(db, existing, count);
	if (s == DD_OK && sync && existing != 0)
	{
		s = undo_write(db, existing);
		if (s == DD_OK)
		{
			s = io_fsync(db);
		}
	}
	if (s == DD_OK)
	{
		s = cache_flush(db, 0, existing);
	}
	if (s == DD_OK && sync)
	{
		s = io_fsync(db);
	}
	if (s == DD_OK)
	{
		/* Permanent now, those spilled early included. */
		for (i = 0; i < db->cache_capacity; ++i)
		{
			db->slots[i].fresh = false;
		}
	}
	return s;
}

/* Writes the dirty pages, then the inactive meta with the next transaction id: with it the commit is made. */
static dd_status txn_commit(cdb_db* db, bool sync)
{
	uint32_t next = 1u - db->active_meta;
	bool published = false;
	dd_status s;
	CDB_CHECK(db->in_txn);
	s = txn_flush(db, sync);
	if (s == DD_OK)
	{
		db->meta[next] = db->meta[db->active_meta];
		db->meta[next].txn_id += 1;
		db->meta[next].reader_epoch += 1;
		published = sync;
		s = meta_write(db, next);
	}
	if (s == DD_OK && sync)
	{
		s = io_fsync(db);
	}
	if (s != DD_OK)
	{
		if (published)
		{
			/* The write or its flush failed, but the meta may be in the file all the same. */
			db->unsettled = db->meta[next].txn_id;
		}
		txn_discard(db, true);
		return s;
	}
	db->active_meta = next;
	db->in_txn = false;
	return DD_OK;
}

static void txn_rollback(cdb_db* db)
{
	if (db->in_txn)
	{
		txn_discard(db, false);
	}
}

/* Ends a write that did not reach commit. */
static dd_status write_failed(cdb_db* db, dd_status status)
{
	txn_rollback(db);
	file_unlock(db);
	cdb_audit(db, "a failed write");
	return status;
}

/* Ends a write: commits, unlocks. */
static dd_status write_done(cdb_db* db, bool sync, const char* where)
{
	dd_status s = txn_commit(db, sync);
	file_unlock(db);
	cdb_audit(db, where);
	return s;
}

/* Ends a write that found nothing to change: the transaction modified nothing, so it ends without a commit. */
static dd_status write_nothing(cdb_db* db, dd_status status)
{
	db->in_txn = false;
	file_unlock(db);
	cdb_audit(db, "a write that changed nothing");
	return status;
}

/* Makes the file ready to be changed, under the exclusive lock. A commit whose meta failed to be written or flushed may
   still be lost, and then its journal is what undoes it: the meta is written again and flushed before a write can
   reuse that space. */
static dd_status write_recover(cdb_db* db)
{
	if (db->unsettled != 0)
	{
		if (meta_active(db)->txn_id == db->unsettled)
		{
			dd_status s = meta_write(db, db->active_meta);
			if (s == DD_OK)
			{
				s = io_fsync(db);
			}
			if (s != DD_OK)
			{
				return s;
			}
		}
		db->unsettled = 0;
	}
	return db->undo_count != 0 ? undo_apply(db) : DD_OK;
}

/* Begins a public call that writes: refuses a read-only handle, takes the exclusive lock, refreshes the meta, undoes
   an interrupted commit and begins a transaction; on failure nothing is held. */
static dd_status write_begin(cdb_db* db)
{
	dd_status s;
	if (db->readonly)
	{
		return note(db, DD_ACCESS_DENIED, CDB_INVALID_PAGE, 0, "the store is read-only");
	}
	s = file_lock(db, true);
	if (s != DD_OK)
	{
		return s;
	}
	s = db_refresh_meta(db);
	if (s == DD_OK)
	{
		s = write_recover(db);
	}
	if (s == DD_OK)
	{
		s = txn_begin(db);
	}
	if (s != DD_OK)
	{
		file_unlock(db);
	}
	return s;
}

/* Begins a public call that reads: the shared lock and a refreshed meta; on failure nothing is held. */
static dd_status read_begin(cdb_db* db)
{
	dd_status s = file_lock(db, false);
	if (s != DD_OK)
	{
		return s;
	}
	s = db_refresh_meta(db);
	if (s != DD_OK)
	{
		file_unlock(db);
	}
	return s;
}

/* ---- The symbol directory ----------------------------------------------------------------------------------- */

static void symdir_locate(uint64_t symbol, uint32_t* page, uint32_t* slot)
{
	uint32_t global = (uint32_t)(mix64(symbol) % (uint64_t)SYMDIR_TOTAL_SLOTS);
	*page = (uint32_t)CDB_SYMDIR_START + global / (uint32_t)SYMDIR_SLOTS_PER_PAGE;
	*slot = global % (uint32_t)SYMDIR_SLOTS_PER_PAGE;
}

/* The next slot of a linear probe, wrapping from the last directory page to the first. */
static void symdir_step(uint32_t* page, uint32_t* slot)
{
	*slot += 1;
	if (*slot == (uint32_t)SYMDIR_SLOTS_PER_PAGE)
	{
		*slot = 0;
		*page += 1;
		if (*page >= (uint32_t)(CDB_SYMDIR_START + CDB_SYMDIR_PAGES))
		{
			*page = CDB_SYMDIR_START;
		}
	}
}

static bool symdir_slot_empty(const symdir_slot* s)
{
	return s->root_page == 0 && s->symbol == 0;
}

static bool symdir_slot_live(const symdir_slot* s)
{
	return !symdir_slot_empty(s) && s->root_page != SYMDIR_TOMBSTONE;
}

static dd_status symdir_create(cdb_db* db, uint64_t symbol, uint32_t pg, uint32_t slot, uint32_t* out_root)
{
	uint32_t root_pg = 0;
	uint8_t* rb;
	uint8_t* bytes;
	root_page* root;
	symdir_slot* s;
	uint32_t i;
	dd_status st = page_alloc(db, &root_pg);
	if (st != DD_OK)
	{
		return st;
	}
	rb = page_pin_zero(db, root_pg);
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	root->symbol = symbol;
	root->min_time = UINT64_MAX;
	root->max_time = 0;
	root->record_count = 0;
	root->leaf_count = 0;
	root->first_leaf = CDB_INVALID_PAGE;
	root->last_leaf = CDB_INVALID_PAGE;
	root->current_max_level = 1;
	root->rng_state = (uint32_t)mix64(symbol ^ UINT64_C(0xC0FFEE));
	root->current_node_page = CDB_INVALID_PAGE;
	root->record_size = 0;
	for (i = 0; i < CDB_MAX_LEVEL; ++i)
	{
		root->head_forward[i] = NODE_REF_NIL;
	}
	page_unpin(db, root_pg);

	bytes = symdir_pin(db, pg);
	if (bytes == NULL)
	{
		return pin_failure(db);
	}
	s = (symdir_slot*)bytes + slot;
	s->symbol = symbol;
	s->root_page = root_pg;
	page_dirty(db, pg);
	page_unpin(db, pg);

	meta_active(db)->symbol_count += 1;
	*out_root = root_pg;
	return DD_OK;
}

/* symbol's root page by linear probe: DD_NOT_FOUND when it has none and create_ok is false; else one is made, in the
   earliest tombstone on the probe chain when there is one, so a dropped symbol's slot is used again and the table
   does not fill up. DD_LIMIT only when every slot holds a live symbol. */
static dd_status symdir_lookup(cdb_db* db, uint64_t symbol, uint32_t* out_root, bool create_ok)
{
	uint32_t pg = 0;
	uint32_t slot = 0;
	uint32_t reuse_pg = CDB_INVALID_PAGE;
	uint32_t reuse_slot = 0;
	uint32_t probes;
	symdir_locate(symbol, &pg, &slot);
	for (probes = 0; probes < (uint32_t)SYMDIR_TOTAL_SLOTS; ++probes)
	{
		uint8_t* bytes = symdir_pin(db, pg);
		const symdir_slot* s;
		if (bytes == NULL)
		{
			return pin_failure(db);
		}
		s = (const symdir_slot*)bytes + slot;
		if (s->root_page == SYMDIR_TOMBSTONE)
		{
			if (reuse_pg == CDB_INVALID_PAGE)
			{
				reuse_pg = pg;
				reuse_slot = slot;
			}
			page_unpin(db, pg);
		}
		else if (symdir_slot_empty(s))
		{
			page_unpin(db, pg);
			if (!create_ok)
			{
				return DD_NOT_FOUND;
			}
			if (reuse_pg != CDB_INVALID_PAGE)
			{
				pg = reuse_pg;
				slot = reuse_slot;
			}
			return symdir_create(db, symbol, pg, slot, out_root);
		}
		else if (s->symbol == symbol)
		{
			uint32_t root = s->root_page;
			page_unpin(db, pg);
			*out_root = root;
			return DD_OK;
		}
		else
		{
			page_unpin(db, pg);
		}
		symdir_step(&pg, &slot);
	}
	/* Every slot was probed: the symbol is not there, and no empty slot ends its chain. */
	if (!create_ok)
	{
		return DD_NOT_FOUND;
	}
	if (reuse_pg != CDB_INVALID_PAGE)
	{
		return symdir_create(db, symbol, reuse_pg, reuse_slot, out_root);
	}
	return note(db, DD_LIMIT, CDB_INVALID_PAGE, 0, "the symbol directory is full");
}

/* ---- Skip-list nodes ---------------------------------------------------------------------------------------- */

/* The node ref names, in its page, which stays pinned (*pinned) until the caller unpins it; null, with the cause
   recorded, when the page cannot be had or the ref points outside it. */
static uint8_t* node_load(cdb_db* db, uint64_t ref, uint32_t* pinned)
{
	uint32_t pg = node_ref_page(ref);
	uint32_t slot = node_ref_slot(ref);
	uint8_t* bytes;
	const node_page_header* h;
	if ((ref >> NODE_REF_SLOT_BITS) > UINT32_MAX)
	{
		(void)note(db, DD_MALFORMED, CDB_INVALID_PAGE, 0, "a skip-list link exceeds the page id width");
		return NULL;
	}
	if (slot == 0 || slot > (uint32_t)NODE_PAGE_CAPACITY)
	{
		(void)note(db, DD_MALFORMED, pg, 0, "a skip-list link points outside its node page");
		return NULL;
	}
	bytes = page_pin(db, pg);
	if (bytes == NULL)
	{
		return NULL;
	}
	h = (const node_page_header*)bytes;
	if (h->used_count > NODE_PAGE_CAPACITY || slot > h->used_count)
	{
		page_unpin(db, pg);
		(void)note(db, DD_MALFORMED, pg, 0, "a skip-list link points outside the used node slots");
		return NULL;
	}
	*pinned = pg;
	return bytes + NODE_PAGE_HDR + (size_t)(slot - 1) * NODE_SIZE;
}

/* A new node for the symbol, packed into its current node page while that has room, else into a new one, which is
   chained to the last so a drop can free them all. */
static dd_status node_alloc_in_root(cdb_db* db, uint32_t root_pg, uint64_t* out_ref)
{
	uint8_t* rb = page_pin(db, root_pg);
	root_page* root;
	uint32_t cur;
	uint32_t pg = 0;
	uint8_t* b;
	node_page_header* h;
	dd_status s;
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	cur = root->current_node_page;
	if (cur != CDB_INVALID_PAGE)
	{
		uint8_t* nb = page_pin(db, cur);
		if (nb == NULL)
		{
			page_unpin(db, root_pg);
			return pin_failure(db);
		}
		h = (node_page_header*)nb;
		if (h->used_count > NODE_PAGE_CAPACITY)
		{
			page_unpin(db, cur);
			page_unpin(db, root_pg);
			return note(db, DD_MALFORMED, cur, 0, "node page holds more nodes than it can");
		}
		if (h->used_count < (uint32_t)NODE_PAGE_CAPACITY)
		{
			h->used_count += 1;
			*out_ref = node_ref(cur, h->used_count);
			page_dirty(db, cur);
			page_unpin(db, cur);
			page_unpin(db, root_pg);
			return DD_OK;
		}
		page_unpin(db, cur);
	}
	s = page_alloc(db, &pg);
	if (s != DD_OK)
	{
		page_unpin(db, root_pg);
		return s;
	}
	b = page_pin_zero(db, pg);
	if (b == NULL)
	{
		page_unpin(db, root_pg);
		return pin_failure(db);
	}
	h = (node_page_header*)b;
	h->used_count = 1;
	h->next_node_page = root->current_node_page;
	page_unpin(db, pg);
	root->current_node_page = pg;
	page_dirty(db, root_pg);
	page_unpin(db, root_pg);
	*out_ref = node_ref(pg, 1);
	return DD_OK;
}

/* A tower height for a new node, from the symbol's own generator: p = 1/2 a level. */
static uint32_t random_level(root_page* root)
{
	uint32_t level = 1;
	while (level < CDB_MAX_LEVEL)
	{
		root->rng_state = root->rng_state * 1664525u + 1013904223u;
		if (((root->rng_state >> 16) & 1u) == 0)
		{
			break;
		}
		level += 1;
	}
	return level;
}

/* ---- Descent ------------------------------------------------------------------------------------------------ */

/* Where a key falls in a symbol's skip list: the leaf that holds it, or would - the last whose first key is not above
   it, or the first leaf when every one is above it - and each level's predecessor, for a splice. */
typedef struct descent
{
	uint64_t pred_ref[CDB_MAX_LEVEL]; /* NODE_REF_NIL: the head */
	uint32_t leaf_page;               /* CDB_INVALID_PAGE: no leaf at or before the key */
} descent;

/* strict stops each level at the first node whose key is not below the target, rather than above it, so pred_ref
   holds the predecessors of the node with exactly that key: what skiplist_unlink needs. */
static dd_status descend_ex(cdb_db* db, uint32_t root_pg, uint64_t time, uint32_t seq, bool strict, descent* out)
{
	uint8_t* rb = page_pin(db, root_pg);
	const root_page* root;
	uint64_t curr = NODE_REF_NIL;
	uint64_t steps = 0; /* keys only rise along a descent, so it visits each node once */
	int32_t level;
	uint32_t i;
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (const root_page*)rb;
	for (i = 0; i < CDB_MAX_LEVEL; ++i)
	{
		out->pred_ref[i] = NODE_REF_NIL;
	}
	out->leaf_page = CDB_INVALID_PAGE;
	for (level = (int32_t)root_levels(root) - 1; level >= 0; --level)
	{
		uint32_t lv = (uint32_t)level;
		for (;;)
		{
			uint64_t next;
			uint32_t np = 0;
			const uint8_t* nn;
			uint64_t ft;
			uint32_t fs;
			if (curr == NODE_REF_NIL)
			{
				next = root->head_forward[lv];
			}
			else
			{
				uint32_t cp = 0;
				const uint8_t* cn = node_load(db, curr, &cp);
				if (cn == NULL)
				{
					page_unpin(db, root_pg);
					return pin_failure(db);
				}
				next = node_forward(cn, lv);
				page_unpin(db, cp);
			}
			if (next == NODE_REF_NIL)
			{
				break;
			}
			nn = node_load(db, next, &np);
			if (nn == NULL)
			{
				page_unpin(db, root_pg);
				return pin_failure(db);
			}
			ft = node_first_time(nn);
			fs = node_first_seq(nn);
			page_unpin(db, np);
			if (key_cmp(ft, fs, time, seq) > (strict ? -1 : 0))
			{
				break;
			}
			if (!chain_step(db, &steps, node_ref_page(next)))
			{
				page_unpin(db, root_pg);
				return DD_MALFORMED;
			}
			curr = next;
		}
		out->pred_ref[lv] = curr;
	}
	if (curr != NODE_REF_NIL)
	{
		uint32_t cp = 0;
		const uint8_t* cn = node_load(db, curr, &cp);
		if (cn == NULL)
		{
			page_unpin(db, root_pg);
			return pin_failure(db);
		}
		out->leaf_page = node_leaf(cn);
		page_unpin(db, cp);
	}
	else
	{
		out->leaf_page = root->first_leaf;
	}
	page_unpin(db, root_pg);
	return DD_OK;
}

static dd_status descend(cdb_db* db, uint32_t root_pg, uint64_t time, uint32_t seq, descent* out)
{
	return descend_ex(db, root_pg, time, seq, false, out);
}

/* ---- Leaves ------------------------------------------------------------------------------------------------- */

static void copy_bytes(uint8_t* dst, dd_view_u8 src)
{
	if (src.len != 0)
	{
		memcpy(dst, src.p, src.len);
	}
}

/* A fixed-width leaf's capacity; 0 for a record size no leaf has. */
static uint32_t fixed_cap(uint32_t record_size)
{
	if (record_size == 0 || record_size > CDB_MAX_RECORD_SIZE)
	{
		return 0;
	}
	return (uint32_t)(PAGE_BODY - LEAF_HDR) / (12u + record_size);
}

static size_t fixed_seqs_off(uint32_t cap)
{
	return (size_t)LEAF_HDR + (size_t)8 * cap;
}

static size_t fixed_vals_off(uint32_t cap)
{
	return (size_t)LEAF_HDR + (size_t)12 * cap;
}

static size_t slot_off(uint32_t i)
{
	return (size_t)LEAF_HDR + (size_t)i * SLOT_SIZE;
}

static uint32_t slot_value_offset(const uint8_t* page, uint32_t i)
{
	return get_u32(page + slot_off(i) + SLOT_OFFSET);
}

static uint32_t slot_value_len(const uint8_t* page, uint32_t i)
{
	return get_u16(page + slot_off(i) + SLOT_LEN);
}

static void slot_put(uint8_t* page, uint32_t i, uint64_t time, uint32_t seq, uint32_t offset, uint32_t len)
{
	uint8_t* s = page + slot_off(i);
	put_u64(s + SLOT_TIME, time);
	put_u32(s + SLOT_SEQ, seq);
	put_u32(s + SLOT_OFFSET, offset);
	put_u16(s + SLOT_LEN, (uint16_t)len);
	put_u16(s + SLOT_LEN + 2, 0);
}

static void slot_set_value(uint8_t* page, uint32_t i, uint32_t offset, uint32_t len)
{
	uint8_t* s = page + slot_off(i);
	put_u32(s + SLOT_OFFSET, offset);
	put_u16(s + SLOT_LEN, (uint16_t)len);
}

/* The leaf's record count held to what its layout has room for, so a damaged header cannot send a read outside the
   page. */
static uint32_t leaf_count(const uint8_t* page)
{
	const leaf_header* h = (const leaf_header*)page;
	uint32_t room = h->record_size != 0 ? fixed_cap(h->record_size) : (uint32_t)(PAGE_BODY - LEAF_HDR) / SLOT_SIZE;
	return min_u32(h->record_count, room);
}

/* Whether the leaf's header contradicts its layout: what a writer refuses to build on. */
static bool leaf_damaged(const uint8_t* page)
{
	const leaf_header* h = (const leaf_header*)page;
	if (h->record_size != 0)
	{
		return fixed_cap(h->record_size) == 0 || h->record_count > fixed_cap(h->record_size);
	}
	return h->value_heap_bottom > PAGE_BODY ||
	       (uint64_t)LEAF_HDR + (uint64_t)h->record_count * SLOT_SIZE > (uint64_t)h->value_heap_bottom;
}

static void leaf_key_at(const uint8_t* page, uint32_t i, uint64_t* time, uint32_t* seq)
{
	const leaf_header* h = (const leaf_header*)page;
	if (h->record_size != 0)
	{
		uint32_t cap = fixed_cap(h->record_size);
		*time = get_u64(page + LEAF_HDR + (size_t)8 * i);
		*seq = get_u32(page + fixed_seqs_off(cap) + (size_t)4 * i);
	}
	else
	{
		*time = get_u64(page + slot_off(i) + SLOT_TIME);
		*seq = get_u32(page + slot_off(i) + SLOT_SEQ);
	}
}

/* Record i's value, in the page; false when i is not one of the leaf's records or a damaged slot points outside the
   leaf's heap. */
static bool leaf_value(const uint8_t* page, uint32_t i, dd_view_u8* out)
{
	const leaf_header* h = (const leaf_header*)page;
	uint32_t count = leaf_count(page);
	uint32_t offset;
	uint32_t len;
	if (i >= count)
	{
		return false;
	}
	if (h->record_size != 0)
	{
		uint32_t cap = fixed_cap(h->record_size);
		*out = dd_view_u8_make(page + fixed_vals_off(cap) + (size_t)i * h->record_size, h->record_size);
		return true;
	}
	offset = slot_value_offset(page, i);
	len = slot_value_len(page, i);
	if (offset < h->value_heap_bottom || offset < slot_off(count) || offset > PAGE_BODY || len > CDB_MAX_VALUE ||
	    len > PAGE_BODY - offset)
	{
		return false;
	}
	*out = dd_view_u8_make(page + offset, len);
	return true;
}

/* The index of the first record whose key is not below (time, seq), or the record count. */
static uint32_t leaf_find(const uint8_t* page, uint64_t time, uint32_t seq, bool* exact)
{
	uint32_t count = leaf_count(page);
	uint32_t lo = 0;
	uint32_t hi = count;
	*exact = false;
	while (lo < hi)
	{
		uint32_t mid = lo + (hi - lo) / 2;
		uint64_t t;
		uint32_t s;
		leaf_key_at(page, mid, &t, &s);
		if (key_cmp(t, s, time, seq) < 0)
		{
			lo = mid + 1;
		}
		else
		{
			hi = mid;
		}
	}
	if (lo < count)
	{
		uint64_t t;
		uint32_t s;
		leaf_key_at(page, lo, &t, &s);
		*exact = t == time && s == seq;
	}
	return lo;
}

static void leaf_init(uint8_t* page, uint64_t symbol, uint32_t record_size)
{
	leaf_header* h = (leaf_header*)page;
	memset(page, 0, CDB_PAGE_SIZE);
	h->symbol = symbol;
	h->min_time = UINT64_MAX;
	h->max_time = 0;
	h->record_count = 0;
	h->record_size = record_size;
	h->value_heap_bottom = PAGE_BODY;
	h->prev_leaf = CDB_INVALID_PAGE;
	h->next_leaf = CDB_INVALID_PAGE;
	h->skiplist_node_ref = NODE_REF_NIL;
}

static uint32_t leaf_free_space(const leaf_header* h)
{
	uint64_t slots_end = (uint64_t)LEAF_HDR + (uint64_t)h->record_count * SLOT_SIZE;
	if (h->value_heap_bottom > PAGE_BODY || slots_end > (uint64_t)h->value_heap_bottom)
	{
		return 0;
	}
	return h->value_heap_bottom - (uint32_t)slots_end;
}

/* Whether the leaf has room for one more record of vlen bytes. */
static bool leaf_has_room(const leaf_header* h, size_t vlen)
{
	if (h->record_size != 0)
	{
		return h->record_count < fixed_cap(h->record_size);
	}
	return (size_t)leaf_free_space(h) >= SLOT_SIZE + vlen;
}

typedef enum upsert_result
{
	UPSERT_DONE,
	UPSERT_FULL,       /* the caller splits */
	UPSERT_EXISTS,     /* a duplicate, and no overwrite */
	UPSERT_WRONG_SIZE, /* a value of another length than a fixed-width symbol's records */
	UPSERT_DAMAGED     /* the leaf's layout is broken */
} upsert_result;

static dd_status upsert_failure(cdb_db* db, upsert_result r)
{
	switch (r)
	{
	case UPSERT_DONE: return DD_OK;
	case UPSERT_FULL: return note(db, DD_LIMIT, CDB_INVALID_PAGE, 0, "a leaf has no room after a split");
	case UPSERT_EXISTS: return note(db, DD_EXISTS, CDB_INVALID_PAGE, 0, "a record with that key exists");
	case UPSERT_WRONG_SIZE:
		return note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0, "a value's length is not the symbol's record size");
	case UPSERT_DAMAGED: return note(db, DD_MALFORMED, CDB_INVALID_PAGE, 0, "a leaf's layout is damaged");
	}
	return DD_MALFORMED;
}

static void leaf_widen_bounds(leaf_header* h, uint64_t time)
{
	if (time < h->min_time)
	{
		h->min_time = time;
	}
	if (time > h->max_time)
	{
		h->max_time = time;
	}
}

/* Puts (time, seq, value) into the leaf; with overwrite an existing key is replaced, and *replaced says so. */
static upsert_result leaf_upsert(uint8_t* page, uint64_t time, uint32_t seq, dd_view_u8 value, bool overwrite,
                                 bool* replaced)
{
	leaf_header* h = (leaf_header*)page;
	bool exact = false;
	uint32_t pos;
	*replaced = false;
	if (leaf_damaged(page))
	{
		return UPSERT_DAMAGED;
	}
	pos = leaf_find(page, time, seq, &exact);
	if (h->record_size != 0)
	{
		uint32_t r = h->record_size;
		uint32_t cap = fixed_cap(r);
		uint8_t* seqs = page + fixed_seqs_off(cap);
		uint8_t* vals = page + fixed_vals_off(cap);
		uint32_t tail;
		if (value.len != r)
		{
			return UPSERT_WRONG_SIZE;
		}
		if (exact)
		{
			if (!overwrite)
			{
				return UPSERT_EXISTS;
			}
			copy_bytes(vals + (size_t)pos * r, value);
			*replaced = true;
			return UPSERT_DONE;
		}
		if (h->record_count >= cap)
		{
			return UPSERT_FULL;
		}
		tail = h->record_count - pos;
		if (tail != 0)
		{
			memmove(page + LEAF_HDR + (size_t)8 * (pos + 1), page + LEAF_HDR + (size_t)8 * pos, (size_t)tail * 8);
			memmove(seqs + (size_t)4 * (pos + 1), seqs + (size_t)4 * pos, (size_t)tail * 4);
			memmove(vals + (size_t)(pos + 1) * r, vals + (size_t)pos * r, (size_t)tail * r);
		}
		put_u64(page + LEAF_HDR + (size_t)8 * pos, time);
		put_u32(seqs + (size_t)4 * pos, seq);
		copy_bytes(vals + (size_t)pos * r, value);
		h->record_count += 1;
		leaf_widen_bounds(h, time);
		return UPSERT_DONE;
	}
	if (exact)
	{
		uint32_t old_offset = slot_value_offset(page, pos);
		uint32_t old_len = slot_value_len(page, pos);
		if (!overwrite)
		{
			return UPSERT_EXISTS;
		}
		if (old_offset < h->value_heap_bottom || old_offset > PAGE_BODY || old_len > PAGE_BODY - old_offset)
		{
			return UPSERT_DAMAGED;
		}
		if (value.len <= old_len)
		{
			/* Shrinking leaves a hole that the next compaction reclaims. */
			copy_bytes(page + old_offset, value);
			slot_set_value(page, pos, old_offset, (uint32_t)value.len);
		}
		else
		{
			if ((size_t)leaf_free_space(h) < value.len)
			{
				return UPSERT_FULL;
			}
			h->value_heap_bottom -= (uint32_t)value.len;
			copy_bytes(page + h->value_heap_bottom, value);
			slot_set_value(page, pos, h->value_heap_bottom, (uint32_t)value.len);
		}
		*replaced = true;
		return UPSERT_DONE;
	}
	if ((size_t)leaf_free_space(h) < SLOT_SIZE + value.len)
	{
		return UPSERT_FULL;
	}
	h->value_heap_bottom -= (uint32_t)value.len;
	copy_bytes(page + h->value_heap_bottom, value);
	if (pos < h->record_count)
	{
		memmove(page + slot_off(pos + 1), page + slot_off(pos), (size_t)(h->record_count - pos) * SLOT_SIZE);
	}
	slot_put(page, pos, time, seq, h->value_heap_bottom, (uint32_t)value.len);
	h->record_count += 1;
	leaf_widen_bounds(h, time);
	return UPSERT_DONE;
}

/* Drops the first n records, shifting the rest down. */
static void leaf_drop_front(uint8_t* page, uint32_t n)
{
	leaf_header* h = (leaf_header*)page;
	uint32_t count = leaf_count(page);
	uint32_t tail;
	CDB_CHECK(n <= count);
	tail = count - n;
	if (h->record_size != 0)
	{
		uint32_t r = h->record_size;
		uint32_t cap = fixed_cap(r);
		uint8_t* seqs = page + fixed_seqs_off(cap);
		uint8_t* vals = page + fixed_vals_off(cap);
		memmove(page + LEAF_HDR, page + LEAF_HDR + (size_t)8 * n, (size_t)tail * 8);
		memmove(seqs, seqs + (size_t)4 * n, (size_t)tail * 4);
		memmove(vals, vals + (size_t)n * r, (size_t)tail * r);
	}
	else
	{
		memmove(page + slot_off(0), page + slot_off(n), (size_t)tail * SLOT_SIZE);
	}
	h->record_count = tail;
}

/* Removes record pos. */
static void leaf_erase(uint8_t* page, uint32_t pos)
{
	leaf_header* h = (leaf_header*)page;
	uint32_t count = leaf_count(page);
	uint32_t tail;
	CDB_CHECK(pos < count);
	tail = count - pos - 1;
	if (h->record_size != 0)
	{
		uint32_t r = h->record_size;
		uint32_t cap = fixed_cap(r);
		uint8_t* seqs = page + fixed_seqs_off(cap);
		uint8_t* vals = page + fixed_vals_off(cap);
		memmove(page + LEAF_HDR + (size_t)8 * pos, page + LEAF_HDR + (size_t)8 * (pos + 1), (size_t)tail * 8);
		memmove(seqs + (size_t)4 * pos, seqs + (size_t)4 * (pos + 1), (size_t)tail * 4);
		memmove(vals + (size_t)pos * r, vals + (size_t)(pos + 1) * r, (size_t)tail * r);
	}
	else
	{
		memmove(page + slot_off(pos), page + slot_off(pos + 1), (size_t)tail * SLOT_SIZE);
	}
	h->record_count = count - 1;
}

/* Sets min_time and max_time from the records there are. */
static void leaf_refresh_bounds(uint8_t* page)
{
	leaf_header* h = (leaf_header*)page;
	uint32_t count = leaf_count(page);
	uint64_t t;
	uint32_t s;
	if (count == 0)
	{
		h->min_time = UINT64_MAX;
		h->max_time = 0;
		h->value_heap_bottom = PAGE_BODY;
		return;
	}
	leaf_key_at(page, 0, &t, &s);
	h->min_time = t;
	leaf_key_at(page, count - 1, &t, &s);
	h->max_time = t;
}

/* Compacts a variable-width leaf's value heap through the scratch page; fixed-width leaves cannot fragment. Every
   value is checked and copied out before a slot changes, so a damaged leaf is refused untouched. */
static dd_status leaf_compact(cdb_db* db, uint32_t leaf_pg, uint8_t* page)
{
	leaf_header* h = (leaf_header*)page;
	uint32_t count = leaf_count(page);
	uint32_t slots_end = (uint32_t)LEAF_HDR + count * (uint32_t)SLOT_SIZE;
	uint32_t cursor = PAGE_BODY;
	uint32_t i;
	if (h->record_size != 0)
	{
		return DD_OK;
	}
	for (i = 0; i < count; ++i)
	{
		dd_view_u8 v;
		if (!leaf_value(page, i, &v) || v.len > (size_t)(cursor - slots_end))
		{
			return note(db, DD_MALFORMED, leaf_pg, 0, "a record's value lies outside its leaf");
		}
		cursor -= (uint32_t)v.len;
		copy_bytes(db->scratch + cursor, v);
	}
	cursor = PAGE_BODY;
	for (i = 0; i < count; ++i)
	{
		uint32_t len = slot_value_len(page, i);
		cursor -= len;
		slot_set_value(page, i, cursor, len);
	}
	memcpy(page + cursor, db->scratch + cursor, PAGE_BODY - cursor);
	h->value_heap_bottom = cursor;
	return DD_OK;
}

/* ---- Splicing an index node in ------------------------------------------------------------------------------ */

/* Links a new node for leaf_pg, whose first key is (first_time, first_seq), at level levels, after the predecessors
   a descent found; and points the leaf back at it. */
static dd_status skiplist_splice(cdb_db* db, uint32_t root_pg, const descent* desc, uint32_t level, uint64_t first_time,
                                 uint32_t first_seq, uint32_t leaf_pg)
{
	uint64_t new_ref = NODE_REF_NIL;
	uint32_t np = 0;
	uint8_t* nn;
	uint8_t* rb;
	uint8_t* lb;
	root_page* root;
	uint32_t i;
	dd_status s = node_alloc_in_root(db, root_pg, &new_ref);
	if (s != DD_OK)
	{
		return s;
	}
	nn = node_load(db, new_ref, &np);
	if (nn == NULL)
	{
		return pin_failure(db);
	}
	node_set_key(nn, first_time, first_seq);
	put_u32(nn + NODE_LEAF_PAGE, leaf_pg);
	nn[NODE_LEVEL] = (uint8_t)level;
	memset(nn + NODE_LEVEL + 1, 0, 3);
	for (i = 0; i < CDB_MAX_LEVEL; ++i)
	{
		node_set_forward(nn, i, NODE_REF_NIL);
	}
	page_dirty(db, np);
	page_unpin(db, np);

	/* At each level up to its height: new.forward = pred.forward, pred.forward = new (the root's head for none). */
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	page_dirty(db, root_pg);
	for (i = 0; i < level; ++i)
	{
		uint64_t pred = desc->pred_ref[i];
		uint64_t old_next;
		if (pred == NODE_REF_NIL)
		{
			old_next = root->head_forward[i];
			root->head_forward[i] = new_ref;
		}
		else
		{
			uint32_t pp = 0;
			uint8_t* pn = node_load(db, pred, &pp);
			if (pn == NULL)
			{
				page_unpin(db, root_pg);
				return pin_failure(db);
			}
			old_next = node_forward(pn, i);
			node_set_forward(pn, i, new_ref);
			page_dirty(db, pp);
			page_unpin(db, pp);
		}
		nn = node_load(db, new_ref, &np);
		if (nn == NULL)
		{
			page_unpin(db, root_pg);
			return pin_failure(db);
		}
		node_set_forward(nn, i, old_next);
		page_dirty(db, np);
		page_unpin(db, np);
	}
	if (level > root->current_max_level)
	{
		root->current_max_level = (uint8_t)level;
	}
	page_unpin(db, root_pg);

	lb = page_pin(db, leaf_pg);
	if (lb == NULL)
	{
		return pin_failure(db);
	}
	((leaf_header*)lb)->skiplist_node_ref = new_ref;
	page_dirty(db, leaf_pg);
	page_unpin(db, leaf_pg);
	return DD_OK;
}

/* ---- Inserting a record ------------------------------------------------------------------------------------- */

/* Counts one more record of the symbol, at time. */
static dd_status root_count_insert(cdb_db* db, uint32_t root_pg, uint64_t time)
{
	uint8_t* rb = page_pin(db, root_pg);
	root_page* root;
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	root->record_count += 1;
	if (time < root->min_time)
	{
		root->min_time = time;
	}
	if (time > root->max_time)
	{
		root->max_time = time;
	}
	page_dirty(db, root_pg);
	page_unpin(db, root_pg);
	return DD_OK;
}

/* Moves leaf_pg's index node, ref, to the leaf's new first key; DD_MALFORMED when the node is another leaf's. */
static dd_status leaf_rekey(cdb_db* db, uint32_t leaf_pg, uint64_t ref, uint64_t time, uint32_t seq)
{
	uint32_t np = 0;
	uint8_t* nn = node_load(db, ref, &np);
	if (nn == NULL)
	{
		return pin_failure(db);
	}
	if (node_leaf(nn) != leaf_pg)
	{
		page_unpin(db, np);
		return note(db, DD_MALFORMED, leaf_pg, 0, "a leaf's index node belongs to another leaf");
	}
	node_set_key(nn, time, seq);
	page_dirty(db, np);
	page_unpin(db, np);
	return DD_OK;
}

/* Hooks an already populated leaf into the chain and index. The new leaf already knows both neighbours. */
static dd_status leaf_link_after(cdb_db* db, uint32_t root_pg, uint32_t pg, uint32_t prev, uint32_t next, uint64_t time,
                                 uint32_t seq)
{
	descent d;
	uint8_t* b = page_pin(db, prev);
	root_page* root;
	uint32_t level;
	dd_status s;
	if (b == NULL)
	{
		return pin_failure(db);
	}
	((leaf_header*)b)->next_leaf = pg;
	page_dirty(db, prev);
	page_unpin(db, prev);
	if (next != CDB_INVALID_PAGE)
	{
		b = page_pin(db, next);
		if (b == NULL)
		{
			return pin_failure(db);
		}
		((leaf_header*)b)->prev_leaf = pg;
		page_dirty(db, next);
		page_unpin(db, next);
	}
	b = page_pin(db, root_pg);
	if (b == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)b;
	root->leaf_count += 1;
	if (root->last_leaf == prev)
	{
		root->last_leaf = pg;
	}
	level = random_level(root);
	page_dirty(db, root_pg);
	page_unpin(db, root_pg);
	s = descend(db, root_pg, time, seq, &d);
	return s == DD_OK ? skiplist_splice(db, root_pg, &d, level, time, seq, pg) : s;
}

typedef struct leaf_repack
{
	uint64_t time;
	dd_view_u8 value;
	uint32_t seq;
	uint32_t at;
	uint32_t count;
	uint32_t next;
	bool replaced;
} leaf_repack;

/* Fills one output leaf from the sorted stream of old records plus the pending put. */
static dd_status leaf_repack_part(cdb_db* db, uint8_t* page, leaf_repack* put)
{
	while (put->next < put->count)
	{
		uint64_t time = put->time;
		uint32_t seq = put->seq;
		dd_view_u8 value = put->value;
		bool replaced = false;
		upsert_result r;
		if (put->next != put->at)
		{
			uint32_t idx = put->next - (uint32_t)(put->next > put->at && !put->replaced);
			if (!leaf_value(db->scratch, idx, &value))
			{
				return upsert_failure(db, UPSERT_DAMAGED);
			}
			leaf_key_at(db->scratch, idx, &time, &seq);
		}
		if (!leaf_has_room((const leaf_header*)page, value.len))
		{
			return leaf_count(page) == 0 ? upsert_failure(db, UPSERT_DAMAGED) : DD_OK;
		}
		r = leaf_upsert(page, time, seq, value, false, &replaced);
		if (r != UPSERT_DONE)
		{
			return upsert_failure(db, r);
		}
		put->next += 1;
	}
	return DD_OK;
}

/* Repack by bytes including the pending put, rather than dividing the old rows by count. The old rows fit in their
   original page, and the pending value fits in an empty page, so even an insertion between two large values
   needs at most three leaves. */
static dd_status leaf_repack_put(cdb_db* db, uint32_t root_pg, uint32_t leaf_pg, uint64_t time, uint32_t seq,
                                 dd_view_u8 value, bool* replaced)
{
	uint8_t* b = page_pin(db, leaf_pg);
	leaf_header old;
	leaf_repack put = {.time = time, .value = value, .seq = seq};
	uint32_t prev;
	uint32_t pg = leaf_pg;
	dd_status s = DD_OK;
	if (b == NULL)
	{
		return pin_failure(db);
	}
	old = *(const leaf_header*)b;
	memcpy(db->scratch, b, PAGE_BODY);
	put.at = leaf_find(db->scratch, time, seq, &put.replaced);
	put.count = old.record_count + (uint32_t)!put.replaced;
	*replaced = put.replaced;
	prev = old.prev_leaf;
	for (;;)
	{
		leaf_header* h = (leaf_header*)b;
		uint64_t first = 0;
		uint32_t first_seq = 0;
		leaf_init(b, old.symbol, old.record_size);
		h->prev_leaf = prev;
		h->next_leaf = old.next_leaf;
		h->skiplist_node_ref = pg == leaf_pg ? old.skiplist_node_ref : NODE_REF_NIL;
		page_dirty(db, pg);
		s = leaf_repack_part(db, b, &put);
		if (s == DD_OK)
		{
			leaf_key_at(b, 0, &first, &first_seq);
		}
		page_unpin(db, pg);
		if (s != DD_OK)
		{
			return s;
		}
		s = pg == leaf_pg ? leaf_rekey(db, leaf_pg, old.skiplist_node_ref, first, first_seq)
		                  : leaf_link_after(db, root_pg, pg, prev, old.next_leaf, first, first_seq);
		if (s != DD_OK || put.next == put.count)
		{
			return s;
		}
		prev = pg;
		s = page_alloc(db, &pg);
		if (s != DD_OK)
		{
			return s;
		}
		b = page_pin_zero(db, pg);
		if (b == NULL)
		{
			return pin_failure(db);
		}
	}
}

/* Starts a symbol's first leaf with one record. */
static dd_status symbol_insert_first(cdb_db* db, uint32_t root_pg, uint64_t time, uint32_t seq, dd_view_u8 value)
{
	uint8_t* rb = page_pin(db, root_pg);
	root_page* root;
	uint32_t leaf_pg = 0;
	uint8_t* lb;
	bool replaced = false;
	upsert_result r;
	uint32_t level = 1;
	descent d;
	uint32_t i;
	dd_status s;
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	s = page_alloc(db, &leaf_pg);
	if (s != DD_OK)
	{
		page_unpin(db, root_pg);
		return s;
	}
	lb = page_pin_zero(db, leaf_pg);
	if (lb == NULL)
	{
		page_unpin(db, root_pg);
		return pin_failure(db);
	}
	leaf_init(lb, root->symbol, root->record_size);
	r = leaf_upsert(lb, time, seq, value, false, &replaced);
	page_dirty(db, leaf_pg);
	page_unpin(db, leaf_pg);
	if (r != UPSERT_DONE)
	{
		page_unpin(db, root_pg);
		return upsert_failure(db, r);
	}
	root->first_leaf = leaf_pg;
	root->last_leaf = leaf_pg;
	root->leaf_count = 1;
	root->record_count = 1;
	root->min_time = time;
	root->max_time = time;
	level = random_level(root);
	page_dirty(db, root_pg);
	page_unpin(db, root_pg);
	for (i = 0; i < CDB_MAX_LEVEL; ++i)
	{
		d.pred_ref[i] = NODE_REF_NIL;
	}
	d.leaf_page = CDB_INVALID_PAGE;
	return skiplist_splice(db, root_pg, &d, level, time, seq, leaf_pg);
}

/* Appends a record past the end of the symbol in a new last leaf, after a full last leaf_pg, instead of splitting
   it: sorted ingest fills leaves completely. */
static dd_status symbol_append_leaf(cdb_db* db, uint32_t root_pg, uint32_t leaf_pg, uint64_t symbol,
                                    uint32_t record_size, uint64_t time, uint32_t seq, dd_view_u8 value)
{
	uint32_t new_pg = 0;
	uint8_t* nb;
	bool replaced = false;
	upsert_result r;
	dd_status s = page_alloc(db, &new_pg);
	if (s != DD_OK)
	{
		return s;
	}
	nb = page_pin_zero(db, new_pg);
	if (nb == NULL)
	{
		return pin_failure(db);
	}
	leaf_init(nb, symbol, record_size);
	r = leaf_upsert(nb, time, seq, value, false, &replaced);
	((leaf_header*)nb)->prev_leaf = leaf_pg;
	page_dirty(db, new_pg);
	page_unpin(db, new_pg);
	if (r != UPSERT_DONE)
	{
		return upsert_failure(db, r);
	}
	s = leaf_link_after(db, root_pg, new_pg, leaf_pg, CDB_INVALID_PAGE, time, seq);
	return s == DD_OK ? root_count_insert(db, root_pg, time) : s;
}

/* Inserts (time, seq, value) into a symbol's skip list; with overwrite an existing key is replaced, and *replaced
   says so. */
static dd_status symbol_insert(cdb_db* db, uint32_t root_pg, uint64_t time, uint32_t seq, dd_view_u8 value,
                               bool overwrite, bool* replaced)
{
	uint8_t* rb;
	uint32_t first;
	uint32_t tail;
	uint32_t leaf_pg;
	uint8_t* lb;
	leaf_header* lh;
	bool after_last = false;
	bool before_first = false;
	upsert_result r;
	descent d;
	dd_status s;
	*replaced = false;
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	first = ((const root_page*)rb)->first_leaf;
	tail = ((const root_page*)rb)->last_leaf;
	page_unpin(db, root_pg);
	if (first == CDB_INVALID_PAGE)
	{
		return symbol_insert_first(db, root_pg, time, seq, value);
	}

	/* Ingest is overwhelmingly sorted, so try the last leaf before paying for a descent. */
	if (tail != CDB_INVALID_PAGE)
	{
		uint8_t* tb = page_pin(db, tail);
		const leaf_header* th;
		bool placed = false;
		if (tb == NULL)
		{
			return pin_failure(db);
		}
		th = (const leaf_header*)tb;
		if (leaf_count(tb) > 0 && th->next_leaf == CDB_INVALID_PAGE)
		{
			uint64_t lt;
			uint32_t lsq;
			leaf_key_at(tb, leaf_count(tb) - 1, &lt, &lsq);
			if (key_cmp(time, seq, lt, lsq) > 0 &&
			    leaf_upsert(tb, time, seq, value, overwrite, replaced) == UPSERT_DONE)
			{
				page_dirty(db, tail);
				placed = true;
			}
		}
		page_unpin(db, tail);
		if (placed)
		{
			return root_count_insert(db, root_pg, time);
		}
	}

	s = descend(db, root_pg, time, seq, &d);
	if (s != DD_OK)
	{
		return s;
	}
	leaf_pg = d.leaf_page != CDB_INVALID_PAGE ? d.leaf_page : first;
	lb = page_pin(db, leaf_pg);
	if (lb == NULL)
	{
		return pin_failure(db);
	}
	lh = (leaf_header*)lb;
	if (leaf_count(lb) > 0)
	{
		uint64_t lt;
		uint32_t lsq;
		leaf_key_at(lb, leaf_count(lb) - 1, &lt, &lsq);
		after_last = key_cmp(time, seq, lt, lsq) > 0;
		leaf_key_at(lb, 0, &lt, &lsq);
		before_first = key_cmp(time, seq, lt, lsq) < 0;
	}

	/* Past everything in a full last leaf: start a new leaf rather than split. */
	if (after_last && !leaf_has_room(lh, value.len) && lh->next_leaf == CDB_INVALID_PAGE)
	{
		uint32_t record_size = lh->record_size;
		uint64_t symbol = lh->symbol;
		page_unpin(db, leaf_pg);
		return symbol_append_leaf(db, root_pg, leaf_pg, symbol, record_size, time, seq, value);
	}

	r = leaf_upsert(lb, time, seq, value, overwrite, replaced);
	if (r == UPSERT_DONE)
	{
		uint64_t ref = lh->skiplist_node_ref;
		page_dirty(db, leaf_pg);
		page_unpin(db, leaf_pg);
		if (before_first)
		{
			s = leaf_rekey(db, leaf_pg, ref, time, seq);
			if (s != DD_OK)
			{
				return s;
			}
		}
		return *replaced ? DD_OK : root_count_insert(db, root_pg, time);
	}
	page_unpin(db, leaf_pg);
	if (r != UPSERT_FULL)
	{
		return upsert_failure(db, r);
	}

	s = leaf_repack_put(db, root_pg, leaf_pg, time, seq, value, replaced);
	return s == DD_OK && !*replaced ? root_count_insert(db, root_pg, time) : s;
}

/* ---- Deleting ----------------------------------------------------------------------------------------------- */

static void root_recompute_level(root_page* root)
{
	uint8_t level = 1;
	int32_t i;
	for (i = CDB_MAX_LEVEL - 1; i >= 0; --i)
	{
		if (root->head_forward[i] != NODE_REF_NIL)
		{
			level = (uint8_t)(i + 1);
			break;
		}
	}
	root->current_max_level = level;
}

/* Unlinks leaf_pg's node, ref, from every level of its skip list. Node slots are never reused, so the slot stays
   behind. Every link is checked before any changes: a node that is not the leaf's, a height no node has, or a level
   that does not lead to the node is DD_MALFORMED, and the index is left as it was. */
static dd_status skiplist_unlink(cdb_db* db, uint32_t root_pg, uint32_t leaf_pg, uint64_t ref)
{
	uint64_t fwd[CDB_MAX_LEVEL];
	uint32_t level;
	uint32_t np = 0;
	uint8_t* nn;
	uint8_t* rb;
	root_page* root;
	descent d;
	uint64_t first_time;
	uint32_t first_seq;
	uint32_t i;
	dd_status s;
	nn = node_load(db, ref, &np);
	if (nn == NULL)
	{
		return pin_failure(db);
	}
	if (node_leaf(nn) != leaf_pg)
	{
		page_unpin(db, np);
		return note(db, DD_MALFORMED, leaf_pg, 0, "a leaf's index node belongs to another leaf");
	}
	if (!node_level_valid(nn))
	{
		page_unpin(db, np);
		return note(db, DD_MALFORMED, node_ref_page(ref), 0, "an index node has a height no node can have");
	}
	level = node_level(nn);
	first_time = node_first_time(nn);
	first_seq = node_first_seq(nn);
	for (i = 0; i < CDB_MAX_LEVEL; ++i)
	{
		fwd[i] = node_forward(nn, i);
	}
	page_unpin(db, np);

	s = descend_ex(db, root_pg, first_time, first_seq, true, &d);
	if (s != DD_OK)
	{
		return s;
	}
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	for (i = 0; i < level; ++i)
	{
		uint64_t pred = d.pred_ref[i];
		uint64_t link;
		if (pred == NODE_REF_NIL)
		{
			link = root->head_forward[i];
		}
		else
		{
			uint32_t pp = 0;
			const uint8_t* pn = node_load(db, pred, &pp);
			if (pn == NULL)
			{
				page_unpin(db, root_pg);
				return pin_failure(db);
			}
			link = node_forward(pn, i);
			page_unpin(db, pp);
		}
		if (link != ref)
		{
			page_unpin(db, root_pg);
			return note(db, DD_MALFORMED, node_ref_page(ref), 0, "an index node is not linked where its key puts it");
		}
	}

	nn = node_load(db, ref, &np);
	if (nn == NULL)
	{
		page_unpin(db, root_pg);
		return pin_failure(db);
	}
	put_u32(nn + NODE_LEAF_PAGE, CDB_INVALID_PAGE);
	page_dirty(db, np);
	page_unpin(db, np);
	page_dirty(db, root_pg);
	for (i = 0; i < level; ++i)
	{
		uint64_t pred = d.pred_ref[i];
		if (pred == NODE_REF_NIL)
		{
			root->head_forward[i] = fwd[i];
		}
		else
		{
			uint32_t pp = 0;
			uint8_t* pn = node_load(db, pred, &pp);
			if (pn == NULL)
			{
				page_unpin(db, root_pg);
				return pin_failure(db);
			}
			node_set_forward(pn, i, fwd[i]);
			page_dirty(db, pp);
			page_unpin(db, pp);
		}
	}
	root_recompute_level(root);
	page_unpin(db, root_pg);
	return DD_OK;
}

/* Drops an emptied leaf from the index, the leaf chain and the file. */
static dd_status leaf_unlink(cdb_db* db, uint32_t root_pg, uint32_t leaf_pg)
{
	uint32_t prev;
	uint32_t next;
	uint64_t ref;
	uint8_t* lb = page_pin(db, leaf_pg);
	uint8_t* rb;
	root_page* root;
	dd_status s;
	if (lb == NULL)
	{
		return pin_failure(db);
	}
	prev = ((const leaf_header*)lb)->prev_leaf;
	next = ((const leaf_header*)lb)->next_leaf;
	ref = ((const leaf_header*)lb)->skiplist_node_ref;
	page_unpin(db, leaf_pg);
	/* The neighbours must name this leaf back, or the splice below would cut the chain somewhere else. */
	if (prev != CDB_INVALID_PAGE)
	{
		const uint8_t* pb = page_pin(db, prev);
		bool linked;
		if (pb == NULL)
		{
			return pin_failure(db);
		}
		linked = ((const leaf_header*)pb)->next_leaf == leaf_pg;
		page_unpin(db, prev);
		if (!linked)
		{
			return note(db, DD_MALFORMED, prev, 0, "a leaf's previous leaf does not link to it");
		}
	}
	if (next != CDB_INVALID_PAGE)
	{
		const uint8_t* xb = page_pin(db, next);
		bool linked;
		if (xb == NULL)
		{
			return pin_failure(db);
		}
		linked = ((const leaf_header*)xb)->prev_leaf == leaf_pg;
		page_unpin(db, next);
		if (!linked)
		{
			return note(db, DD_MALFORMED, next, 0, "a leaf's next leaf does not link back to it");
		}
	}
	if (ref == NODE_REF_NIL)
	{
		return note(db, DD_MALFORMED, leaf_pg, 0, "a leaf has no index node");
	}
	s = skiplist_unlink(db, root_pg, leaf_pg, ref);
	if (s != DD_OK)
	{
		return s;
	}
	if (prev != CDB_INVALID_PAGE)
	{
		uint8_t* pb = page_pin(db, prev);
		if (pb == NULL)
		{
			return pin_failure(db);
		}
		((leaf_header*)pb)->next_leaf = next;
		page_dirty(db, prev);
		page_unpin(db, prev);
	}
	if (next != CDB_INVALID_PAGE)
	{
		uint8_t* xb = page_pin(db, next);
		if (xb == NULL)
		{
			return pin_failure(db);
		}
		((leaf_header*)xb)->prev_leaf = prev;
		page_dirty(db, next);
		page_unpin(db, next);
	}
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	if (root->first_leaf == leaf_pg)
	{
		root->first_leaf = next;
	}
	if (root->last_leaf == leaf_pg)
	{
		root->last_leaf = prev;
	}
	if (root->leaf_count > 0)
	{
		root->leaf_count -= 1;
	}
	page_dirty(db, root_pg);
	page_unpin(db, root_pg);
	return page_free(db, leaf_pg);
}

/* A time bound of a leaf, read through a pin. */
static dd_status leaf_time_bound(cdb_db* db, uint32_t leaf_pg, bool max, uint64_t* out)
{
	uint8_t* lb = page_pin(db, leaf_pg);
	if (lb == NULL)
	{
		return pin_failure(db);
	}
	*out = max ? ((const leaf_header*)lb)->max_time : ((const leaf_header*)lb)->min_time;
	page_unpin(db, leaf_pg);
	return DD_OK;
}

/* Deletes the record at (time, seq): DD_NOT_FOUND when there is none. */
static dd_status symbol_delete(cdb_db* db, uint32_t root_pg, uint64_t time, uint32_t seq)
{
	descent d;
	uint32_t leaf_pg;
	uint8_t* lb;
	uint8_t* rb;
	root_page* root;
	bool exact = false;
	uint32_t pos;
	bool now_empty;
	uint64_t new_first_time = 0;
	uint32_t new_first_seq = 0;
	uint64_t ref;
	dd_status s = descend(db, root_pg, time, seq, &d);
	if (s != DD_OK)
	{
		return s;
	}
	leaf_pg = d.leaf_page;
	if (leaf_pg == CDB_INVALID_PAGE)
	{
		return DD_NOT_FOUND;
	}
	lb = page_pin(db, leaf_pg);
	if (lb == NULL)
	{
		return pin_failure(db);
	}
	if (leaf_damaged(lb))
	{
		page_unpin(db, leaf_pg);
		return note(db, DD_MALFORMED, leaf_pg, 0, "the leaf header does not fit its layout");
	}
	pos = leaf_find(lb, time, seq, &exact);
	if (!exact)
	{
		page_unpin(db, leaf_pg);
		return DD_NOT_FOUND;
	}
	page_dirty(db, leaf_pg);
	leaf_erase(lb, pos);
	now_empty = leaf_count(lb) == 0;
	leaf_refresh_bounds(lb);
	if (!now_empty)
	{
		leaf_key_at(lb, 0, &new_first_time, &new_first_seq);
		s = leaf_compact(db, leaf_pg, lb);
	}
	ref = ((const leaf_header*)lb)->skiplist_node_ref;
	page_unpin(db, leaf_pg);
	if (s != DD_OK)
	{
		return s;
	}

	if (now_empty)
	{
		s = leaf_unlink(db, root_pg, leaf_pg);
		if (s != DD_OK)
		{
			return s;
		}
	}
	else if (pos == 0 && ref != NODE_REF_NIL)
	{
		/* The leaf's first key moved, and its index node follows it. */
		s = leaf_rekey(db, leaf_pg, ref, new_first_time, new_first_seq);
		if (s != DD_OK)
		{
			return s;
		}
	}

	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	root = (root_page*)rb;
	page_dirty(db, root_pg);
	if (root->record_count > 0)
	{
		root->record_count -= 1;
	}
	if (root->first_leaf == CDB_INVALID_PAGE)
	{
		root->min_time = UINT64_MAX;
		root->max_time = 0;
	}
	else
	{
		uint64_t min_time = 0;
		uint64_t max_time = 0;
		s = leaf_time_bound(db, root->first_leaf, false, &min_time);
		if (s == DD_OK)
		{
			s = leaf_time_bound(db, root->last_leaf, true, &max_time);
		}
		if (s != DD_OK)
		{
			page_unpin(db, root_pg);
			return s;
		}
		root->min_time = min_time;
		root->max_time = max_time;
	}
	page_unpin(db, root_pg);
	return DD_OK;
}

/* The smallest key not below (time, seq) in the symbol: DD_NOT_FOUND when there is none. */
static dd_status find_first_ge(cdb_db* db, uint32_t root_pg, uint64_t time, uint32_t seq, uint64_t* time_out,
                               uint32_t* seq_out)
{
	descent d;
	uint32_t lp;
	uint64_t steps = 0;
	dd_status s = descend(db, root_pg, time, seq, &d);
	if (s != DD_OK)
	{
		return s;
	}
	lp = d.leaf_page;
	while (lp != CDB_INVALID_PAGE)
	{
		uint8_t* lb;
		bool exact = false;
		uint32_t pos;
		uint32_t next;
		if (!chain_step(db, &steps, lp))
		{
			return DD_MALFORMED;
		}
		lb = page_pin(db, lp);
		if (lb == NULL)
		{
			return pin_failure(db);
		}
		pos = leaf_find(lb, time, seq, &exact);
		if (pos < leaf_count(lb))
		{
			leaf_key_at(lb, pos, time_out, seq_out);
			page_unpin(db, lp);
			return DD_OK;
		}
		next = ((const leaf_header*)lb)->next_leaf;
		page_unpin(db, lp);
		lp = next;
	}
	return DD_NOT_FOUND;
}

/* ---- Cursors ------------------------------------------------------------------------------------------------ */

/* The first record of symbol whose key is not below (time, seq) and whose time is not above time_hi: its leaf and
   slot, and its key where asked; CDB_INVALID_PAGE when there is none. A page that cannot be read also answers none,
   having recorded why (db->err_gen moves), so a caller tells the two apart. The caller holds the shared lock. */
static void cursor_seek(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, uint64_t time_hi, uint32_t* out_leaf,
                        uint32_t* out_slot, uint64_t* out_key_time, uint32_t* out_key_seq)
{
	uint32_t root_pg = 0;
	uint32_t lp;
	uint64_t steps = 0;
	descent d;
	*out_leaf = CDB_INVALID_PAGE;
	*out_slot = 0;
	if (symdir_lookup(db, symbol, &root_pg, false) != DD_OK)
	{
		return;
	}
	if (descend(db, root_pg, time, seq, &d) != DD_OK)
	{
		return;
	}
	lp = d.leaf_page;
	/* Every key on a later leaf is above the target, so the same search there lands on its first slot. */
	while (lp != CDB_INVALID_PAGE && chain_step(db, &steps, lp))
	{
		uint8_t* lb = page_pin(db, lp);
		bool exact = false;
		uint32_t pos;
		uint32_t next;
		if (lb == NULL)
		{
			return;
		}
		pos = leaf_find(lb, time, seq, &exact);
		if (pos < leaf_count(lb))
		{
			uint64_t kt;
			uint32_t ks;
			leaf_key_at(lb, pos, &kt, &ks);
			if (kt <= time_hi)
			{
				*out_leaf = lp;
				*out_slot = pos;
				if (out_key_time != NULL)
				{
					*out_key_time = kt;
				}
				if (out_key_seq != NULL)
				{
					*out_key_seq = ks;
				}
			}
			page_unpin(db, lp);
			return;
		}
		next = ((const leaf_header*)lb)->next_leaf;
		page_unpin(db, lp);
		lp = next;
	}
}

/* The last record whose key is not above (time, seq) and whose time is not below time_lo; as cursor_seek. */
static void cursor_seek_rev(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, uint64_t time_lo,
                            uint32_t* out_leaf, uint32_t* out_slot)
{
	uint32_t root_pg = 0;
	uint32_t lp;
	uint64_t steps = 0;
	descent d;
	*out_leaf = CDB_INVALID_PAGE;
	*out_slot = 0;
	if (symdir_lookup(db, symbol, &root_pg, false) != DD_OK)
	{
		return;
	}
	if (descend(db, root_pg, time, seq, &d) != DD_OK)
	{
		return;
	}
	lp = d.leaf_page;
	/* Every key on an earlier leaf is below the target, so the same search there lands past its last record. */
	while (lp != CDB_INVALID_PAGE && chain_step(db, &steps, lp))
	{
		uint8_t* lb = page_pin(db, lp);
		bool exact = false;
		uint32_t pos;
		uint32_t hit;
		uint32_t prev;
		if (lb == NULL)
		{
			return;
		}
		pos = leaf_find(lb, time, seq, &exact);
		hit = exact ? pos : (pos > 0 ? pos - 1 : UINT32_MAX);
		if (hit != UINT32_MAX && hit < leaf_count(lb))
		{
			uint64_t kt;
			uint32_t ks;
			leaf_key_at(lb, hit, &kt, &ks);
			if (kt >= time_lo)
			{
				*out_leaf = lp;
				*out_slot = hit;
			}
			page_unpin(db, lp);
			return;
		}
		prev = ((const leaf_header*)lb)->prev_leaf;
		page_unpin(db, lp);
		lp = prev;
	}
}

/* ---- Opening and closing ------------------------------------------------------------------------------------ */

static dd_status fail_text(dd_error* error, dd_status status, const char* text)
{
	return dd_fail(error, status, dd_string_cstr(text));
}

/* Where a store's parts lie in its block. */
typedef struct db_plan
{
	size_t slots_off;
	size_t ht_off;
	size_t keys_off;
	size_t storage_off; /* the cache's pages, the scratch page, the undo directory's */
	size_t size;
	uint32_t pages;
	uint32_t ht_size;
} db_plan;

static uint32_t config_pages(const cdb_config* config)
{
	return config->cache_pages < CDB_MIN_CACHE_PAGES ? (uint32_t)CDB_MIN_CACHE_PAGES : config->cache_pages;
}

static bool plan_part(size_t* at, size_t count, size_t size)
{
	size_t bytes;
	return dd_mul_size(count, size, &bytes) && dd_add_size(*at, bytes, at) && dd_align_size(*at, 8, at);
}

static bool db_layout(uint32_t pages, db_plan* out)
{
	size_t at;
	uint64_t ht = 1;
	if (pages > (UINT32_C(1) << 30))
	{
		return false;
	}
	while (ht < (uint64_t)pages * 2)
	{
		ht <<= 1;
	}
	out->pages = pages;
	out->ht_size = (uint32_t)ht;
	if (!dd_align_size(sizeof(cdb_db), 8, &at))
	{
		return false;
	}
	out->slots_off = at;
	if (!plan_part(&at, pages, sizeof(cache_slot)))
	{
		return false;
	}
	out->ht_off = at;
	if (!plan_part(&at, (size_t)ht, sizeof(uint32_t)))
	{
		return false;
	}
	out->keys_off = at;
	if (!plan_part(&at, pages, sizeof(uint64_t)))
	{
		return false;
	}
	out->storage_off = at;
	if (!plan_part(&at, (size_t)pages + 2, CDB_PAGE_SIZE))
	{
		return false;
	}
	out->size = at;
	return true;
}

static bool host_valid(const cdb_host* host)
{
	return host->open != NULL && host->close != NULL && host->lock != NULL && host->unlock != NULL &&
	       host->sleep_ms != NULL;
}

size_t cdb_db_size(const cdb_config* config)
{
	db_plan plan;
	if (config == NULL || !db_layout(config_pages(config), &plan))
	{
		return 0;
	}
	return plan.size;
}

/* Lays an empty file out: zeroed symbol directory pages, then both meta pages - the format's last step, so an
   interrupted format leaves a file of zero page bodies, which the next open formats again. */
static dd_status db_format_fresh(cdb_db* db)
{
	meta_page* m = &db->meta[0];
	uint32_t p;
	dd_status s;
	memset(db->scratch, 0, CDB_PAGE_SIZE);
	for (p = CDB_SYMDIR_START; p < (uint32_t)(CDB_SYMDIR_START + CDB_SYMDIR_PAGES); ++p)
	{
		s = page_write_checked(db, p, db->scratch);
		if (s != DD_OK)
		{
			return s;
		}
	}
	memset(m, 0, sizeof *m);
	m->magic = CDB_MAGIC;
	m->txn_id = 1;
	m->total_pages = CDB_RESERVED_PAGES;
	m->freelist_head = CDB_INVALID_PAGE;
	m->symbol_count = 0;
	m->reader_epoch = 1;
	db->meta[1] = *m;
	db->meta[1].txn_id = 0; /* B is the older */
	db->active_meta = 0;
	s = meta_write(db, 0);
	if (s == DD_OK)
	{
		s = meta_write(db, 1);
	}
	if (s == DD_OK)
	{
		s = io_fsync(db);
	}
	return s;
}

/* An interrupted format leaves only zero page bodies. Require a checksummed first directory page to distinguish
   it from an unrelated file of zeros, and the last directory checksum at the full reserved length. */
static dd_status db_blank(cdb_db* db, uint64_t size, bool full_directory, bool* blank)
{
	uint64_t pages = (size + CDB_PAGE_SIZE - 1) / CDB_PAGE_SIZE;
	uint32_t zero_crc;
	uint64_t p;
	*blank = size == 0;
	if (size < (uint64_t)(CDB_SYMDIR_START + 1) * CDB_PAGE_SIZE)
	{
		return DD_OK;
	}
	memset(db->scratch, 0, CDB_PAGE_SIZE);
	zero_crc = page_crc(db, db->scratch);
	*blank = true;
	for (p = 0; p < pages && *blank; ++p)
	{
		uint32_t stored;
		size_t i;
		dd_status s = io_read(db, (uint32_t)p, db->scratch, true);
		if (s != DD_OK)
		{
			return s;
		}
		for (i = 0; i < PAGE_BODY && *blank; ++i)
		{
			*blank = db->scratch[i] == 0;
		}
		stored = get_u32(db->scratch + PAGE_CRC_OFF);
		if (p < CDB_SYMDIR_START)
		{
			*blank = *blank && stored == 0;
		}
		else if (p == CDB_SYMDIR_START || (full_directory && p + 1 == pages))
		{
			*blank = *blank && stored == zero_crc;
		}
		else
		{
			*blank = *blank && (stored == 0 || stored == zero_crc);
		}
	}
	return DD_OK;
}

/* Formats an empty file, or reads both meta pages of a database and undoes an interrupted commit. */
static dd_status db_load(cdb_db* db)
{
	uint64_t size = db->file.reader.size(db->file.reader.ctx);
	uint64_t reserved = (uint64_t)CDB_RESERVED_PAGES * CDB_PAGE_SIZE;
	uint32_t active = 0;
	dd_status s;
	bool blank = false;
	if (size == UINT64_MAX)
	{
		return note(db, DD_IO, CDB_INVALID_PAGE, host_os_error(db), "the file size could not be read");
	}
	if (size >= reserved)
	{
		s = io_read(db, CDB_META_A_PAGE, (uint8_t*)&db->meta_read[0], false);
		if (s == DD_OK)
		{
			s = io_read(db, CDB_META_B_PAGE, (uint8_t*)&db->meta_read[1], false);
		}
		if (s != DD_OK)
		{
			return s;
		}
		if (meta_pick(db, &db->meta_read[0], &db->meta_read[1], &active))
		{
			s = meta_check_extent(db, active, size);
			if (s != DD_OK)
			{
				return s;
			}
			db->meta[0] = db->meta_read[0];
			db->meta[1] = db->meta_read[1];
			db->active_meta = active;
			s = undo_find(db);
			return s == DD_OK && db->undo_count != 0 && !db->readonly ? undo_apply(db) : s;
		}
	}
	if (!db->readonly && size <= reserved)
	{
		s = db_blank(db, size, size == reserved, &blank);
		if (s != DD_OK)
		{
			return s;
		}
		if (blank)
		{
			return db_format_fresh(db);
		}
	}
	return note(db, DD_MALFORMED, CDB_INVALID_PAGE, 0, "no valid meta page: not a database of this format");
}

/* The file's structures are read and written in the processor's byte order, and the format is little-endian. */
static bool processor_little_endian(void)
{
	const uint32_t one = 1;
	uint8_t low = 0;
	memcpy(&low, &one, 1);
	return low == 1;
}

dd_status cdb_db_init(dd_slice_u8 block, const cdb_config* config, cdb_db** out, dd_error* error)
{
	db_plan plan;
	cdb_db* db;
	dd_error opened;
	uint32_t i;
	dd_status s;
	if (config == NULL || out == NULL || !host_valid(&config->host) || config->path.p == NULL || config->path.len == 0)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a store needs a config, a host and a path");
	}
	if (!processor_little_endian())
	{
		return fail_text(error, DD_UNSUPPORTED, "the store runs only on a little-endian processor");
	}
	if (!db_layout(config_pages(config), &plan))
	{
		return fail_text(error, DD_TOO_LARGE, "the cache is larger than a block can hold");
	}
	if (block.p == NULL || block.len < plan.size || ((uintptr_t)block.p & 7u) != 0)
	{
		return fail_text(error, DD_TOO_SMALL, "the block is smaller than cdb_db_size, or not aligned to 8");
	}
	db = (cdb_db*)(void*)block.p;
	memset(db, 0, sizeof *db);
	db->size = plan.size;
	db->host = config->host;
	db->readonly = config->readonly;
	db->crc_hw = cdb_crc32c_hw_present();
	db->cache_capacity = plan.pages;
	db->slots = (cache_slot*)(void*)(block.p + plan.slots_off);
	db->ht = (uint32_t*)(void*)(block.p + plan.ht_off);
	db->ht_mask = plan.ht_size - 1;
	db->flush_keys = (uint64_t*)(void*)(block.p + plan.keys_off);
	db->storage = block.p + plan.storage_off;
	db->scratch = db->storage + (size_t)plan.pages * CDB_PAGE_SIZE;
	db->undo = (undo_page*)(void*)(db->scratch + CDB_PAGE_SIZE);
	db->undo_index = CDB_INVALID_PAGE;
	db->last.page = CDB_INVALID_PAGE;
	for (i = 0; i < plan.pages; ++i)
	{
		cache_slot* slot = &db->slots[i];
		memset(slot, 0, sizeof *slot);
		slot->page_id = CDB_INVALID_PAGE;
		slot->bytes = db->storage + (size_t)i * CDB_PAGE_SIZE;
	}
	for (i = 0; i < plan.ht_size; ++i)
	{
		db->ht[i] = HT_EMPTY;
	}
	memset(db->flush_keys, 0, (size_t)plan.pages * sizeof(uint64_t));

	opened.status = DD_OK;
	opened.text[0] = '\0';
	s = db->host.open(db->host.ctx, config->path, config->readonly ? CDB_OPEN_READ : CDB_OPEN_WRITE, &db->file,
	                  &opened);
	if (s != DD_OK)
	{
		if (opened.status != s || opened.text[0] == '\0')
		{
			return fail_text(error, s, "the file could not be opened");
		}
		if (error != NULL)
		{
			*error = opened;
		}
		return s;
	}
	db->file_open = true;
	if (db->file.reader.size == NULL || db->file.reader.read_at == NULL ||
	    (!db->readonly && db->file.writer.write_at == NULL))
	{
		s = note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0, "the host did not supply the required file operations");
	}
	else
	{
		s = file_lock(db, !db->readonly);
		if (s == DD_OK)
		{
			s = db_load(db);
			file_unlock(db);
		}
	}
	if (s != DD_OK)
	{
		if (error != NULL)
		{
			*error = db->last.error;
			error->status = s;
		}
		db->host.close(db->host.ctx, &db->file);
		db->file_open = false;
		return s;
	}
	*out = db;
	cdb_audit(db, "cdb_db_init");
	return DD_OK;
}

dd_status cdb_db_create(const cdb_config* config, const dd_allocator* alloc, cdb_db** out, dd_error* error)
{
	size_t size = cdb_db_size(config);
	uint8_t* p;
	dd_status s;
	if (alloc == NULL || out == NULL || size == 0)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a store needs a config, an allocator and an output");
	}
	p = (uint8_t*)dd_alloc(alloc, size);
	if (p == NULL)
	{
		return fail_text(error, DD_NO_MEMORY, "the allocator refused the store's block");
	}
	s = cdb_db_init(dd_slice_u8_make(p, size), config, out, error);
	if (s != DD_OK)
	{
		dd_free(alloc, p, size);
	}
	return s;
}

void cdb_db_close(cdb_db* db)
{
	if (db == NULL || !db->file_open)
	{
		return;
	}
	txn_rollback(db);
	db->host.close(db->host.ctx, &db->file);
	db->file_open = false;
}

void cdb_db_destroy(cdb_db* db, const dd_allocator* alloc)
{
	if (db == NULL)
	{
		return;
	}
	cdb_db_close(db);
	dd_free(alloc, db, db->size);
}

uint32_t cdb_version(void)
{
	return CDB_VERSION;
}

uint32_t cdb_format_version(void)
{
	return (uint32_t)(CDB_MAGIC & UINT64_C(0xFF));
}

void cdb_db_last_error(const cdb_db* db, cdb_diagnostic* out)
{
	if (out == NULL)
	{
		return;
	}
	if (db == NULL)
	{
		memset(out, 0, sizeof *out);
		out->page = CDB_INVALID_PAGE;
		(void)fail_text(&out->error, DD_INVALID_ARGUMENT, "no store");
		return;
	}
	*out = db->last;
}

/* ---- Point lookups ------------------------------------------------------------------------------------------ */

/* dir: 0 the exact key, -1 the greatest key not above it, +1 the smallest not below it. */
static dd_status lookup_key(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, int32_t dir, dd_slice_u8 value,
                            cdb_found* out)
{
	uint32_t root_pg = 0;
	uint32_t leaf_pg;
	uint64_t steps = 0;
	descent d;
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = symdir_lookup(db, symbol, &root_pg, false);
	if (s != DD_OK)
	{
		file_unlock(db);
		return s;
	}
	s = descend(db, root_pg, time, seq, &d);
	if (s != DD_OK)
	{
		file_unlock(db);
		return s;
	}
	/* A neighbouring leaf lies wholly on one side of the target, so the same search there lands on its first slot
	   or past its last, as needed. */
	leaf_pg = d.leaf_page;
	s = DD_NOT_FOUND;
	while (leaf_pg != CDB_INVALID_PAGE)
	{
		uint8_t* lb = page_pin(db, leaf_pg);
		bool exact = false;
		uint32_t pos;
		uint32_t hit = UINT32_MAX;
		uint32_t next;
		if (lb == NULL)
		{
			s = pin_failure(db);
			break;
		}
		pos = leaf_find(lb, time, seq, &exact);
		if (dir == 0)
		{
			hit = exact ? pos : UINT32_MAX;
		}
		else if (dir > 0)
		{
			hit = pos < leaf_count(lb) ? pos : UINT32_MAX;
		}
		else
		{
			hit = exact ? pos : (pos > 0 ? pos - 1 : UINT32_MAX);
		}
		if (hit != UINT32_MAX)
		{
			dd_view_u8 v;
			if (!leaf_value(lb, hit, &v))
			{
				s = note(db, DD_MALFORMED, leaf_pg, 0, "a record's value lies outside its leaf");
			}
			else
			{
				leaf_key_at(lb, hit, &out->time, &out->seq);
				out->len = v.len;
				if (v.len > value.len)
				{
					s = DD_TOO_SMALL;
				}
				else
				{
					copy_bytes(value.p, v);
					s = DD_OK;
				}
			}
			page_unpin(db, leaf_pg);
			break;
		}
		next = dir > 0 ? ((const leaf_header*)lb)->next_leaf : ((const leaf_header*)lb)->prev_leaf;
		page_unpin(db, leaf_pg);
		if (dir == 0)
		{
			break;
		}
		if (!chain_step(db, &steps, next))
		{
			s = DD_MALFORMED;
			break;
		}
		leaf_pg = next;
	}
	file_unlock(db);
	return s;
}

dd_status cdb_get(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, dd_slice_u8 value, cdb_found* out,
                  dd_error* error)
{
	if (db == NULL || out == NULL || (value.p == NULL && value.len != 0))
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a lookup needs a store, an output and a buffer");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = lookup_key(db, symbol, time, seq, 0, value, out);
		return finish(db, gen_before, result, error);
	}
}

dd_status cdb_get_le(cdb_db* db, uint64_t symbol, uint64_t time, dd_slice_u8 value, cdb_found* out, dd_error* error)
{
	if (db == NULL || out == NULL || (value.p == NULL && value.len != 0))
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a lookup needs a store, an output and a buffer");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = lookup_key(db, symbol, time, UINT32_MAX, -1, value, out);
		return finish(db, gen_before, result, error);
	}
}

dd_status cdb_get_ge(cdb_db* db, uint64_t symbol, uint64_t time, dd_slice_u8 value, cdb_found* out, dd_error* error)
{
	if (db == NULL || out == NULL || (value.p == NULL && value.len != 0))
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a lookup needs a store, an output and a buffer");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = lookup_key(db, symbol, time, 0, 1, value, out);
		return finish(db, gen_before, result, error);
	}
}

/* ---- Fixed-width symbols ------------------------------------------------------------------------------------ */

static dd_status symbol_define(cdb_db* db, uint64_t symbol, uint32_t record_size)
{
	uint32_t root_pg = 0;
	uint8_t* rb;
	root_page* root;
	dd_status s;
	if (fixed_cap(record_size) < FIXED_MIN_ROWS)
	{
		return note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0, "a record size must be 1 to CDB_MAX_RECORD_SIZE");
	}
	s = write_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = symdir_lookup(db, symbol, &root_pg, true);
	if (s != DD_OK)
	{
		return write_failed(db, s);
	}
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return write_failed(db, pin_failure(db));
	}
	root = (root_page*)rb;
	if (root->record_size == record_size)
	{
		page_unpin(db, root_pg);
	}
	else if (root->record_size != 0 || root->record_count > 0 || root->first_leaf != CDB_INVALID_PAGE)
	{
		/* Declared once: switching silently would let two writers disagree about the size unnoticed. */
		page_unpin(db, root_pg);
		return write_failed(db, note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0,
		                             "the symbol has records, or another record size"));
	}
	else
	{
		root->record_size = record_size;
		page_dirty(db, root_pg);
		page_unpin(db, root_pg);
	}
	return write_done(db, true, "cdb_symbol_define");
}

dd_status cdb_symbol_define(cdb_db* db, uint64_t symbol, uint32_t record_size, dd_error* error)
{
	if (db == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "no store");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = symbol_define(db, symbol, record_size);
		return finish(db, gen_before, result, error);
	}
}

/* Walks a fixed-width symbol's records in [time_lo, time_hi], counting them into *count and, when out is not null,
   copying their payloads there, cap records at most. The caller holds the shared lock. */
static dd_status read_range_walk(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, uint32_t r,
                                 uint8_t* out, size_t cap, size_t* count)
{
	uint32_t leaf = CDB_INVALID_PAGE;
	uint32_t slot = 0;
	uint64_t gen = db->err_gen;
	uint64_t steps = 0;
	size_t total = 0;
	cursor_seek(db, symbol, time_lo, 0, time_hi, &leaf, &slot, NULL, NULL);
	if (db->err_gen != gen)
	{
		/* Positioning stopped at a page it could not read: that is not "no records". */
		return db->last.error.status;
	}
	while (leaf != CDB_INVALID_PAGE)
	{
		uint8_t* lb = page_pin(db, leaf);
		const leaf_header* lh;
		bool exact = false;
		uint32_t end;
		uint32_t next;
		bool last;
		if (lb == NULL)
		{
			return pin_failure(db);
		}
		lh = (const leaf_header*)lb;
		if (lh->record_size != r)
		{
			page_unpin(db, leaf);
			return note(db, DD_MALFORMED, leaf, 0, "a leaf's record size is not its symbol's");
		}
		/* Every seq at time_hi, up to and including UINT32_MAX. */
		end = leaf_find(lb, time_hi, UINT32_MAX, &exact);
		if (exact)
		{
			end += 1;
		}
		last = end < leaf_count(lb);
		if (end > slot)
		{
			uint32_t avail = end - slot;
			if (out != NULL)
			{
				if (avail > cap - total)
				{
					page_unpin(db, leaf);
					return note(db, DD_MALFORMED, leaf, 0, "the range holds more records than were counted");
				}
				memcpy(out + total * r, lb + fixed_vals_off(fixed_cap(r)) + (size_t)slot * r, (size_t)avail * r);
			}
			total += avail;
		}
		next = lh->next_leaf;
		page_unpin(db, leaf);
		if (last)
		{
			break;
		}
		if (!chain_step(db, &steps, next))
		{
			return DD_MALFORMED;
		}
		leaf = next;
		slot = 0;
	}
	*count = total;
	return DD_OK;
}

static dd_status read_range(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, dd_slice_u8 out,
                            size_t* count)
{
	uint32_t root_pg = 0;
	uint32_t r;
	uint8_t* rb;
	size_t total = 0;
	size_t bytes = 0;
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = symdir_lookup(db, symbol, &root_pg, false);
	if (s != DD_OK)
	{
		file_unlock(db);
		return s;
	}
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		file_unlock(db);
		return pin_failure(db);
	}
	r = ((const root_page*)rb)->record_size;
	page_unpin(db, root_pg);
	if (r == 0)
	{
		file_unlock(db);
		return note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0, "the symbol is variable-width");
	}
	/* Count first, under the same lock, so a buffer too small is left untouched. */
	s = read_range_walk(db, symbol, time_lo, time_hi, r, NULL, 0, &total);
	if (s == DD_OK && (!dd_mul_size(total, r, &bytes) || bytes > out.len))
	{
		s = out.len == 0 ? DD_OK : DD_TOO_SMALL;
		if (s == DD_OK)
		{
			bytes = 0;
		}
	}
	if (s == DD_OK && bytes != 0)
	{
		s = read_range_walk(db, symbol, time_lo, time_hi, r, out.p, total, &total);
	}
	file_unlock(db);
	if (s == DD_OK || s == DD_TOO_SMALL)
	{
		*count = total;
	}
	return s;
}

dd_status cdb_read_range(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, dd_slice_u8 out,
                         size_t* count, dd_error* error)
{
	if (db == NULL || count == NULL || time_hi < time_lo || (out.p == NULL && out.len != 0))
	{
		return fail_text(error, DD_INVALID_ARGUMENT,
		                 "a range read needs a store, a count, a buffer and an ordered range");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = read_range(db, symbol, time_lo, time_hi, out, count);
		return finish(db, gen_before, result, error);
	}
}

/* ---- Batches ------------------------------------------------------------------------------------------------ */

enum
{
	BATCH_PUT = 0,
	BATCH_UPSERT = 1,
	BATCH_DEL = 2,
	BATCH_META = 3
};

typedef struct batch_record
{
	uint64_t symbol;
	uint64_t time;
	uint32_t seq;
	uint32_t offset;  /* into the batch's bytes: the value, or a metadata entry's key and then its value */
	uint32_t length;  /* the value's */
	uint32_t index;   /* the order it was added in, which breaks ties */
	uint32_t key_len; /* a metadata entry's */
	uint32_t op;
} batch_record;

_Static_assert(sizeof(batch_record) == 40, "a batch record is 40 bytes");

struct cdb_batch
{
	size_t size;               /* the block's */
	const dd_allocator* alloc; /* where it grows; null: within the block */
	batch_record* records;     /* puts, deletes and metadata, in the order added until a write sorts them */
	size_t count;
	size_t cap;
	size_t metas; /* how many of the records are metadata */
	uint8_t* bytes;
	size_t used;
	size_t bytes_cap;
	batch_record* block_records; /* the block's own arrays, which the batch returns to when freed */
	uint8_t* block_bytes;
	size_t block_cap;
	size_t block_bytes_cap;
};

typedef struct batch_plan
{
	size_t records_off;
	size_t bytes_off;
	size_t size;
	size_t records;
	size_t bytes;
} batch_plan;

static bool batch_layout(const cdb_batch_config* config, batch_plan* out)
{
	size_t at;
	out->records = config != NULL && config->records != 0 ? config->records : 64;
	out->bytes = config != NULL && config->bytes != 0 ? config->bytes : 4096;
	if (!dd_align_size(sizeof(cdb_batch), 8, &at))
	{
		return false;
	}
	out->records_off = at;
	if (!plan_part(&at, out->records, sizeof(batch_record)))
	{
		return false;
	}
	out->bytes_off = at;
	if (!plan_part(&at, out->bytes, 1))
	{
		return false;
	}
	out->size = at;
	return true;
}

size_t cdb_batch_size(const cdb_batch_config* config)
{
	batch_plan plan;
	return batch_layout(config, &plan) ? plan.size : 0;
}

dd_status cdb_batch_init(dd_slice_u8 block, const cdb_batch_config* config, cdb_batch** out)
{
	batch_plan plan;
	cdb_batch* b;
	if (out == NULL || !batch_layout(config, &plan))
	{
		return DD_INVALID_ARGUMENT;
	}
	if (block.p == NULL || block.len < plan.size || ((uintptr_t)block.p & 7u) != 0)
	{
		return DD_TOO_SMALL;
	}
	b = (cdb_batch*)(void*)block.p;
	memset(b, 0, sizeof *b);
	b->size = plan.size;
	b->alloc = config != NULL ? config->alloc : NULL;
	b->block_records = (batch_record*)(void*)(block.p + plan.records_off);
	b->block_bytes = block.p + plan.bytes_off;
	b->block_cap = plan.records;
	b->block_bytes_cap = plan.bytes;
	b->records = b->block_records;
	b->cap = b->block_cap;
	b->bytes = b->block_bytes;
	b->bytes_cap = b->block_bytes_cap;
	*out = b;
	return DD_OK;
}

dd_status cdb_batch_create(const cdb_batch_config* config, const dd_allocator* alloc, cdb_batch** out)
{
	size_t size = cdb_batch_size(config);
	uint8_t* p;
	dd_status s;
	if (alloc == NULL || out == NULL || size == 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	p = (uint8_t*)dd_alloc(alloc, size);
	if (p == NULL)
	{
		return DD_NO_MEMORY;
	}
	s = cdb_batch_init(dd_slice_u8_make(p, size), config, out);
	if (s != DD_OK)
	{
		dd_free(alloc, p, size);
	}
	return s;
}

void cdb_batch_clear(cdb_batch* batch)
{
	if (batch == NULL)
	{
		return;
	}
	batch->count = 0;
	batch->metas = 0;
	batch->used = 0;
}

void cdb_batch_free(cdb_batch* batch)
{
	if (batch == NULL)
	{
		return;
	}
	if (batch->records != batch->block_records)
	{
		dd_free(batch->alloc, batch->records, batch->cap * sizeof(batch_record));
		batch->records = batch->block_records;
		batch->cap = batch->block_cap;
	}
	if (batch->bytes != batch->block_bytes)
	{
		dd_free(batch->alloc, batch->bytes, batch->bytes_cap);
		batch->bytes = batch->block_bytes;
		batch->bytes_cap = batch->block_bytes_cap;
	}
	cdb_batch_clear(batch);
}

void cdb_batch_destroy(cdb_batch* batch, const dd_allocator* alloc)
{
	if (batch == NULL)
	{
		return;
	}
	cdb_batch_free(batch);
	dd_free(alloc, batch, batch->size);
}

size_t cdb_batch_count(const cdb_batch* batch)
{
	return batch != NULL ? batch->count - batch->metas : 0;
}

/* The next capacity for an array that needs need: twice what it has, or need. False when that does not fit. */
static bool batch_next_cap(size_t cap, size_t need, size_t* out)
{
	size_t next;
	if (!dd_mul_size(cap, 2, &next))
	{
		return false;
	}
	*out = next > need ? next : need;
	return true;
}

static dd_status batch_reserve_records(cdb_batch* b, size_t need)
{
	size_t cap;
	size_t bytes;
	batch_record* p;
	if (need <= b->cap)
	{
		return DD_OK;
	}
	if (b->alloc == NULL)
	{
		return DD_LIMIT;
	}
	if (!batch_next_cap(b->cap, need, &cap) || !dd_mul_size(cap, sizeof(batch_record), &bytes))
	{
		return DD_TOO_LARGE;
	}
	p = (batch_record*)dd_alloc(b->alloc, bytes);
	if (p == NULL)
	{
		return DD_NO_MEMORY;
	}
	if (b->count != 0)
	{
		memcpy(p, b->records, b->count * sizeof(batch_record));
	}
	if (b->records != b->block_records)
	{
		dd_free(b->alloc, b->records, b->cap * sizeof(batch_record));
	}
	b->records = p;
	b->cap = cap;
	return DD_OK;
}

static dd_status batch_reserve_bytes(cdb_batch* b, size_t need)
{
	size_t cap;
	uint8_t* p;
	if (need <= b->bytes_cap)
	{
		return DD_OK;
	}
	if (b->alloc == NULL)
	{
		return DD_LIMIT;
	}
	if (!batch_next_cap(b->bytes_cap, need, &cap))
	{
		return DD_TOO_LARGE;
	}
	p = (uint8_t*)dd_alloc(b->alloc, cap);
	if (p == NULL)
	{
		return DD_NO_MEMORY;
	}
	if (b->used != 0)
	{
		memcpy(p, b->bytes, b->used);
	}
	if (b->bytes != b->block_bytes)
	{
		dd_free(b->alloc, b->bytes, b->bytes_cap);
	}
	b->bytes = p;
	b->bytes_cap = cap;
	return DD_OK;
}

static dd_status batch_append(cdb_batch* b, uint32_t op, uint64_t symbol, uint64_t time, uint32_t seq, dd_string key,
                              dd_view_u8 value)
{
	size_t need;
	size_t total;
	batch_record* e;
	dd_status s;
	if ((value.p == NULL && value.len != 0) || (key.p == NULL && key.len != 0))
	{
		return DD_INVALID_ARGUMENT;
	}
	if (!dd_add_size(key.len, value.len, &total) || !dd_add_size(b->used, total, &need) || need > UINT32_MAX ||
	    b->count >= UINT32_MAX)
	{
		return DD_LIMIT;
	}
	s = batch_reserve_records(b, b->count + 1);
	if (s == DD_OK)
	{
		s = batch_reserve_bytes(b, need);
	}
	if (s != DD_OK)
	{
		return s;
	}
	e = &b->records[b->count];
	e->symbol = symbol;
	e->time = time;
	e->seq = seq;
	e->offset = (uint32_t)b->used;
	e->length = (uint32_t)value.len;
	e->index = (uint32_t)b->count;
	e->key_len = (uint32_t)key.len;
	e->op = op;
	copy_bytes(b->bytes + b->used, dd_string_bytes(key));
	copy_bytes(b->bytes + b->used + key.len, value);
	b->used = need;
	b->count += 1;
	if (op == BATCH_META)
	{
		b->metas += 1;
	}
	return DD_OK;
}

dd_status cdb_batch_put(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, dd_view_u8 value,
                        uint32_t flags)
{
	if (batch == NULL || value.len > CDB_MAX_VALUE || (flags & ~(uint32_t)CDB_PUT_OVERWRITE) != 0)
	{
		return DD_INVALID_ARGUMENT;
	}
	return batch_append(batch, (flags & CDB_PUT_OVERWRITE) != 0 ? (uint32_t)BATCH_UPSERT : (uint32_t)BATCH_PUT, symbol,
	                    time, seq, dd_string_make(NULL, 0), value);
}

dd_status cdb_batch_del(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq)
{
	if (batch == NULL)
	{
		return DD_INVALID_ARGUMENT;
	}
	return batch_append(batch, BATCH_DEL, symbol, time, seq, dd_string_make(NULL, 0), dd_view_u8_make(NULL, 0));
}

dd_status cdb_batch_put_meta(cdb_batch* batch, dd_string key, dd_view_u8 value)
{
	if (batch == NULL || key.len == 0 || key.len > CDB_MAX_META_KEY || value.len > CDB_META_CAPACITY)
	{
		return DD_INVALID_ARGUMENT;
	}
	return batch_append(batch, BATCH_META, 0, 0, 0, key, value);
}

/* The write's order: data by (symbol, time, seq), then metadata; ties by the order added. */
static bool batch_before(const batch_record* a, const batch_record* b)
{
	bool am = a->op == BATCH_META;
	bool bm = b->op == BATCH_META;
	if (am != bm)
	{
		return bm;
	}
	if (!am)
	{
		int32_t k;
		if (a->symbol != b->symbol)
		{
			return a->symbol < b->symbol;
		}
		k = key_cmp(a->time, a->seq, b->time, b->seq);
		if (k != 0)
		{
			return k < 0;
		}
	}
	return a->index < b->index;
}

static void batch_sift(batch_record* r, size_t root, size_t end)
{
	for (;;)
	{
		size_t child = 2 * root + 1;
		size_t best = root;
		batch_record t;
		if (child < end && batch_before(&r[best], &r[child]))
		{
			best = child;
		}
		if (child + 1 < end && batch_before(&r[best], &r[child + 1]))
		{
			best = child + 1;
		}
		if (best == root)
		{
			return;
		}
		t = r[root];
		r[root] = r[best];
		r[best] = t;
		root = best;
	}
}

/* Heapsort, in place: the order is total, since every record has its own index. */
static void batch_sort(batch_record* r, size_t n)
{
	size_t i;
	if (n < 2)
	{
		return;
	}
	for (i = n / 2; i > 0; --i)
	{
		batch_sift(r, i - 1, n);
	}
	for (i = n - 1; i > 0; --i)
	{
		batch_record t = r[0];
		r[0] = r[i];
		r[i] = t;
		batch_sift(r, 0, i);
	}
}

/* ---- User metadata, in the meta page: [u16 klen][u16 vlen][key][value]... ------------------------------------ */

static uint32_t meta_len(const meta_page* m)
{
	return min_u32(m->user_meta_len, CDB_META_CAPACITY);
}

/* Where key's entry starts in the user metadata, and its length; UINT32_MAX when it has none. */
static uint32_t meta_kv_locate(const meta_page* m, dd_string key, uint32_t* entry_len)
{
	uint32_t len = meta_len(m);
	uint32_t o = 0;
	while (len - o >= 4)
	{
		uint32_t kl = get_u16(m->user_meta + o);
		uint32_t vl = get_u16(m->user_meta + o + 2);
		uint32_t entry = 4u + kl + vl;
		if (entry > len - o)
		{
			break;
		}
		if (kl == key.len && key.len != 0 && memcmp(m->user_meta + o + 4, key.p, key.len) == 0)
		{
			*entry_len = entry;
			return o;
		}
		o += entry;
	}
	return UINT32_MAX;
}

static dd_status meta_kv_set(cdb_db* db, meta_page* m, dd_string key, dd_view_u8 value)
{
	uint32_t entry_len = 0;
	uint32_t at;
	uint32_t need;
	uint8_t* p;
	if (m->user_meta_len > CDB_META_CAPACITY)
	{
		return note(db, DD_MALFORMED, CDB_INVALID_PAGE, 0, "the meta page's user metadata overruns it");
	}
	at = meta_kv_locate(m, key, &entry_len);
	if (at != UINT32_MAX)
	{
		memmove(m->user_meta + at, m->user_meta + at + entry_len, m->user_meta_len - at - entry_len);
		m->user_meta_len -= entry_len;
	}
	if (value.len == 0)
	{
		return DD_OK; /* erased */
	}
	need = 4u + (uint32_t)key.len + (uint32_t)value.len;
	if (need > CDB_META_CAPACITY - m->user_meta_len)
	{
		return note(db, DD_LIMIT, CDB_INVALID_PAGE, 0, "the user metadata would exceed CDB_META_CAPACITY");
	}
	p = m->user_meta + m->user_meta_len;
	put_u16(p, (uint16_t)key.len);
	put_u16(p + 2, (uint16_t)value.len);
	copy_bytes(p + 4, dd_string_bytes(key));
	copy_bytes(p + 4 + key.len, value);
	m->user_meta_len += need;
	return DD_OK;
}

static dd_status get_meta(cdb_db* db, dd_string key, dd_slice_u8 value, size_t* len)
{
	const meta_page* m;
	uint32_t entry_len = 0;
	uint32_t at;
	uint32_t kl;
	uint32_t vl;
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	m = meta_active(db);
	at = meta_kv_locate(m, key, &entry_len);
	if (at == UINT32_MAX)
	{
		file_unlock(db);
		return DD_NOT_FOUND;
	}
	kl = get_u16(m->user_meta + at);
	vl = get_u16(m->user_meta + at + 2);
	*len = vl;
	if (vl > value.len)
	{
		s = DD_TOO_SMALL;
	}
	else
	{
		copy_bytes(value.p, dd_view_u8_make(m->user_meta + at + 4 + kl, vl));
	}
	file_unlock(db);
	return s;
}

dd_status cdb_get_meta(cdb_db* db, dd_string key, dd_slice_u8 value, size_t* len, dd_error* error)
{
	if (db == NULL || len == NULL || key.len == 0 || key.p == NULL || (value.p == NULL && value.len != 0))
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a metadata read needs a store, a key, a buffer and a length");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = get_meta(db, key, value, len);
		return finish(db, gen_before, result, error);
	}
}

static dd_status batch_write(cdb_db* db, cdb_batch* b, uint32_t flags)
{
	bool sync = (flags & CDB_WRITE_NOSYNC) == 0;
	bool have_symbol = false;
	uint64_t symbol = 0;
	uint32_t root_pg = CDB_INVALID_PAGE;
	size_t i;
	dd_status s;
	if (b->count == 0)
	{
		return DD_OK;
	}
	s = write_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	/* Grouped by symbol, so the directory is searched once a symbol; ties apply in the order they were added. */
	batch_sort(b->records, b->count);
	for (i = 0; i < b->count; ++i)
	{
		const batch_record* e = &b->records[i];
		dd_view_u8 value;
		if (e->op == BATCH_META)
		{
			s = meta_kv_set(db, meta_active(db), dd_string_make(b->bytes + e->offset, e->key_len),
			                dd_view_u8_make(b->bytes + e->offset + e->key_len, e->length));
			if (s != DD_OK)
			{
				return write_failed(db, s);
			}
			continue;
		}
		if (!have_symbol || e->symbol != symbol)
		{
			s = symdir_lookup(db, e->symbol, &root_pg, false);
			if (s == DD_NOT_FOUND)
			{
				root_pg = CDB_INVALID_PAGE;
			}
			else if (s != DD_OK)
			{
				return write_failed(db, s);
			}
			symbol = e->symbol;
			have_symbol = true;
		}
		if (root_pg == CDB_INVALID_PAGE)
		{
			if (e->op == BATCH_DEL)
			{
				continue; /* nothing to remove */
			}
			s = symdir_lookup(db, e->symbol, &root_pg, true);
			if (s != DD_OK)
			{
				return write_failed(db, s);
			}
		}
		value = dd_view_u8_make(b->bytes + e->offset, e->length);
		if (e->op == BATCH_DEL)
		{
			s = symbol_delete(db, root_pg, e->time, e->seq);
			if (s == DD_NOT_FOUND)
			{
				s = DD_OK;
			}
		}
		else
		{
			bool replaced = false;
			s = symbol_insert(db, root_pg, e->time, e->seq, value, e->op == BATCH_UPSERT, &replaced);
		}
		if (s != DD_OK)
		{
			return write_failed(db, s);
		}
	}
	return write_done(db, sync, "cdb_write");
}

dd_status cdb_write(cdb_db* db, cdb_batch* batch, uint32_t flags, dd_error* error)
{
	if (db == NULL || batch == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a write needs a store and a batch");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = batch_write(db, batch, flags);
		return finish(db, gen_before, result, error);
	}
}

dd_status cdb_sync(cdb_db* db, dd_error* error)
{
	if (db == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "no store");
	}
	if (db->readonly)
	{
		return DD_OK;
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = file_lock(db, true);
		if (result == DD_OK)
		{
			result = io_fsync(db);
			file_unlock(db);
		}
		return finish(db, gen_before, result, error);
	}
}

/* ---- Scans -------------------------------------------------------------------------------------------------- */

/* Records are copied out of the leaves a chunk at a time. In non-blocking mode the shared lock is dropped between
   chunks, so a writer waits for one chunk rather than the whole scan; whenever the commit counter has moved, the
   cursor descends again from just past the last key it gave. */

typedef struct iter_sub /* a cursor of a merged scan */
{
	uint64_t symbol;
	uint64_t key_time; /* the key at (leaf, slot) */
	uint64_t hops;     /* the leaves stepped to since the cursor was placed: a chain that loops is cut off */
	uint32_t leaf;     /* CDB_INVALID_PAGE: finished */
	uint32_t slot;
	uint32_t key_seq;
	uint32_t pad;
} iter_sub;

struct cdb_iter
{
	size_t size; /* the block's */
	cdb_db* db;
	uint64_t symbol;
	uint64_t time_lo;
	uint64_t time_hi;
	uint8_t* buf; /* ITER_CHUNK_CAP: packed records */
	size_t buf_len;
	size_t buf_pos;
	iter_sub* subs;
	uint32_t* heap; /* indices into subs: a min-heap on their keys */
	uint32_t sub_count;
	uint32_t heap_len;
	uint32_t cur_leaf; /* a single scan's cursor; CDB_INVALID_PAGE when the walk is finished */
	uint32_t cur_slot;
	uint64_t hops;      /* the leaves that cursor has stepped to since it was placed: a chain that loops is cut off */
	uint64_t last_time; /* the last key given, once started */
	uint64_t last_symbol;
	uint64_t seen_txn;
	uint64_t anchor_time; /* where a walk that has given nothing since it was started or sought resumes */
	uint32_t anchor_seq;
	uint32_t last_seq;
	uint32_t last_copies; /* records given with the last key and symbol: a symbol listed twice yields two */
	bool locked;          /* the shared lock is held for the iterator's life */
	bool nonblocking;
	bool reverse;
	bool multi;
	bool exhausted;
	bool started;
	cdb_diagnostic status; /* why the walk ended early; DD_OK otherwise */
};

typedef struct iter_plan
{
	size_t buf_off;
	size_t subs_off;
	size_t heap_off;
	size_t size;
	size_t subs;
} iter_plan;

static bool iter_layout(const cdb_scan* scan, iter_plan* out)
{
	size_t at;
	out->subs = (scan->flags & CDB_SCAN_MERGE) != 0 ? scan->symbols.len : 0;
	if (!dd_align_size(sizeof(cdb_iter), 8, &at))
	{
		return false;
	}
	out->buf_off = at;
	if (!plan_part(&at, ITER_CHUNK_CAP, 1))
	{
		return false;
	}
	out->subs_off = at;
	if (!plan_part(&at, out->subs, sizeof(iter_sub)))
	{
		return false;
	}
	out->heap_off = at;
	if (!plan_part(&at, out->subs, sizeof(uint32_t)))
	{
		return false;
	}
	out->size = at;
	return true;
}

size_t cdb_iter_size(const cdb_scan* scan)
{
	iter_plan plan;
	return scan != NULL && iter_layout(scan, &plan) ? plan.size : 0;
}

/* Ends the walk early with the failure the store recorded last. */
static void iter_fail(cdb_iter* it, dd_status status)
{
	if (it->status.error.status == DD_OK)
	{
		it->status = it->db->last;
		it->status.error.status = status;
	}
	it->exhausted = true;
}

/* The positioning and filling helpers stop at a page they cannot read, which would look like the end of the range:
   a short scan of a damaged file reported as complete. When the store recorded a failure since gen, the walk ends
   with it. */
static void iter_note(cdb_iter* it, uint64_t gen)
{
	const cdb_db* db = it->db;
	if (db->err_gen != gen)
	{
		iter_fail(it, db->last.error.status != DD_OK ? db->last.error.status : DD_IO);
	}
}

/* The near end of a single-symbol walk, where it starts: (time_lo, 0) going forward, and (time_hi, UINT32_MAX) in
   reverse. */
static void iter_edge(const cdb_iter* it, uint64_t* time, uint32_t* seq)
{
	*time = it->reverse ? it->time_hi : it->time_lo;
	*seq = it->reverse ? UINT32_MAX : 0;
}

/* A target lying before the walk's start, in its direction, is moved to that start, so no walk begins outside
   [time_lo, time_hi]. A target past the far end is left as it is: positioning there finds nothing. */
static void iter_clamp(const cdb_iter* it, uint64_t* time, uint32_t* seq)
{
	uint64_t edge_time;
	uint32_t edge_seq;
	int32_t order;
	iter_edge(it, &edge_time, &edge_seq);
	order = key_cmp(*time, *seq, edge_time, edge_seq);
	if (it->reverse ? order > 0 : order < 0)
	{
		*time = edge_time;
		*seq = edge_seq;
	}
}

/* Positions a single-symbol walk at (time, seq), clamped to its start, in its direction. The caller holds the shared
   lock. */
static void iter_place(cdb_iter* it, uint64_t time, uint32_t seq)
{
	it->hops = 0;
	iter_clamp(it, &time, &seq);
	if (it->reverse)
	{
		cursor_seek_rev(it->db, it->symbol, time, seq, it->time_lo, &it->cur_leaf, &it->cur_slot);
	}
	else
	{
		cursor_seek(it->db, it->symbol, time, seq, it->time_hi, &it->cur_leaf, &it->cur_slot, NULL, NULL);
	}
}

/* Appends record idx of a leaf to the chunk; false, with the cause recorded, when idx is not one of the leaf's records
   or its value lies outside the leaf. */
static bool chunk_append(cdb_iter* it, uint64_t symbol, const uint8_t* leaf, uint32_t leaf_pg, uint32_t idx)
{
	uint64_t t;
	uint32_t s;
	dd_view_u8 v;
	uint8_t* p;
	if (!leaf_value(leaf, idx, &v))
	{
		(void)note(it->db, DD_MALFORMED, leaf_pg, 0, "a record's value lies outside its leaf");
		return false;
	}
	leaf_key_at(leaf, idx, &t, &s);
	CDB_CHECK(it->buf_len + ITER_REC_HDR + v.len <= ITER_CHUNK_CAP);
	p = it->buf + it->buf_len;
	put_u64(p, symbol);
	put_u64(p + 8, t);
	put_u32(p + 16, s);
	put_u32(p + 20, (uint32_t)v.len);
	copy_bytes(p + ITER_REC_HDR, v);
	it->buf_len += ITER_REC_HDR + v.len;
	return true;
}

static bool chunk_full(const cdb_iter* it, uint32_t count)
{
	return count >= ITER_CHUNK_RECS || it->buf_len >= ITER_CHUNK_BYTES;
}

/* Copies the next chunk of in-range records, newest first. The caller holds the shared lock. True if anything was
   copied. */
static bool iter_fill_rev(cdb_iter* it)
{
	cdb_db* db = it->db;
	uint32_t count = 0;
	it->buf_len = 0;
	it->buf_pos = 0;
	while (it->cur_leaf != CDB_INVALID_PAGE && !chunk_full(it, count))
	{
		uint32_t leaf_pg = it->cur_leaf;
		uint8_t* lb = page_pin(db, leaf_pg);
		uint32_t records;
		uint32_t prev;
		bool past_end = false;
		bool leaf_done = false;
		if (lb == NULL)
		{
			it->cur_leaf = CDB_INVALID_PAGE;
			break;
		}
		records = leaf_count(lb);
		prev = ((const leaf_header*)lb)->prev_leaf;
		if (it->cur_slot >= records)
		{
			it->cur_slot = records != 0 ? records - 1 : 0;
		}
		for (;;)
		{
			uint64_t t;
			uint32_t s;
			if (records == 0)
			{
				leaf_done = true;
				break;
			}
			leaf_key_at(lb, it->cur_slot, &t, &s);
			if (t < it->time_lo || !chunk_append(it, it->symbol, lb, leaf_pg, it->cur_slot))
			{
				past_end = true;
				break;
			}
			count += 1;
			if (it->cur_slot == 0)
			{
				leaf_done = true;
				break;
			}
			it->cur_slot -= 1;
			if (chunk_full(it, count))
			{
				break;
			}
		}
		page_unpin(db, leaf_pg);
		if (past_end)
		{
			it->cur_leaf = CDB_INVALID_PAGE;
			break;
		}
		if (!leaf_done)
		{
			break; /* the chunk filled mid-leaf */
		}
		it->cur_leaf = chain_step(db, &it->hops, prev) ? prev : CDB_INVALID_PAGE;
		it->cur_slot = UINT32_MAX;
	}
	if (it->cur_leaf == CDB_INVALID_PAGE)
	{
		it->exhausted = true;
	}
	return it->buf_len > 0;
}

static bool iter_fill(cdb_iter* it)
{
	cdb_db* db = it->db;
	uint32_t count = 0;
	it->buf_len = 0;
	it->buf_pos = 0;
	while (it->cur_leaf != CDB_INVALID_PAGE && !chunk_full(it, count))
	{
		uint32_t leaf_pg = it->cur_leaf;
		uint8_t* lb = page_pin(db, leaf_pg);
		uint32_t records;
		uint32_t next;
		bool past_end = false;
		if (lb == NULL)
		{
			it->cur_leaf = CDB_INVALID_PAGE;
			break;
		}
		records = leaf_count(lb);
		next = ((const leaf_header*)lb)->next_leaf;
		while (it->cur_slot < records)
		{
			uint64_t t;
			uint32_t s;
			leaf_key_at(lb, it->cur_slot, &t, &s);
			if (t > it->time_hi || !chunk_append(it, it->symbol, lb, leaf_pg, it->cur_slot))
			{
				past_end = true;
				break;
			}
			count += 1;
			it->cur_slot += 1;
			if (chunk_full(it, count))
			{
				break;
			}
		}
		page_unpin(db, leaf_pg);
		if (past_end)
		{
			it->cur_leaf = CDB_INVALID_PAGE;
			break;
		}
		if (it->cur_slot < records)
		{
			break; /* the chunk filled mid-leaf */
		}
		it->cur_leaf = chain_step(db, &it->hops, next) ? next : CDB_INVALID_PAGE;
		it->cur_slot = 0;
	}
	if (it->cur_leaf == CDB_INVALID_PAGE)
	{
		it->exhausted = true;
	}
	return it->buf_len > 0;
}

/* ---- Merged scans ------------------------------------------------------------------------------------------- */

static int32_t sub_cmp(const iter_sub* a, const iter_sub* b)
{
	int32_t k = key_cmp(a->key_time, a->key_seq, b->key_time, b->key_seq);
	if (k != 0)
	{
		return k;
	}
	if (a->symbol != b->symbol)
	{
		return a->symbol < b->symbol ? -1 : 1;
	}
	return 0;
}

static void heap_sift_down(cdb_iter* it, uint32_t i)
{
	for (;;)
	{
		uint32_t l = 2 * i + 1;
		uint32_t r = l + 1;
		uint32_t m = i;
		uint32_t t;
		if (l < it->heap_len && sub_cmp(&it->subs[it->heap[l]], &it->subs[it->heap[m]]) < 0)
		{
			m = l;
		}
		if (r < it->heap_len && sub_cmp(&it->subs[it->heap[r]], &it->subs[it->heap[m]]) < 0)
		{
			m = r;
		}
		if (m == i)
		{
			return;
		}
		t = it->heap[i];
		it->heap[i] = it->heap[m];
		it->heap[m] = t;
		i = m;
	}
}

static void heap_pop(cdb_iter* it)
{
	it->heap_len -= 1;
	if (it->heap_len > 0)
	{
		it->heap[0] = it->heap[it->heap_len];
		heap_sift_down(it, 0);
	}
}

/* Moves a cursor to the next in-range record, or exhausts it. False only on a page failure. */
static bool sub_settle(cdb_iter* it, iter_sub* s)
{
	cdb_db* db = it->db;
	while (s->leaf != CDB_INVALID_PAGE)
	{
		uint32_t pinned = s->leaf;
		uint8_t* lb = page_pin(db, pinned);
		uint32_t next;
		if (lb == NULL)
		{
			return false;
		}
		if (s->slot < leaf_count(lb))
		{
			uint64_t kt;
			uint32_t ks;
			leaf_key_at(lb, s->slot, &kt, &ks);
			if (kt > it->time_hi)
			{
				s->leaf = CDB_INVALID_PAGE;
			}
			else
			{
				s->key_time = kt;
				s->key_seq = ks;
			}
			page_unpin(db, pinned);
			return true;
		}
		next = ((const leaf_header*)lb)->next_leaf;
		page_unpin(db, pinned);
		if (!chain_step(db, &s->hops, next))
		{
			return false;
		}
		s->leaf = next;
		s->slot = 0;
	}
	return true;
}

/* Seeks every cursor to the first record at or after (time, seq) and rebuilds the heap. With skip_ties, the records at
   exactly (time, seq) that were given already are dropped: every symbol below after_symbol, and of after_symbol itself
   the first given copies, since a symbol listed twice yields two. Several symbols at one timestamp is the normal case.
   The caller holds the shared lock. */
static void multi_reposition(cdb_iter* it, uint64_t time, uint32_t seq, bool skip_ties, uint64_t after_symbol,
                             uint32_t given)
{
	uint64_t gen = it->db->err_gen;
	uint32_t i;
	it->heap_len = 0;
	for (i = 0; i < it->sub_count; ++i)
	{
		iter_sub* s = &it->subs[i];
		cursor_seek(it->db, s->symbol, time, seq, it->time_hi, &s->leaf, &s->slot, &s->key_time, &s->key_seq);
		if (it->db->err_gen != gen)
		{
			return;
		}
		s->hops = 0;
		if (s->leaf != CDB_INVALID_PAGE && skip_ties && s->key_time == time && s->key_seq == seq)
		{
			bool skip = s->symbol < after_symbol;
			if (s->symbol == after_symbol && given > 0)
			{
				given -= 1;
				skip = true;
			}
			if (skip)
			{
				s->slot += 1;
				if (!sub_settle(it, s))
				{
					return;
				}
			}
		}
		if (s->leaf != CDB_INVALID_PAGE)
		{
			it->heap[it->heap_len] = i;
			it->heap_len += 1;
		}
	}
	for (i = it->heap_len / 2; i > 0; --i)
	{
		heap_sift_down(it, i - 1);
	}
}

static bool iter_fill_multi(cdb_iter* it)
{
	cdb_db* db = it->db;
	uint32_t count = 0;
	it->buf_len = 0;
	it->buf_pos = 0;
	while (it->heap_len > 0 && !chunk_full(it, count))
	{
		iter_sub* s = &it->subs[it->heap[0]];
		uint32_t pinned = s->leaf;
		uint8_t* lb = page_pin(db, pinned);
		uint32_t records;
		uint32_t next;
		bool settled = false;
		if (lb == NULL)
		{
			break;
		}
		records = leaf_count(lb);
		next = ((const leaf_header*)lb)->next_leaf;
		if (!chunk_append(it, s->symbol, lb, pinned, s->slot))
		{
			page_unpin(db, pinned);
			it->heap_len = 0;
			break;
		}
		count += 1;
		s->slot += 1;
		/* Staying in the same leaf is the common case, and needs no second pin. */
		if (s->slot < records)
		{
			uint64_t kt;
			uint32_t ks;
			leaf_key_at(lb, s->slot, &kt, &ks);
			if (kt > it->time_hi)
			{
				s->leaf = CDB_INVALID_PAGE;
			}
			else
			{
				s->key_time = kt;
				s->key_seq = ks;
			}
			settled = true;
		}
		page_unpin(db, pinned);
		if (!settled)
		{
			if (!chain_step(db, &s->hops, next))
			{
				break;
			}
			s->leaf = next;
			s->slot = 0;
			if (!sub_settle(it, s))
			{
				break;
			}
		}
		if (s->leaf == CDB_INVALID_PAGE)
		{
			heap_pop(it);
		}
		else
		{
			heap_sift_down(it, 0);
		}
	}
	if (it->heap_len == 0)
	{
		it->exhausted = true;
	}
	return it->buf_len > 0;
}

static bool iter_fill_any(cdb_iter* it)
{
	if (it->multi)
	{
		return iter_fill_multi(it);
	}
	return it->reverse ? iter_fill_rev(it) : iter_fill(it);
}

/* One key past the last one given, in the iterator's direction; false when the key space ends there. A walk that has
   given nothing resumes at its anchor. */
static bool iter_resume_key(const cdb_iter* it, uint64_t* t, uint32_t* s)
{
	if (!it->started)
	{
		*t = it->anchor_time;
		*s = it->anchor_seq;
		return true;
	}
	*t = it->last_time;
	*s = it->last_seq;
	if (it->reverse)
	{
		if (*s == 0)
		{
			if (*t == 0)
			{
				return false;
			}
			*t -= 1;
			*s = UINT32_MAX;
		}
		else
		{
			*s -= 1;
		}
	}
	else if (*s == UINT32_MAX)
	{
		if (*t == UINT64_MAX)
		{
			return false;
		}
		*t += 1;
		*s = 0;
	}
	else
	{
		*s += 1;
	}
	return true;
}

static bool iter_refill(cdb_iter* it)
{
	cdb_db* db = it->db;
	uint64_t gen = db->err_gen;
	uint64_t txn;
	bool got;
	dd_status s;
	if (it->exhausted)
	{
		return false;
	}
	if (!it->nonblocking)
	{
		got = iter_fill_any(it);
		iter_note(it, gen);
		return got;
	}
	s = read_begin(db);
	if (s != DD_OK)
	{
		iter_fail(it, s);
		return false;
	}
	txn = meta_active(db)->txn_id;
	if (txn != it->seen_txn)
	{
		/* Leaves may have split, gone or moved: descend again from just past the last key given. */
		it->seen_txn = txn;
		if (it->multi)
		{
			if (it->started)
			{
				multi_reposition(it, it->last_time, it->last_seq, true, it->last_symbol, it->last_copies);
			}
			else
			{
				multi_reposition(it, it->anchor_time, it->anchor_seq, false, 0, 0);
			}
		}
		else
		{
			uint64_t rt;
			uint32_t rs;
			if (!iter_resume_key(it, &rt, &rs))
			{
				file_unlock(db);
				it->exhausted = true;
				return false;
			}
			iter_place(it, rt, rs);
		}
	}
	got = db->err_gen == gen && iter_fill_any(it);
	file_unlock(db);
	iter_note(it, gen);
	return got;
}

/* Refuses a scan, recording why for the caller and cdb_db_last_error. */
static dd_status scan_refused(cdb_db* db, const char* why)
{
	return note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0, why);
}

static dd_status iter_start(dd_slice_u8 block, cdb_db* db, const cdb_scan* scan, cdb_iter** out)
{
	iter_plan plan;
	cdb_iter* it;
	uint64_t gen;
	uint32_t i;
	dd_status s;
	bool merge = (scan->flags & CDB_SCAN_MERGE) != 0;
	if (scan->time_hi < scan->time_lo)
	{
		return scan_refused(db, "the scan's range is reversed (time_lo > time_hi)");
	}
	if (scan->symbols.p == NULL && scan->symbols.len != 0)
	{
		return scan_refused(db, "the scan's symbol list is null");
	}
	if (!merge && scan->symbols.len != 1)
	{
		return scan_refused(db, "a scan without CDB_SCAN_MERGE lists one symbol");
	}
	if (merge && (scan->flags & CDB_SCAN_REVERSE) != 0)
	{
		return scan_refused(db, "a merged scan cannot run in reverse");
	}
	if (scan->symbols.len > UINT32_MAX)
	{
		return scan_refused(db, "too many symbols for one scan");
	}
	if (!iter_layout(scan, &plan))
	{
		return note(db, DD_TOO_LARGE, CDB_INVALID_PAGE, 0, "the scan is larger than a block can hold");
	}
	if (block.p == NULL || block.len < plan.size || ((uintptr_t)block.p & 7u) != 0)
	{
		return note(db, DD_TOO_SMALL, CDB_INVALID_PAGE, 0, "the block is smaller than cdb_iter_size, or not aligned");
	}
	it = (cdb_iter*)(void*)block.p;
	memset(it, 0, sizeof *it);
	it->size = plan.size;
	it->db = db;
	it->time_lo = scan->time_lo;
	it->time_hi = scan->time_hi;
	it->buf = block.p + plan.buf_off;
	it->subs = (iter_sub*)(void*)(block.p + plan.subs_off);
	it->heap = (uint32_t*)(void*)(block.p + plan.heap_off);
	it->cur_leaf = CDB_INVALID_PAGE;
	it->nonblocking = (scan->flags & CDB_SCAN_NONBLOCKING) != 0;
	it->reverse = (scan->flags & CDB_SCAN_REVERSE) != 0;
	it->multi = merge;
	iter_edge(it, &it->anchor_time, &it->anchor_seq);
	it->status.page = CDB_INVALID_PAGE;
	if (merge)
	{
		it->sub_count = (uint32_t)scan->symbols.len;
		for (i = 0; i < it->sub_count; ++i)
		{
			memset(&it->subs[i], 0, sizeof it->subs[i]);
			it->subs[i].symbol = scan->symbols.p[i];
			it->subs[i].leaf = CDB_INVALID_PAGE;
		}
		it->exhausted = it->sub_count == 0;
	}
	else
	{
		it->symbol = scan->symbols.p[0];
	}
	s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	it->seen_txn = meta_active(db)->txn_id;
	gen = db->err_gen;
	if (merge)
	{
		if (it->sub_count != 0)
		{
			multi_reposition(it, it->anchor_time, it->anchor_seq, false, 0, 0);
			it->exhausted = it->heap_len == 0;
		}
	}
	else
	{
		iter_place(it, it->anchor_time, it->anchor_seq);
		it->exhausted = it->cur_leaf == CDB_INVALID_PAGE;
	}
	iter_note(it, gen);
	if (it->nonblocking)
	{
		file_unlock(db);
	}
	else
	{
		it->locked = true;
	}
	*out = it;
	return DD_OK;
}

dd_status cdb_iter_init(dd_slice_u8 block, cdb_db* db, const cdb_scan* scan, cdb_iter** out, dd_error* error)
{
	if (db == NULL || scan == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a scan needs a store, a scan and an output");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = iter_start(block, db, scan, out);
		return finish(db, gen_before, result, error);
	}
}

dd_status cdb_iter_create(cdb_db* db, const cdb_scan* scan, const dd_allocator* alloc, cdb_iter** out, dd_error* error)
{
	size_t size;
	uint8_t* p;
	dd_status s;
	if (db == NULL || scan == NULL || alloc == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a scan needs a store, a scan, an allocator and an output");
	}
	size = cdb_iter_size(scan);
	if (size == 0)
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = note(db, DD_TOO_LARGE, CDB_INVALID_PAGE, 0, "the scan is too large");
		return finish(db, gen_before, result, error);
	}
	p = (uint8_t*)dd_alloc(alloc, size);
	if (p == NULL)
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = note(db, DD_NO_MEMORY, CDB_INVALID_PAGE, 0, "the allocator refused the iterator's block");
		return finish(db, gen_before, result, error);
	}
	s = cdb_iter_init(dd_slice_u8_make(p, size), db, scan, out, error);
	if (s != DD_OK)
	{
		dd_free(alloc, p, size);
	}
	return s;
}

/* The record at buf_pos, not consumed. */
static void iter_peek(const cdb_iter* it, cdb_record* out, size_t* advance)
{
	const uint8_t* p = it->buf + it->buf_pos;
	uint32_t len = get_u32(p + 20);
	out->symbol = get_u64(p);
	out->time = get_u64(p + 8);
	out->seq = get_u32(p + 16);
	out->value = dd_view_u8_make(p + ITER_REC_HDR, len);
	*advance = ITER_REC_HDR + (size_t)len;
}

static void iter_took(cdb_iter* it, const cdb_record* r, size_t advance)
{
	it->buf_pos += advance;
	if (it->started && r->time == it->last_time && r->seq == it->last_seq && r->symbol == it->last_symbol)
	{
		it->last_copies += 1;
	}
	else
	{
		it->last_copies = 1;
	}
	it->last_time = r->time;
	it->last_seq = r->seq;
	it->last_symbol = r->symbol;
	it->started = true;
}

bool cdb_iter_next(cdb_iter* it, cdb_record* out)
{
	cdb_record r;
	size_t advance = 0;
	if (it == NULL || out == NULL)
	{
		return false;
	}
	if (it->buf_pos >= it->buf_len && !iter_refill(it))
	{
		return false;
	}
	iter_peek(it, &r, &advance);
	iter_took(it, &r, advance);
	*out = r;
	return true;
}

size_t cdb_iter_next_batch(cdb_iter* it, cdb_record_slice out)
{
	size_t n = 0;
	if (it == NULL || out.p == NULL || out.len == 0)
	{
		return 0;
	}
	if (it->buf_pos >= it->buf_len && !iter_refill(it))
	{
		return 0;
	}
	while (n < out.len && it->buf_pos < it->buf_len)
	{
		size_t advance = 0;
		iter_peek(it, &out.p[n], &advance);
		iter_took(it, &out.p[n], advance);
		n += 1;
	}
	return n;
}

static dd_status iter_seek(cdb_iter* it, uint64_t time, uint32_t seq)
{
	cdb_db* db = it->db;
	uint64_t gen;
	if (it->multi)
	{
		return note(db, DD_INVALID_ARGUMENT, CDB_INVALID_PAGE, 0, "a merged scan cannot seek");
	}
	/* A new walk: what the last one buffered, and how it ended, are gone, so a failure it met is not reported
	   against this one, and this one's failure is never hidden behind that one. */
	it->buf_len = 0;
	it->buf_pos = 0;
	it->started = false;
	it->exhausted = false;
	iter_clamp(it, &time, &seq);
	it->anchor_time = time;
	it->anchor_seq = seq;
	memset(&it->status, 0, sizeof it->status);
	it->status.page = CDB_INVALID_PAGE;
	it->status.error.status = DD_OK;
	if (it->nonblocking)
	{
		dd_status s = read_begin(db);
		if (s != DD_OK)
		{
			iter_fail(it, s);
			return s;
		}
		it->seen_txn = meta_active(db)->txn_id;
	}
	gen = db->err_gen;
	iter_place(it, time, seq);
	it->exhausted = it->cur_leaf == CDB_INVALID_PAGE;
	iter_note(it, gen);
	if (it->nonblocking)
	{
		file_unlock(db);
	}
	return it->status.error.status;
}

dd_status cdb_iter_seek(cdb_iter* it, uint64_t time, uint32_t seq, dd_error* error)
{
	if (it == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "no iterator");
	}
	{
		uint64_t gen_before = it->db->err_gen;
		dd_status result = iter_seek(it, time, seq);
		return finish(it->db, gen_before, result, error);
	}
}

dd_status cdb_iter_status(const cdb_iter* it, cdb_diagnostic* out)
{
	if (it == NULL)
	{
		if (out != NULL)
		{
			memset(out, 0, sizeof *out);
			out->page = CDB_INVALID_PAGE;
			(void)fail_text(&out->error, DD_INVALID_ARGUMENT, "no iterator");
		}
		return DD_INVALID_ARGUMENT;
	}
	if (out != NULL)
	{
		*out = it->status;
	}
	return it->status.error.status;
}

void cdb_iter_close(cdb_iter* it)
{
	if (it == NULL)
	{
		return;
	}
	if (it->locked)
	{
		file_unlock(it->db);
		it->locked = false;
	}
}

void cdb_iter_destroy(cdb_iter* it, const dd_allocator* alloc)
{
	if (it == NULL)
	{
		return;
	}
	cdb_iter_close(it);
	dd_free(alloc, it, it->size);
}

/* ---- Polling ------------------------------------------------------------------------------------------------ */

/* A copy of the header of symbol's root page. The caller holds the shared lock. */
static dd_status read_root(cdb_db* db, uint64_t symbol, root_page* out)
{
	uint32_t root_pg = 0;
	uint8_t* rb;
	dd_status s = symdir_lookup(db, symbol, &root_pg, false);
	if (s != DD_OK)
	{
		return s;
	}
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return pin_failure(db);
	}
	memcpy(out, rb, sizeof *out);
	page_unpin(db, root_pg);
	return DD_OK;
}

static dd_status root_of(cdb_db* db, uint64_t symbol, root_page* out)
{
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = read_root(db, symbol, out);
	file_unlock(db);
	return s;
}

dd_status cdb_max_time(cdb_db* db, uint64_t symbol, uint64_t* out, dd_error* error)
{
	root_page root;
	uint64_t gen;
	dd_status s;
	if (db == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a query needs a store and an output");
	}
	gen = db->err_gen;
	*out = 0;
	s = root_of(db, symbol, &root);
	if (s == DD_OK && root.record_count == 0)
	{
		s = DD_NOT_FOUND;
	}
	if (s == DD_OK)
	{
		*out = root.max_time;
	}
	return finish(db, gen, s, error);
}

dd_status cdb_min_time(cdb_db* db, uint64_t symbol, uint64_t* out, dd_error* error)
{
	root_page root;
	uint64_t gen;
	dd_status s;
	if (db == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a query needs a store and an output");
	}
	gen = db->err_gen;
	*out = 0;
	s = root_of(db, symbol, &root);
	if (s == DD_OK && root.record_count == 0)
	{
		s = DD_NOT_FOUND;
	}
	if (s == DD_OK)
	{
		*out = root.min_time;
	}
	return finish(db, gen, s, error);
}

dd_status cdb_count(cdb_db* db, uint64_t symbol, uint64_t* out, dd_error* error)
{
	root_page root;
	uint64_t gen;
	dd_status s;
	if (db == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a query needs a store and an output");
	}
	gen = db->err_gen;
	*out = 0;
	s = root_of(db, symbol, &root);
	if (s == DD_NOT_FOUND)
	{
		return DD_OK;
	}
	if (s == DD_OK)
	{
		*out = root.record_count;
	}
	return finish(db, gen, s, error);
}

dd_status cdb_symbol_info_get(cdb_db* db, uint64_t symbol, cdb_symbol_info* out, dd_error* error)
{
	root_page root;
	uint64_t gen;
	dd_status s;
	if (db == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a query needs a store and an output");
	}
	gen = db->err_gen;
	memset(out, 0, sizeof *out);
	s = root_of(db, symbol, &root);
	if (s == DD_OK)
	{
		out->record_count = root.record_count;
		out->leaf_count = root.leaf_count;
		out->record_size = root.record_size;
		if (root.record_count != 0)
		{
			out->min_time = root.min_time;
			out->max_time = root.max_time;
		}
	}
	return finish(db, gen, s, error);
}

static dd_status max_times(cdb_db* db, dd_view_u64 symbols, dd_slice_u64 times)
{
	size_t i;
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	for (i = 0; i < symbols.len; ++i)
	{
		root_page root;
		times.p[i] = 0;
		s = read_root(db, symbols.p[i], &root);
		if (s == DD_NOT_FOUND)
		{
			s = DD_OK;
			continue;
		}
		if (s != DD_OK)
		{
			break;
		}
		if (root.record_count != 0)
		{
			times.p[i] = root.max_time;
		}
	}
	file_unlock(db);
	return s;
}

dd_status cdb_max_times(cdb_db* db, dd_view_u64 symbols, dd_slice_u64 times, dd_error* error)
{
	if (db == NULL || times.len < symbols.len || (symbols.p == NULL && symbols.len != 0) ||
	    (times.p == NULL && times.len != 0))
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a watchlist query needs a store and a time for each symbol");
	}
	if (symbols.len == 0)
	{
		return DD_OK;
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = max_times(db, symbols, times);
		return finish(db, gen_before, result, error);
	}
}

static dd_status txn_id(cdb_db* db, uint64_t* out)
{
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	*out = meta_active(db)->txn_id;
	file_unlock(db);
	return DD_OK;
}

dd_status cdb_txn_id(cdb_db* db, uint64_t* out, dd_error* error)
{
	if (db == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a query needs a store and an output");
	}
	*out = 0;
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = txn_id(db, out);
		return finish(db, gen_before, result, error);
	}
}

/* Counts the symbols in the directory into *count, writing them to out while it has room. The caller holds the
   shared lock. */
static dd_status symbols_walk(cdb_db* db, dd_slice_u64 out, size_t* count)
{
	size_t found = 0;
	uint32_t pg;
	for (pg = CDB_SYMDIR_START; pg < (uint32_t)(CDB_SYMDIR_START + CDB_SYMDIR_PAGES); ++pg)
	{
		uint8_t* bytes = symdir_pin(db, pg);
		const symdir_slot* slots;
		uint32_t i;
		if (bytes == NULL)
		{
			return pin_failure(db);
		}
		slots = (const symdir_slot*)bytes;
		for (i = 0; i < (uint32_t)SYMDIR_SLOTS_PER_PAGE; ++i)
		{
			if (!symdir_slot_live(&slots[i]))
			{
				continue;
			}
			if (found < out.len)
			{
				out.p[found] = slots[i].symbol;
			}
			found += 1;
		}
		page_unpin(db, pg);
	}
	*count = found;
	return DD_OK;
}

static dd_status list_symbols(cdb_db* db, dd_slice_u64 out, size_t* count)
{
	dd_slice_u64 none = {NULL, 0};
	size_t total = 0;
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = symbols_walk(db, none, &total);
	if (s == DD_OK && out.len != 0)
	{
		s = total > out.len ? DD_TOO_SMALL : symbols_walk(db, out, &total);
	}
	file_unlock(db);
	if (s == DD_OK || s == DD_TOO_SMALL)
	{
		*count = total;
	}
	return s;
}

dd_status cdb_list_symbols(cdb_db* db, dd_slice_u64 out, size_t* count, dd_error* error)
{
	if (db == NULL || count == NULL || (out.p == NULL && out.len != 0))
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a listing needs a store and a count");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = list_symbols(db, out, count);
		return finish(db, gen_before, result, error);
	}
}

static dd_status wait_for_txn(cdb_db* db, uint64_t last_seen, uint32_t timeout_ms, uint64_t* out)
{
	uint64_t waited = 0;
	uint32_t backoff = 1;
	for (;;)
	{
		uint64_t txn = 0;
		dd_status s = txn_id(db, &txn);
		if (s != DD_OK)
		{
			return s;
		}
		*out = txn;
		if (txn != last_seen)
		{
			return DD_OK;
		}
		if (waited >= timeout_ms)
		{
			return note(db, DD_TIMEOUT, CDB_INVALID_PAGE, 0, "no commit within the timeout");
		}
		db->host.sleep_ms(db->host.ctx, backoff);
		waited += backoff;
		backoff = backoff * 2 < 5 ? backoff * 2 : 5;
	}
}

dd_status cdb_wait_for_txn(cdb_db* db, uint64_t last_seen, uint32_t timeout_ms, uint64_t* out, dd_error* error)
{
	if (db == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a wait needs a store and an output");
	}
	*out = 0;
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = wait_for_txn(db, last_seen, timeout_ms, out);
		return finish(db, gen_before, result, error);
	}
}

static dd_status prefetch(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi)
{
	uint32_t leaf = CDB_INVALID_PAGE;
	uint32_t slot = 0;
	uint32_t budget;
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	cursor_seek(db, symbol, time_lo, 0, time_hi, &leaf, &slot, NULL, NULL);
	/* Touching more than the cache holds would only evict what was warmed. */
	budget = db->cache_capacity > 8 ? db->cache_capacity - 8 : 1;
	while (leaf != CDB_INVALID_PAGE && budget > 0)
	{
		uint8_t* lb = page_pin(db, leaf);
		const leaf_header* lh;
		uint32_t next;
		bool done;
		if (lb == NULL)
		{
			break;
		}
		lh = (const leaf_header*)lb;
		next = lh->next_leaf;
		done = leaf_count(lb) == 0 || lh->min_time > time_hi;
		page_unpin(db, leaf);
		if (done)
		{
			break;
		}
		leaf = next;
		budget -= 1;
	}
	file_unlock(db);
	return DD_OK;
}

dd_status cdb_prefetch(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, dd_error* error)
{
	if (db == NULL || time_hi < time_lo)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a prefetch needs a store and an ordered range");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = prefetch(db, symbol, time_lo, time_hi);
		return finish(db, gen_before, result, error);
	}
}

/* ---- Retention, corrections and copies ---------------------------------------------------------------------- */

/* Drops the records below cutoff from a pinned leaf, adding their count to removed. */
static dd_status leaf_drop_below(cdb_db* db, uint32_t leaf_pg, uint8_t* page, uint64_t cutoff, uint64_t* removed)
{
	const leaf_header* h = (const leaf_header*)page;
	bool exact = false;
	uint32_t cut;
	if (leaf_count(page) == 0 || h->min_time >= cutoff)
	{
		return DD_OK;
	}
	cut = leaf_find(page, cutoff, 0, &exact);
	if (cut == 0)
	{
		return DD_OK;
	}
	page_dirty(db, leaf_pg);
	leaf_drop_front(page, cut);
	leaf_refresh_bounds(page);
	*removed += cut;
	return leaf_count(page) != 0 ? leaf_compact(db, leaf_pg, page) : DD_OK;
}

/* Splices out, at every level, the index nodes whose leaf was freed or now lies wholly below cutoff, and moves the
   key of each survivor to its leaf's first key. Leaves freed by the truncation stay free for the transaction: the
   free list is LIFO, and no node is allocated here. */
static dd_status truncate_index(cdb_db* db, root_page* root, uint64_t symbol, uint64_t cutoff)
{
	uint32_t lvl;
	for (lvl = 0; lvl < CDB_MAX_LEVEL; ++lvl)
	{
		uint64_t prev_ref = NODE_REF_NIL;
		uint64_t steps = 0;
		for (;;)
		{
			uint64_t cur_ref;
			uint64_t next_ref;
			uint32_t target;
			uint32_t np = 0;
			uint8_t* nn;
			bool drop = false;
			uint64_t first_time = 0;
			uint32_t first_seq = 0;
			if (prev_ref == NODE_REF_NIL)
			{
				cur_ref = root->head_forward[lvl];
			}
			else
			{
				uint32_t pp = 0;
				uint8_t* pn = node_load(db, prev_ref, &pp);
				if (pn == NULL)
				{
					return pin_failure(db);
				}
				cur_ref = node_forward(pn, lvl);
				page_unpin(db, pp);
			}
			if (cur_ref == NODE_REF_NIL)
			{
				break;
			}
			if (!chain_step(db, &steps, node_ref_page(cur_ref)))
			{
				return DD_MALFORMED;
			}
			nn = node_load(db, cur_ref, &np);
			if (nn == NULL)
			{
				return pin_failure(db);
			}
			target = node_leaf(nn);
			next_ref = node_forward(nn, lvl);
			page_unpin(db, np);
			if (target == CDB_INVALID_PAGE)
			{
				drop = true;
			}
			else
			{
				uint8_t* tb = page_pin(db, target);
				const leaf_header* th;
				if (tb == NULL)
				{
					return pin_failure(db);
				}
				th = (const leaf_header*)tb;
				drop = th->symbol != symbol || leaf_count(tb) == 0 || th->max_time < cutoff;
				if (!drop)
				{
					leaf_key_at(tb, 0, &first_time, &first_seq);
				}
				page_unpin(db, target);
			}
			if (drop)
			{
				if (prev_ref == NODE_REF_NIL)
				{
					root->head_forward[lvl] = next_ref;
				}
				else
				{
					uint32_t pp = 0;
					uint8_t* pn = node_load(db, prev_ref, &pp);
					if (pn == NULL)
					{
						return pin_failure(db);
					}
					node_set_forward(pn, lvl, next_ref);
					page_dirty(db, pp);
					page_unpin(db, pp);
				}
			}
			else
			{
				nn = node_load(db, cur_ref, &np);
				if (nn == NULL)
				{
					return pin_failure(db);
				}
				if (node_first_time(nn) != first_time || node_first_seq(nn) != first_seq)
				{
					node_set_key(nn, first_time, first_seq);
					page_dirty(db, np);
				}
				page_unpin(db, np);
				prev_ref = cur_ref;
			}
		}
	}
	root_recompute_level(root);
	return DD_OK;
}

static dd_status truncate_before(cdb_db* db, uint64_t symbol, uint64_t cutoff)
{
	uint32_t root_pg = 0;
	uint64_t removed = 0;
	uint64_t steps = 0;
	uint32_t leaf_pg;
	uint32_t new_first = CDB_INVALID_PAGE;
	uint8_t* rb;
	root_page* root;
	dd_status s = write_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = symdir_lookup(db, symbol, &root_pg, false);
	if (s == DD_NOT_FOUND)
	{
		return write_nothing(db, DD_OK);
	}
	if (s != DD_OK)
	{
		return write_failed(db, s);
	}

	/* Whole leaves below the cutoff go; the first that survives may be cut. */
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return write_failed(db, pin_failure(db));
	}
	leaf_pg = ((const root_page*)rb)->first_leaf;
	page_unpin(db, root_pg);
	while (leaf_pg != CDB_INVALID_PAGE)
	{
		uint8_t* lb;
		leaf_header* lh;
		uint32_t next;
		if (!chain_step(db, &steps, leaf_pg))
		{
			return write_failed(db, DD_MALFORMED);
		}
		lb = page_pin(db, leaf_pg);
		if (lb == NULL)
		{
			return write_failed(db, pin_failure(db));
		}
		if (leaf_damaged(lb))
		{
			page_unpin(db, leaf_pg);
			return write_failed(db, note(db, DD_MALFORMED, leaf_pg, 0, "the leaf header does not fit its layout"));
		}
		lh = (leaf_header*)lb;
		next = lh->next_leaf;
		if (leaf_count(lb) == 0 || lh->max_time < cutoff)
		{
			removed += leaf_count(lb);
			page_unpin(db, leaf_pg);
			s = page_free(db, leaf_pg);
			if (s != DD_OK)
			{
				return write_failed(db, s);
			}
			leaf_pg = next;
		}
		else
		{
			s = leaf_drop_below(db, leaf_pg, lb, cutoff, &removed);
			if (s != DD_OK)
			{
				page_unpin(db, leaf_pg);
				return write_failed(db, s);
			}
			new_first = leaf_pg;
			if (lh->prev_leaf != CDB_INVALID_PAGE)
			{
				lh->prev_leaf = CDB_INVALID_PAGE;
				page_dirty(db, leaf_pg);
			}
			page_unpin(db, leaf_pg);
			break;
		}
	}

	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return write_failed(db, pin_failure(db));
	}
	root = (root_page*)rb;
	page_dirty(db, root_pg);
	root->first_leaf = new_first;
	if (new_first == CDB_INVALID_PAGE)
	{
		root->last_leaf = CDB_INVALID_PAGE;
		root->leaf_count = 0;
		root->min_time = UINT64_MAX;
		root->max_time = 0;
	}
	else
	{
		/* Count the leaves left, and their earliest time. */
		uint64_t leaves = 0;
		uint64_t min_time = UINT64_MAX;
		uint32_t walk = new_first;
		uint32_t last = CDB_INVALID_PAGE;
		while (walk != CDB_INVALID_PAGE)
		{
			uint8_t* wb;
			const leaf_header* wh;
			uint32_t next;
			if (!chain_step(db, &leaves, walk))
			{
				page_unpin(db, root_pg);
				return write_failed(db, DD_MALFORMED);
			}
			wb = page_pin(db, walk);
			if (wb == NULL)
			{
				page_unpin(db, root_pg);
				return write_failed(db, pin_failure(db));
			}
			wh = (const leaf_header*)wb;
			if (wh->min_time < min_time)
			{
				min_time = wh->min_time;
			}
			last = walk;
			next = wh->next_leaf;
			page_unpin(db, walk);
			walk = next;
		}
		root->leaf_count = leaves;
		root->min_time = min_time;
		root->last_leaf = last;
	}
	root->record_count = root->record_count > removed ? root->record_count - removed : 0;
	s = truncate_index(db, root, symbol, cutoff);
	page_unpin(db, root_pg);
	if (s != DD_OK)
	{
		return write_failed(db, s);
	}
	return write_done(db, true, "cdb_truncate_before");
}

dd_status cdb_truncate_before(cdb_db* db, uint64_t symbol, uint64_t time_exclusive, dd_error* error)
{
	if (db == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "no store");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = truncate_before(db, symbol, time_exclusive);
		return finish(db, gen_before, result, error);
	}
}

static dd_status delete_range(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi)
{
	uint32_t root_pg = 0;
	dd_status s = write_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = symdir_lookup(db, symbol, &root_pg, false);
	if (s == DD_NOT_FOUND)
	{
		return write_nothing(db, DD_OK);
	}
	if (s != DD_OK)
	{
		return write_failed(db, s);
	}
	/* Each pass removes the lowest key left in range, so it always progresses and no key list is built. */
	for (;;)
	{
		uint64_t t = 0;
		uint32_t sq = 0;
		s = find_first_ge(db, root_pg, time_lo, 0, &t, &sq);
		if (s == DD_NOT_FOUND || (s == DD_OK && t > time_hi))
		{
			break;
		}
		if (s == DD_OK)
		{
			s = symbol_delete(db, root_pg, t, sq);
		}
		if (s != DD_OK)
		{
			return write_failed(db, s);
		}
	}
	return write_done(db, true, "cdb_delete_range");
}

dd_status cdb_delete_range(cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, dd_error* error)
{
	if (db == NULL || time_hi < time_lo)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a delete needs a store and an ordered range");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = delete_range(db, symbol, time_lo, time_hi);
		return finish(db, gen_before, result, error);
	}
}

/* Frees a chain of pages, each pinned only to read its link: leaves by next_leaf, node pages by next_node_page. A leaf
   that names another symbol is DD_MALFORMED, before it is freed. */
static dd_status free_chain(cdb_db* db, uint32_t first, bool leaves, uint64_t symbol)
{
	uint32_t pg = first;
	uint64_t steps = 0;
	while (pg != CDB_INVALID_PAGE)
	{
		uint8_t* b;
		uint32_t next;
		bool foreign;
		dd_status s;
		if (!chain_step(db, &steps, pg))
		{
			return DD_MALFORMED;
		}
		b = page_pin(db, pg);
		if (b == NULL)
		{
			return pin_failure(db);
		}
		next = leaves ? ((const leaf_header*)b)->next_leaf : ((const node_page_header*)b)->next_node_page;
		foreign = leaves && ((const leaf_header*)b)->symbol != symbol;
		page_unpin(db, pg);
		if (foreign)
		{
			return note(db, DD_MALFORMED, pg, 0, "a symbol's leaf chain reaches another symbol's leaf");
		}
		s = page_free(db, pg);
		if (s != DD_OK)
		{
			return s;
		}
		pg = next;
	}
	return DD_OK;
}

/* Checks a node page in the symbol's chain is not another symbol's: DD_MALFORMED when one of its nodes is live in
   another symbol's index. A node is judged by its leaf, which names it back only while the node is live, so the
   first node whose leaf is the symbol's and names it back proves the page the symbol's own and ends the check. */
static dd_status node_page_check_owner(cdb_db* db, uint32_t node_pg, uint64_t symbol)
{
	uint64_t total = meta_active(db)->total_pages;
	const uint8_t* nb = page_pin(db, node_pg);
	uint32_t used;
	uint32_t slot;
	if (nb == NULL)
	{
		return pin_failure(db);
	}
	used = ((const node_page_header*)nb)->used_count;
	if (used > (uint32_t)NODE_PAGE_CAPACITY)
	{
		page_unpin(db, node_pg);
		return note(db, DD_MALFORMED, node_pg, 0, "node page holds more nodes than it can");
	}
	for (slot = 1; slot <= used; ++slot)
	{
		uint32_t leaf = node_leaf(nb + NODE_PAGE_HDR + (size_t)(slot - 1) * NODE_SIZE);
		const leaf_header* lh;
		bool names_back;
		bool ours;
		if (leaf < (uint32_t)CDB_RESERVED_PAGES || leaf >= total)
		{
			continue; /* unlinked, or a stale link to a page long gone */
		}
		lh = (const leaf_header*)page_pin(db, leaf);
		if (lh == NULL)
		{
			page_unpin(db, node_pg);
			return pin_failure(db);
		}
		names_back = lh->skiplist_node_ref == node_ref(node_pg, slot);
		ours = lh->symbol == symbol;
		page_unpin(db, leaf);
		if (names_back)
		{
			page_unpin(db, node_pg);
			return ours
			           ? DD_OK
			           : note(db, DD_MALFORMED, node_pg, 0, "a symbol's node chain reaches another symbol's node page");
		}
	}
	page_unpin(db, node_pg);
	return DD_OK;
}

/* Checks every node page in the symbol's chain is its own, before any of them is freed. */
static dd_status node_chain_check_owner(cdb_db* db, uint32_t first, uint64_t symbol)
{
	uint32_t pg = first;
	uint64_t steps = 0;
	while (pg != CDB_INVALID_PAGE)
	{
		const uint8_t* b;
		uint32_t next;
		dd_status s;
		if (!chain_step(db, &steps, pg))
		{
			return DD_MALFORMED;
		}
		s = node_page_check_owner(db, pg, symbol);
		if (s != DD_OK)
		{
			return s;
		}
		b = page_pin(db, pg);
		if (b == NULL)
		{
			return pin_failure(db);
		}
		next = ((const node_page_header*)b)->next_node_page;
		page_unpin(db, pg);
		pg = next;
	}
	return DD_OK;
}

static dd_status symbol_drop(cdb_db* db, uint64_t symbol)
{
	uint32_t pg = 0;
	uint32_t slot = 0;
	uint32_t root_pg = CDB_INVALID_PAGE;
	uint32_t hit_pg = CDB_INVALID_PAGE;
	uint32_t hit_slot = 0;
	uint32_t first_leaf;
	uint32_t node_pg;
	uint64_t root_symbol;
	uint32_t probes;
	uint8_t* rb;
	uint8_t* bytes;
	symdir_slot* s;
	meta_page* m;
	dd_status st = write_begin(db);
	if (st != DD_OK)
	{
		return st;
	}
	/* The directory slot itself, not just the root page. */
	symdir_locate(symbol, &pg, &slot);
	for (probes = 0; probes < (uint32_t)SYMDIR_TOTAL_SLOTS; ++probes)
	{
		const symdir_slot* cs;
		bool empty;
		bytes = symdir_pin(db, pg);
		if (bytes == NULL)
		{
			return write_failed(db, pin_failure(db));
		}
		cs = (const symdir_slot*)bytes + slot;
		empty = symdir_slot_empty(cs);
		if (!empty && cs->symbol == symbol && cs->root_page != SYMDIR_TOMBSTONE)
		{
			root_pg = cs->root_page;
			hit_pg = pg;
			hit_slot = slot;
		}
		page_unpin(db, pg);
		if (empty || root_pg != CDB_INVALID_PAGE)
		{
			break;
		}
		symdir_step(&pg, &slot);
	}
	if (root_pg == CDB_INVALID_PAGE)
	{
		return write_nothing(db, DD_NOT_FOUND);
	}
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		return write_failed(db, pin_failure(db));
	}
	root_symbol = ((const root_page*)rb)->symbol;
	first_leaf = ((const root_page*)rb)->first_leaf;
	node_pg = ((const root_page*)rb)->current_node_page;
	page_unpin(db, root_pg);
	if (root_symbol != symbol)
	{
		return write_failed(db, note(db, DD_MALFORMED, root_pg, 0, "a directory slot names another symbol's root"));
	}
	/* Node pages carry no owner, so they are checked before anything is freed. */
	st = node_chain_check_owner(db, node_pg, symbol);
	if (st == DD_OK)
	{
		st = free_chain(db, first_leaf, true, symbol);
	}
	if (st == DD_OK)
	{
		st = free_chain(db, node_pg, false, symbol);
	}
	if (st == DD_OK)
	{
		st = page_free(db, root_pg);
	}
	if (st != DD_OK)
	{
		return write_failed(db, st);
	}
	bytes = symdir_pin(db, hit_pg);
	if (bytes == NULL)
	{
		return write_failed(db, pin_failure(db));
	}
	s = (symdir_slot*)bytes + hit_slot;
	s->symbol = symbol;
	s->root_page = SYMDIR_TOMBSTONE;
	page_dirty(db, hit_pg);
	page_unpin(db, hit_pg);
	m = meta_active(db);
	if (m->symbol_count > 0)
	{
		m->symbol_count -= 1;
	}
	return write_done(db, true, "cdb_symbol_drop");
}

dd_status cdb_symbol_drop(cdb_db* db, uint64_t symbol, dd_error* error)
{
	if (db == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "no store");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = symbol_drop(db, symbol);
		return finish(db, gen_before, result, error);
	}
}

/* Copies the committed extent into a private file. The caller holds the source's shared lock. */
static dd_status backup_pages(cdb_db* db, const cdb_file* dest)
{
	uint64_t pages = meta_active(db)->total_pages;
	uint64_t p;
	dd_status s;
	if (dest->writer.write_at == NULL)
	{
		return note(db, DD_UNSUPPORTED, CDB_INVALID_PAGE, 0, "the backup staging file is not writable");
	}
	for (p = 0; p < pages; ++p)
	{
		s = io_read(db, (uint32_t)p, db->scratch, false);
		if (s != DD_OK)
		{
			return s;
		}
		s = dest->writer.write_at(dest->writer.ctx, p * CDB_PAGE_SIZE, dd_view_u8_make(db->scratch, CDB_PAGE_SIZE));
		if (s != DD_OK)
		{
			uint32_t os_error = db->host.os_error != NULL ? db->host.os_error(db->host.ctx, dest) : 0;
			return note(db, s, (uint32_t)p, os_error, "backup write failed");
		}
	}
	if (dest->writer.flush != NULL)
	{
		s = dest->writer.flush(dest->writer.ctx);
		if (s != DD_OK)
		{
			uint32_t os_error = db->host.os_error != NULL ? db->host.os_error(db->host.ctx, dest) : 0;
			return note(db, s, CDB_INVALID_PAGE, os_error, "the backup could not be flushed");
		}
	}
	return DD_OK;
}

static dd_status backup(cdb_db* db, dd_string path)
{
	cdb_file dest;
	dd_error detail = {0};
	dd_status s;
	if (db->host.publish == NULL)
	{
		return note(db, DD_UNSUPPORTED, CDB_INVALID_PAGE, 0, "the host does not support publishing backups");
	}
	s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	s = db->host.open(db->host.ctx, path, CDB_OPEN_STAGE, &dest, &detail);
	if (s != DD_OK)
	{
		file_unlock(db);
		return note(db, s, CDB_INVALID_PAGE, 0,
		            detail.text[0] != '\0' ? detail.text : "the backup could not be staged");
	}
	s = backup_pages(db, &dest);
	file_unlock(db);
	if (s == DD_OK)
	{
		detail.text[0] = '\0';
		s = db->host.publish(db->host.ctx, &dest, path, &detail);
		if (s != DD_OK)
		{
			s = note(db, s, CDB_INVALID_PAGE, 0,
			         detail.text[0] != '\0' ? detail.text : "the backup could not be published");
		}
	}
	db->host.close(db->host.ctx, &dest);
	return s;
}

dd_status cdb_backup(cdb_db* db, dd_string path, dd_error* error)
{
	if (db == NULL || path.len == 0 || path.p == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a backup needs a store and a path");
	}
	{
		uint64_t gen_before = db->err_gen;
		dd_status result = backup(db, path);
		return finish(db, gen_before, result, error);
	}
}

/* ---- Verification ------------------------------------------------------------------------------------------- */

/* Every data page has exactly one owner: a directory slot's root, a leaf chain, a symbol's chain of node pages, or
   the free list, as one of its own pages or one of its entries. A page two of them claim is a page a write through
   one destroys under the other; a page none claims is lost. Verify keeps two bits a page for a window of the data
   pages, in memory lent from the cache, and walks the whole file once a window. */
enum
{
	OWN_NONE = 0,
	OWN_TAKEN = 1,
	OWN_NODES = 2,     /* a node page of the symbol being checked: where its index nodes may lie */
	OWN_OUTSIDE = 3,   /* what vfy_owner answers for a page outside the window */
	VFY_KEEP_SLOTS = 8 /* the cache slots verify's walk keeps; the ones past them may lend it memory */
};

typedef struct vfy
{
	cdb_db* db;
	cdb_verify_report* r;
	uint64_t total_pages;
	uint64_t base;     /* the first data page the map covers */
	uint64_t span;     /* how many it covers; 0 when there was no memory for a map */
	uint8_t* map;      /* two bits a page */
	uint64_t* extents; /* a leaf's value extents, sorted to find two that overlap */
	uint32_t extent_cap;
	bool quiet; /* a later window's walk: it places pages, and reports only what it finds about their owners */
} vfy;

/* Counts a problem with the structure; true for the first, whose words the caller then writes into first_error. A
   later window's walk repeats the first's, so it counts none. */
static bool vfy_first(vfy* v)
{
	if (v->quiet)
	{
		return false;
	}
	v->r->errors += 1;
	return v->r->errors == 1;
}

/* Counts a problem with a page's owner, which only the window holding the page sees. */
static bool vfy_own_first(vfy* v)
{
	v->r->errors += 1;
	return v->r->errors == 1;
}

static uint32_t vfy_owner(const vfy* v, uint32_t pg)
{
	uint64_t i;
	if (pg < v->base || pg >= v->total_pages || (uint64_t)pg - v->base >= v->span)
	{
		return OWN_OUTSIDE;
	}
	i = (uint64_t)pg - v->base;
	return (uint32_t)(v->map[i >> 2] >> ((i & 3) * 2)) & 3u;
}

static void vfy_set_owner(vfy* v, uint32_t pg, uint32_t owner)
{
	uint64_t i = (uint64_t)pg - v->base;
	uint32_t shift = (uint32_t)(i & 3) * 2;
	v->map[i >> 2] = (uint8_t)((v->map[i >> 2] & ~(3u << shift)) | (owner << shift));
}

/* Claims pg for owner; false, with the problem counted, when another owner has it already. */
static bool vfy_claim(vfy* v, uint32_t pg, uint32_t owner, const char* what)
{
	uint32_t was = vfy_owner(v, pg);
	if (was == OWN_OUTSIDE)
	{
		return true;
	}
	if (was != OWN_NONE)
	{
		if (vfy_own_first(v))
		{
			(void)snprintf(v->r->first_error, sizeof v->r->first_error,
			               "page %" PRIu32 " has two owners: %s, and one before it", pg, what);
		}
		return false;
	}
	vfy_set_owner(v, pg, owner);
	return true;
}

/* Lends verify the cache's last slots, which the scratch page follows: enough to map every data page, while the walk
   keeps VFY_KEEP_SLOTS and every slot that is pinned or dirty, valid or not. The lent slots are emptied and the cache
   shrinks to the ones before them until vfy_return. When the kept slots reach the last one nothing is lent, and verify
   refuses rather than map no page and pass. *mem is the loan, *pages its length in pages: one for the extents, then
   the map. */
static uint32_t vfy_borrow(cdb_db* db, uint64_t data_pages, uint8_t** mem, uint32_t* pages)
{
	uint32_t cap = db->cache_capacity;
	uint32_t keep = VFY_KEEP_SLOTS;
	uint64_t want = (data_pages + (uint64_t)4 * CDB_PAGE_SIZE - 1) / ((uint64_t)4 * CDB_PAGE_SIZE);
	uint32_t start;
	uint32_t i;
	for (i = 0; i < cap; ++i)
	{
		const cache_slot* slot = &db->slots[i];
		if ((slot->pin_count != 0 || slot->dirty) && i + 1 > keep)
		{
			keep = i + 1;
		}
	}
	if (keep > cap)
	{
		keep = cap;
	}
	start = (uint64_t)(cap - keep) >= want ? cap - (uint32_t)want : keep;
	for (i = start; i < cap; ++i)
	{
		cache_slot* slot = &db->slots[i];
		CDB_CHECK(slot->pin_count == 0 && !slot->dirty);
		if (slot->valid)
		{
			ht_remove(db, slot->page_id);
		}
		slot->valid = false;
		slot->fresh = false;
		slot->page_id = CDB_INVALID_PAGE;
	}
	db->cache_capacity = start;
	if (db->clock_hand >= start)
	{
		db->clock_hand = 0;
	}
	*mem = db->storage + (size_t)start * CDB_PAGE_SIZE;
	*pages = cap - start + 1;
	return cap;
}

static void vfy_return(cdb_db* db, uint32_t cap)
{
	db->cache_capacity = cap;
}

/* A directory page held pinned while a walk reads its slots, swapped when the walk moves to another. */
typedef struct vfy_dir
{
	uint32_t page; /* CDB_INVALID_PAGE: none */
	const uint8_t* bytes;
} vfy_dir;

static bool vfy_dir_read(cdb_db* db, vfy_dir* d, uint32_t page, uint32_t slot, symdir_slot* out)
{
	if (d->page != page)
	{
		if (d->page != CDB_INVALID_PAGE)
		{
			page_unpin(db, d->page);
			d->page = CDB_INVALID_PAGE;
		}
		d->bytes = symdir_pin(db, page);
		if (d->bytes == NULL)
		{
			return false;
		}
		d->page = page;
	}
	memcpy(out, d->bytes + (size_t)slot * sizeof(symdir_slot), sizeof *out);
	return true;
}

static void vfy_dir_done(cdb_db* db, vfy_dir* d)
{
	if (d->page != CDB_INVALID_PAGE)
	{
		page_unpin(db, d->page);
		d->page = CDB_INVALID_PAGE;
	}
}

/* Checks a lookup for the live slot (at_pg, at_slot) finds it: probing from the symbol's home it must meet neither an
   empty slot, where a lookup stops, nor another live slot for the symbol, which a lookup would answer instead. */
static void verify_dir_reach(vfy* v, vfy_dir* d, uint32_t at_pg, uint32_t at_slot, uint64_t symbol)
{
	uint32_t pg = 0;
	uint32_t slot = 0;
	uint32_t probes;
	symdir_locate(symbol, &pg, &slot);
	for (probes = 0; probes < (uint32_t)SYMDIR_TOTAL_SLOTS; ++probes)
	{
		symdir_slot s;
		if (pg == at_pg && slot == at_slot)
		{
			return;
		}
		if (!vfy_dir_read(v->db, d, pg, slot, &s))
		{
			if (vfy_first(v))
			{
				(void)snprintf(v->r->first_error, sizeof v->r->first_error,
				               "symbol directory page %" PRIu32 " unreadable", pg);
			}
			return;
		}
		if (symdir_slot_empty(&s))
		{
			if (vfy_first(v))
			{
				(void)snprintf(v->r->first_error, sizeof v->r->first_error,
				               "symbol %" PRIu64 ": its directory slot (page %" PRIu32 " slot %" PRIu32
				               ") lies past an empty slot, where a lookup stops",
				               symbol, at_pg, at_slot);
			}
			return;
		}
		if (symdir_slot_live(&s) && s.symbol == symbol)
		{
			if (vfy_first(v))
			{
				(void)snprintf(v->r->first_error, sizeof v->r->first_error,
				               "symbol %" PRIu64 ": two directory slots (page %" PRIu32 " slot %" PRIu32
				               ", and page %" PRIu32 " slot %" PRIu32 ")",
				               symbol, pg, slot, at_pg, at_slot);
			}
			return;
		}
		symdir_step(&pg, &slot);
	}
}

/* Checks a leaf's own layout and the order of its keys after (*prev_time, *prev_seq). */
static void verify_leaf(vfy* v, const uint8_t* lb, uint32_t lp, uint64_t symbol, const root_page* root,
                        uint32_t prev_leaf, bool* have_prev, uint64_t* prev_time, uint32_t* prev_seq)
{
	cdb_verify_report* r = v->r;
	const leaf_header* h = (const leaf_header*)lb;
	uint32_t count = leaf_count(lb);
	uint32_t i;
	if (h->symbol != symbol && vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error, "leaf %" PRIu32 ": symbol %" PRIu64 ", expected %" PRIu64,
		               lp, h->symbol, symbol);
	}
	if (h->record_size != root->record_size && vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error,
		               "leaf %" PRIu32 ": record_size %" PRIu32 ", root says %" PRIu32, lp, h->record_size,
		               root->record_size);
	}
	if (h->prev_leaf != prev_leaf && vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error,
		               "leaf %" PRIu32 ": prev_leaf %" PRIu32 ", expected %" PRIu32, lp, h->prev_leaf, prev_leaf);
	}
	if (h->record_count == 0 && vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error, "leaf %" PRIu32 ": an empty leaf left in the chain", lp);
	}
	if (leaf_damaged(lb) && vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error,
		               "leaf %" PRIu32 ": %" PRIu32 " records do not fit its layout (heap bottom %" PRIu32 ")", lp,
		               h->record_count, h->value_heap_bottom);
	}
	for (i = 0; i < count; ++i)
	{
		uint64_t kt;
		uint32_t ks;
		leaf_key_at(lb, i, &kt, &ks);
		if (*have_prev && key_cmp(kt, ks, *prev_time, *prev_seq) <= 0 && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "leaf %" PRIu32 " slot %" PRIu32 ": key %" PRIu64 "/%" PRIu32 " not above %" PRIu64
			               "/%" PRIu32,
			               lp, i, kt, ks, *prev_time, *prev_seq);
		}
		*prev_time = kt;
		*prev_seq = ks;
		*have_prev = true;
		if (h->record_size == 0)
		{
			uint32_t offset = slot_value_offset(lb, i);
			uint32_t len = slot_value_len(lb, i);
			if ((offset < h->value_heap_bottom || (uint64_t)offset + len > PAGE_BODY || len > CDB_MAX_VALUE) &&
			    vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "leaf %" PRIu32 " slot %" PRIu32 ": value [%" PRIu32 ",+%" PRIu32 ") outside the heap",
				               lp, i, offset, len);
			}
		}
	}
	if (count != 0)
	{
		uint64_t ft;
		uint64_t lt;
		uint32_t fs;
		uint32_t ls;
		leaf_key_at(lb, 0, &ft, &fs);
		leaf_key_at(lb, count - 1, &lt, &ls);
		if ((h->min_time != ft || h->max_time != lt) && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "leaf %" PRIu32 ": header range %" PRIu64 "..%" PRIu64 ", records %" PRIu64 "..%" PRIu64, lp,
			               h->min_time, h->max_time, ft, lt);
		}
	}
}

/* Sorts a ascending: a heapsort, in place. */
static void vfy_sort(uint64_t* a, uint32_t n)
{
	uint32_t start = n / 2;
	uint32_t end = n;
	while (end > 1)
	{
		uint32_t root;
		if (start > 0)
		{
			start -= 1;
		}
		else
		{
			uint64_t t;
			end -= 1;
			t = a[end];
			a[end] = a[0];
			a[0] = t;
		}
		root = start;
		for (;;)
		{
			uint32_t child = 2 * root + 1;
			uint64_t t;
			if (child >= end)
			{
				break;
			}
			if (child + 1 < end && a[child + 1] > a[child])
			{
				child += 1;
			}
			if (a[root] >= a[child])
			{
				break;
			}
			t = a[root];
			a[root] = a[child];
			a[child] = t;
			root = child;
		}
	}
}

/* Checks no two of a variable-width leaf's values share bytes, where a write to one would change the other. Values
   verify_leaf found outside the heap are left to it. */
static void verify_values(vfy* v, const uint8_t* lb, uint32_t lp)
{
	const leaf_header* h = (const leaf_header*)lb;
	uint32_t count = leaf_count(lb);
	uint32_t n = 0;
	uint32_t i;
	if (h->record_size != 0 || leaf_damaged(lb) || count > v->extent_cap || v->quiet)
	{
		return;
	}
	for (i = 0; i < count; ++i)
	{
		uint32_t offset = slot_value_offset(lb, i);
		uint32_t len = slot_value_len(lb, i);
		if (len == 0 || offset < h->value_heap_bottom || (uint64_t)offset + len > PAGE_BODY)
		{
			continue;
		}
		v->extents[n] = ((uint64_t)offset << 16) | len;
		n += 1;
	}
	vfy_sort(v->extents, n);
	for (i = 1; i < n; ++i)
	{
		uint64_t end = (v->extents[i - 1] >> 16) + (v->extents[i - 1] & 0xFFFFu);
		uint64_t next = v->extents[i] >> 16;
		if (end > next)
		{
			if (vfy_first(v))
			{
				(void)snprintf(v->r->first_error, sizeof v->r->first_error,
				               "leaf %" PRIu32 ": the values at %" PRIu64 " and %" PRIu64 " overlap", lp,
				               v->extents[i - 1] >> 16, next);
			}
			return;
		}
	}
}

/* Claims the symbol's chain of node pages as OWN_NODES, where its index nodes must lie; the count of pages claimed,
   which vfy_release_nodes then walks again. */
static uint64_t vfy_claim_nodes(vfy* v, uint64_t symbol, uint32_t first)
{
	cdb_db* db = v->db;
	cdb_verify_report* r = v->r;
	uint32_t pg = first;
	uint64_t pages = 0;
	while (pg != CDB_INVALID_PAGE)
	{
		const uint8_t* b;
		const node_page_header* h;
		uint32_t next;
		if (pages >= v->total_pages)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "symbol %" PRIu64 ": node page chain longer than the file (cycle?)", symbol);
			}
			break;
		}
		if (pg < (uint32_t)CDB_RESERVED_PAGES || pg >= v->total_pages)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "symbol %" PRIu64 ": node page %" PRIu32 " out of range", symbol, pg);
			}
			break;
		}
		if (!vfy_claim(v, pg, OWN_NODES, "a node page"))
		{
			break;
		}
		pages += 1;
		b = page_pin(db, pg);
		if (b == NULL)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "symbol %" PRIu64 ": node page %" PRIu32 " unreadable", symbol, pg);
			}
			break;
		}
		h = (const node_page_header*)b;
		if (h->used_count > NODE_PAGE_CAPACITY && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "node page %" PRIu32 ": %" PRIu32 " nodes, more than it holds", pg, h->used_count);
		}
		next = h->next_node_page;
		page_unpin(db, pg);
		pg = next;
	}
	return pages;
}

/* Hands the first pages of the node-page chain vfy_claim_nodes claimed on as OWN_TAKEN, so no other symbol's index
   may use them. */
static void vfy_release_nodes(vfy* v, uint32_t first, uint64_t pages)
{
	cdb_db* db = v->db;
	uint32_t pg = first;
	uint64_t i;
	for (i = 0; i < pages && pg != CDB_INVALID_PAGE; ++i)
	{
		const uint8_t* b;
		uint32_t next;
		if (vfy_owner(v, pg) == OWN_NODES)
		{
			vfy_set_owner(v, pg, OWN_TAKEN);
		}
		b = page_pin(db, pg);
		if (b == NULL)
		{
			return;
		}
		next = ((const node_page_header*)b)->next_node_page;
		page_unpin(db, pg);
		pg = next;
	}
}

/* Checks leaf lp's index node against cursor, the node each level of the index has yet to reach. The index must
   follow the leaf chain: level 0 meets every leaf's node in order, and each higher level the subsequence of nodes at
   least that tall. So the leaf's node must be the next at level 0 and at every level below its height, name lp and
   lp's first key, lie in one of the symbol's node pages, and link nothing above its height; then each of its levels
   moves on. False once the index and the chain part, after which the symbol's index is not compared further. */
static bool verify_node(vfy* v, uint64_t symbol, const uint8_t* lb, uint32_t lp, uint64_t* cursor)
{
	cdb_db* db = v->db;
	cdb_verify_report* r = v->r;
	uint64_t ref = ((const leaf_header*)lb)->skiplist_node_ref;
	uint32_t owner;
	uint32_t np = 0;
	const uint8_t* n;
	uint32_t level;
	uint32_t lvl;
	bool linked = true;
	if (ref == NODE_REF_NIL || ref != cursor[0])
	{
		if (vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 " leaf %" PRIu32 ": index node %#" PRIx64
			               ", but the index reaches %#" PRIx64,
			               symbol, lp, ref, cursor[0]);
		}
		return false;
	}
	owner = vfy_owner(v, node_ref_page(ref));
	if (owner != OWN_NODES && owner != OWN_OUTSIDE)
	{
		if (vfy_own_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 " leaf %" PRIu32 ": index node in page %" PRIu32
			               ", not one of the symbol's node pages",
			               symbol, lp, node_ref_page(ref));
		}
		return false;
	}
	n = node_load(db, ref, &np);
	if (n == NULL)
	{
		if (vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 " leaf %" PRIu32 ": index node %#" PRIx64 " unreadable", symbol, lp, ref);
		}
		return false;
	}
	if (!node_level_valid(n))
	{
		if (vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 " leaf %" PRIu32 ": index node height %" PRIu32, symbol, lp,
			               (uint32_t)n[NODE_LEVEL]);
		}
		page_unpin(db, np);
		return false;
	}
	level = node_level(n);
	if (node_leaf(n) != lp && vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error,
		               "symbol %" PRIu64 " leaf %" PRIu32 ": its index node names leaf %" PRIu32, symbol, lp,
		               node_leaf(n));
	}
	if (leaf_count(lb) != 0)
	{
		uint64_t kt;
		uint32_t ks;
		leaf_key_at(lb, 0, &kt, &ks);
		if ((node_first_time(n) != kt || node_first_seq(n) != ks) && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 " leaf %" PRIu32 ": index key %" PRIu64 "/%" PRIu32
			               ", first record %" PRIu64 "/%" PRIu32,
			               symbol, lp, node_first_time(n), node_first_seq(n), kt, ks);
		}
	}
	for (lvl = 1; lvl < level && linked; ++lvl)
	{
		if (cursor[lvl] != ref)
		{
			linked = false;
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "symbol %" PRIu64 " leaf %" PRIu32 ": level %" PRIu32 " of the index skips its node",
				               symbol, lp, lvl);
			}
		}
	}
	for (lvl = level; lvl < CDB_MAX_LEVEL && linked; ++lvl)
	{
		if (node_forward(n, lvl) != NODE_REF_NIL)
		{
			linked = false;
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "symbol %" PRIu64 " leaf %" PRIu32 ": its index node links level %" PRIu32
				               ", above its height %" PRIu32,
				               symbol, lp, lvl, level);
			}
		}
	}
	if (linked)
	{
		for (lvl = 0; lvl < level; ++lvl)
		{
			cursor[lvl] = node_forward(n, lvl);
		}
	}
	page_unpin(db, np);
	return linked;
}

static void verify_symbol(vfy* v, uint64_t symbol, uint32_t root_pg)
{
	cdb_db* db = v->db;
	cdb_verify_report* r = v->r;
	const uint8_t* rb;
	root_page root;
	uint64_t cursor[CDB_MAX_LEVEL];
	uint64_t node_pages;
	uint64_t leaves = 0;
	uint64_t records = 0;
	uint64_t seen_min = UINT64_MAX;
	uint64_t seen_max = 0;
	uint32_t prev_leaf = CDB_INVALID_PAGE;
	uint32_t last_leaf = CDB_INVALID_PAGE;
	uint64_t prev_time = 0;
	uint32_t prev_seq = 0;
	bool have_prev = false;
	bool indexed = true;
	uint32_t levels_used = 0;
	uint64_t limit;
	uint32_t lp;
	uint32_t lvl;
	if (!vfy_claim(v, root_pg, OWN_TAKEN, "a symbol's root"))
	{
		return;
	}
	rb = page_pin(db, root_pg);
	if (rb == NULL)
	{
		if (vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 ": root page %" PRIu32 " unreadable", symbol, root_pg);
		}
		return;
	}
	memcpy(&root, rb, sizeof root); /* a copy: leaves are pinned below */
	page_unpin(db, root_pg);
	if (root.symbol != symbol && vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error, "symbol %" PRIu64 ": root page holds %" PRIu64, symbol,
		               root.symbol);
	}
	for (lvl = 0; lvl < CDB_MAX_LEVEL; ++lvl)
	{
		cursor[lvl] = root.head_forward[lvl];
		if (cursor[lvl] != NODE_REF_NIL)
		{
			levels_used = lvl + 1;
		}
	}
	/* A descent starts at current_max_level, so a level above it would be skipped, and its links never mended. */
	if ((root.current_max_level < 1 || root.current_max_level > CDB_MAX_LEVEL ||
	     levels_used > root.current_max_level) &&
	    vfy_first(v))
	{
		(void)snprintf(r->first_error, sizeof r->first_error,
		               "symbol %" PRIu64 ": current_max_level %" PRIu32 ", but %" PRIu32 " levels are in use", symbol,
		               (uint32_t)root.current_max_level, levels_used);
	}
	node_pages = vfy_claim_nodes(v, symbol, root.current_node_page);
	/* A damaged next_leaf could form a cycle, so the walk is bounded, by a count the file cannot inflate. */
	limit = (root.leaf_count < v->total_pages ? root.leaf_count : v->total_pages) + 8;
	lp = root.first_leaf;
	while (lp != CDB_INVALID_PAGE)
	{
		const uint8_t* lb;
		const leaf_header* h;
		uint32_t next;
		if (leaves >= limit)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "symbol %" PRIu64 ": leaf chain exceeds %" PRIu64 " leaves (cycle?)", symbol, limit);
			}
			break;
		}
		if (!vfy_claim(v, lp, OWN_TAKEN, "a leaf"))
		{
			break;
		}
		lb = page_pin(db, lp);
		if (lb == NULL)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "symbol %" PRIu64 ": leaf page %" PRIu32 " unreadable", symbol, lp);
			}
			break;
		}
		h = (const leaf_header*)lb;
		verify_leaf(v, lb, lp, symbol, &root, prev_leaf, &have_prev, &prev_time, &prev_seq);
		verify_values(v, lb, lp);
		if (indexed)
		{
			indexed = verify_node(v, symbol, lb, lp, cursor);
		}
		if (leaf_count(lb) != 0)
		{
			if (h->min_time < seen_min)
			{
				seen_min = h->min_time;
			}
			if (h->max_time > seen_max)
			{
				seen_max = h->max_time;
			}
		}
		records += leaf_count(lb);
		leaves += 1;
		prev_leaf = lp;
		last_leaf = lp;
		next = h->next_leaf;
		page_unpin(db, lp);
		lp = next;
	}
	if (lp == CDB_INVALID_PAGE)
	{
		if (leaves != root.leaf_count && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 ": walked %" PRIu64 " leaves, root says %" PRIu64, symbol, leaves,
			               root.leaf_count);
		}
		if (records != root.record_count && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 ": counted %" PRIu64 " records, root says %" PRIu64, symbol, records,
			               root.record_count);
		}
		if (last_leaf != root.last_leaf && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 ": chain ends at %" PRIu32 ", root says %" PRIu32, symbol, last_leaf,
			               root.last_leaf);
		}
		if (records != 0 && (root.min_time != seen_min || root.max_time != seen_max) && vfy_first(v))
		{
			(void)snprintf(r->first_error, sizeof r->first_error,
			               "symbol %" PRIu64 ": root range %" PRIu64 "..%" PRIu64 ", leaves %" PRIu64 "..%" PRIu64,
			               symbol, root.min_time, root.max_time, seen_min, seen_max);
		}
		/* A node the leaf chain never met: a lookup that lands on it finds a leaf the chain does not hold. */
		for (lvl = 0; lvl < CDB_MAX_LEVEL && indexed; ++lvl)
		{
			if (cursor[lvl] != NODE_REF_NIL)
			{
				indexed = false;
				if (vfy_first(v))
				{
					(void)snprintf(r->first_error, sizeof r->first_error,
					               "symbol %" PRIu64 ": level %" PRIu32 " of the index holds node %#" PRIx64
					               ", which no leaf in the chain names",
					               symbol, lvl, cursor[lvl]);
				}
			}
		}
	}
	vfy_release_nodes(v, root.current_node_page, node_pages);
	if (!v->quiet)
	{
		r->leaves += leaves;
		r->records += records;
		r->symbols += 1;
	}
}

/* Walks every directory slot: each live one must be where a lookup finds it, and its symbol is checked whole. */
static void verify_directory(vfy* v)
{
	cdb_db* db = v->db;
	vfy_dir walk = {CDB_INVALID_PAGE, NULL};
	vfy_dir probe = {CDB_INVALID_PAGE, NULL};
	uint64_t live = 0;
	bool whole = true;
	uint32_t pg;
	for (pg = CDB_SYMDIR_START; pg < (uint32_t)(CDB_SYMDIR_START + CDB_SYMDIR_PAGES); ++pg)
	{
		uint32_t i;
		for (i = 0; i < (uint32_t)SYMDIR_SLOTS_PER_PAGE; ++i)
		{
			symdir_slot slot;
			if (!vfy_dir_read(db, &walk, pg, i, &slot))
			{
				whole = false;
				if (vfy_first(v))
				{
					(void)snprintf(v->r->first_error, sizeof v->r->first_error,
					               "symbol directory page %" PRIu32 " unreadable", pg);
				}
				break;
			}
			if (!symdir_slot_live(&slot))
			{
				continue;
			}
			live += 1;
			if (!v->quiet)
			{
				verify_dir_reach(v, &probe, pg, i, slot.symbol);
			}
			if (slot.root_page < (uint32_t)CDB_RESERVED_PAGES || slot.root_page >= v->total_pages)
			{
				if (vfy_first(v))
				{
					(void)snprintf(v->r->first_error, sizeof v->r->first_error,
					               "symbol %" PRIu64 ": root page %" PRIu32 " out of range", slot.symbol,
					               slot.root_page);
				}
				continue;
			}
			verify_symbol(v, slot.symbol, slot.root_page);
		}
	}
	vfy_dir_done(db, &probe);
	vfy_dir_done(db, &walk);
	if (whole && live != meta_active(db)->symbol_count && vfy_first(v))
	{
		(void)snprintf(v->r->first_error, sizeof v->r->first_error,
		               "the directory holds %" PRIu64 " symbols, the meta page says %" PRIu32, live,
		               meta_active(db)->symbol_count);
	}
}

/* Walks the free list, claiming its pages and its entries: a page it holds that something else uses would be handed
   out over that use. */
static void verify_free_list(vfy* v)
{
	cdb_db* db = v->db;
	cdb_verify_report* r = v->r;
	uint64_t fl_pages = 0;
	uint64_t entries = 0;
	uint32_t fl = meta_active(db)->freelist_head;
	while (fl != CDB_INVALID_PAGE)
	{
		const uint8_t* fb;
		const freelist_header* fp;
		uint32_t next;
		fl_pages += 1;
		if (fl_pages > v->total_pages)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error, "free list longer than the file (cycle?)");
			}
			break;
		}
		if (fl < (uint32_t)CDB_RESERVED_PAGES || fl >= v->total_pages)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error, "free list page %" PRIu32 " out of range", fl);
			}
			break;
		}
		if (!vfy_claim(v, fl, OWN_TAKEN, "a free-list page"))
		{
			break;
		}
		fb = page_pin(db, fl);
		if (fb == NULL)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error, "free list page %" PRIu32 " unreadable", fl);
			}
			break;
		}
		fp = (const freelist_header*)fb;
		if (fp->count > FREELIST_CAPACITY)
		{
			if (vfy_first(v))
			{
				(void)snprintf(r->first_error, sizeof r->first_error,
				               "free list page %" PRIu32 ": count %" PRIu32 " exceeds capacity", fl, fp->count);
			}
		}
		else
		{
			uint32_t i;
			entries += fp->count;
			for (i = 0; i < fp->count; ++i)
			{
				uint32_t entry = get_u32(fb + sizeof(freelist_header) + (size_t)4 * i);
				if (entry < (uint32_t)CDB_RESERVED_PAGES || entry >= v->total_pages)
				{
					if (vfy_first(v))
					{
						(void)snprintf(r->first_error, sizeof r->first_error,
						               "free list page %" PRIu32 " entry %" PRIu32 ": page %" PRIu32 " out of range",
						               fl, i, entry);
					}
					continue;
				}
				(void)vfy_claim(v, entry, OWN_TAKEN, "a free page");
			}
		}
		next = fp->next_page;
		page_unpin(db, fl);
		fl = next;
	}
	if (!v->quiet)
	{
		r->free_pages += entries + fl_pages; /* the list's own pages are free space too */
	}
}

/* Counts the window's pages nothing claimed: lost to every structure, neither in use nor free. */
static void verify_lost(vfy* v)
{
	uint64_t end = v->base + v->span < v->total_pages ? v->base + v->span : v->total_pages;
	uint64_t pg;
	for (pg = v->base; pg < end; ++pg)
	{
		if (vfy_owner(v, (uint32_t)pg) == OWN_NONE && vfy_own_first(v))
		{
			(void)snprintf(v->r->first_error, sizeof v->r->first_error, "page %" PRIu64 " is neither in use nor free",
			               pg);
		}
	}
}

static dd_status verify(cdb_db* db, cdb_verify_report* out)
{
	vfy v;
	uint8_t* mem = NULL;
	uint32_t pages = 0;
	uint32_t cap;
	dd_status s = read_begin(db);
	if (s != DD_OK)
	{
		return s;
	}
	memset(&v, 0, sizeof v);
	v.db = db;
	v.r = out;
	v.total_pages = meta_active(db)->total_pages;
	cap = vfy_borrow(db, v.total_pages > CDB_RESERVED_PAGES ? v.total_pages - CDB_RESERVED_PAGES : 0, &mem, &pages);
	v.extents = (uint64_t*)(void*)mem;
	v.extent_cap = CDB_PAGE_SIZE / sizeof(uint64_t);
	v.map = mem + CDB_PAGE_SIZE;
	v.span = (uint64_t)(pages - 1) * CDB_PAGE_SIZE * 4;
	v.base = CDB_RESERVED_PAGES;
	if (v.span == 0 && v.total_pages > CDB_RESERVED_PAGES)
	{
		vfy_return(db, cap);
		file_unlock(db);
		return note(db, DD_LIMIT, CDB_INVALID_PAGE, 0,
		            "pinned or dirty cache slots leave no room to map the file's pages for verify");
	}
	for (;;)
	{
		if (v.span != 0 && v.base < v.total_pages)
		{
			uint64_t covered = v.total_pages - v.base < v.span ? v.total_pages - v.base : v.span;
			memset(v.map, 0, (size_t)((covered + 3) / 4));
		}
		verify_directory(&v);
		verify_free_list(&v);
		verify_lost(&v);
		if (v.span == 0 || v.total_pages - v.base <= v.span)
		{
			break;
		}
		v.base += v.span;
		v.quiet = true;
	}
	vfy_return(db, cap);
	file_unlock(db);
	return out->errors != 0 ? DD_MALFORMED : DD_OK;
}

dd_status cdb_verify(cdb_db* db, cdb_verify_report* out, dd_error* error)
{
	uint64_t gen;
	dd_status s;
	if (db == NULL || out == NULL)
	{
		return fail_text(error, DD_INVALID_ARGUMENT, "a verify needs a store and a report");
	}
	memset(out, 0, sizeof *out);
	gen = db->err_gen;
	s = verify(db, out);
	if (s == DD_MALFORMED && db->err_gen == gen)
	{
		(void)note(db, DD_MALFORMED, CDB_INVALID_PAGE, 0, out->first_error);
	}
	return finish(db, gen, s, error);
}

void cdb_stats_get(cdb_db* db, cdb_stats* out)
{
	const meta_page* m;
	uint32_t fl;
	uint32_t i;
	if (db == NULL || out == NULL)
	{
		return;
	}
	memset(out, 0, sizeof *out);
	m = meta_active(db);
	out->total_pages = m->total_pages;
	out->txn_id = m->txn_id;
	out->cache_capacity = db->cache_capacity;
	out->cache_hits = db->cache_hits;
	out->cache_misses = db->cache_misses;
	out->cache_spills = db->cache_spills;
	out->symbol_count = m->symbol_count;
	for (i = 0; i < db->cache_capacity; ++i)
	{
		if (db->slots[i].valid)
		{
			out->cache_used += 1;
		}
	}
	/* Best effort: a damaged chain reports what was walked rather than failing a diagnostic. */
	fl = m->freelist_head;
	while (fl != CDB_INVALID_PAGE && out->free_pages <= out->total_pages)
	{
		/* Read without a lock, a page may be part of a commit that is then undone: it must not stay in the cache. */
		const freelist_header* fp = (const freelist_header*)db->scratch;
		if (!page_is_data(db, fl))
		{
			break;
		}
		i = db->ht[ht_probe(db, fl)];
		if (i != HT_EMPTY)
		{
			fp = (const freelist_header*)db->slots[i].bytes;
		}
		else if (page_read_checked(db, fl, db->scratch) != DD_OK)
		{
			break;
		}
		if (fp->count <= FREELIST_CAPACITY)
		{
			out->free_pages += fp->count;
		}
		out->free_pages += 1; /* the list page is free space too */
		fl = fp->next_page;
	}
}

/* ---- The structural audit (cdb_base.h) ---------------------------------------------------------------------- */

/* cdb_verify walks the file; this walks what never reaches it. A leaked pin or a stale hash entry is invisible on
   disk and surfaces much later as an unrelated DD_LIMIT, so it is worth catching when it happens. */

/* Counts a problem; true for the first, whose words the caller then writes. */
static bool audit_first(uint32_t* problems)
{
	*problems += 1;
	return *problems == 1;
}

uint32_t cdb_debug_check(const cdb_db* db, dd_error* first)
{
	uint32_t problems = 0;
	uint32_t valid = 0;
	uint32_t entries = 0;
	uint32_t i;
	char text[192];
	text[0] = '\0';
	if (db == NULL)
	{
		if (first != NULL)
		{
			(void)fail_text(first, DD_INVALID_ARGUMENT, "null handle");
		}
		return 1;
	}
	if (db->in_txn && audit_first(&problems))
	{
		(void)snprintf(text, sizeof text, "a transaction is still in flight");
	}
	for (i = 0; i < db->cache_capacity; ++i)
	{
		const cache_slot* s = &db->slots[i];
		uint32_t h;
		if (!s->valid)
		{
			if (s->page_id != CDB_INVALID_PAGE && audit_first(&problems))
			{
				(void)snprintf(text, sizeof text, "slot %" PRIu32 ": free but still holds page %" PRIu32, i,
				               s->page_id);
			}
			if (s->pin_count != 0 && audit_first(&problems))
			{
				(void)snprintf(text, sizeof text, "slot %" PRIu32 ": free but pinned %" PRIu32 " times", i,
				               s->pin_count);
			}
			continue;
		}
		valid += 1;
		if (s->page_id == CDB_INVALID_PAGE && audit_first(&problems))
		{
			(void)snprintf(text, sizeof text, "slot %" PRIu32 ": valid with no page id", i);
		}
		if (s->pin_count != 0 && audit_first(&problems))
		{
			(void)snprintf(text, sizeof text, "slot %" PRIu32 ": page %" PRIu32 " still pinned %" PRIu32 " times", i,
			               s->page_id, s->pin_count);
		}
		if (s->dirty && audit_first(&problems))
		{
			(void)snprintf(text, sizeof text, "slot %" PRIu32 ": page %" PRIu32 " dirty outside a transaction", i,
			               s->page_id);
		}
		if (s->fresh && audit_first(&problems))
		{
			(void)snprintf(text, sizeof text, "slot %" PRIu32 ": page %" PRIu32 " fresh outside a transaction", i,
			               s->page_id);
		}
		h = ht_probe(db, s->page_id);
		if (db->ht[h] == HT_EMPTY)
		{
			if (audit_first(&problems))
			{
				(void)snprintf(text, sizeof text, "slot %" PRIu32 ": page %" PRIu32 " missing from the hash table", i,
				               s->page_id);
			}
		}
		else if (db->ht[h] != i && audit_first(&problems))
		{
			(void)snprintf(text, sizeof text, "page %" PRIu32 " maps to slot %" PRIu32 ", not %" PRIu32, s->page_id,
			               db->ht[h], i);
		}
	}
	for (i = 0; i <= db->ht_mask; ++i)
	{
		uint32_t s = db->ht[i];
		if (s == HT_EMPTY)
		{
			continue;
		}
		entries += 1;
		if (s >= db->cache_capacity)
		{
			if (audit_first(&problems))
			{
				(void)snprintf(text, sizeof text, "hash entry %" PRIu32 ": slot %" PRIu32 " out of range", i, s);
			}
			continue;
		}
		if (!db->slots[s].valid && audit_first(&problems))
		{
			(void)snprintf(text, sizeof text, "hash entry %" PRIu32 " points at free slot %" PRIu32, i, s);
		}
	}
	if (entries != valid && audit_first(&problems))
	{
		(void)snprintf(text, sizeof text, "the hash table holds %" PRIu32 " entries for %" PRIu32 " cached pages",
		               entries, valid);
	}
	if (problems != 0 && first != NULL)
	{
		(void)fail_text(first, DD_INVALID_ARGUMENT, text);
	}
	return problems;
}

bool cdb_debug_hold(cdb_db* db, uint32_t page_id, bool dirty)
{
	if (page_pin_cached(db, page_id) == NULL)
	{
		return false;
	}
	if (dirty)
	{
		page_dirty(db, page_id);
	}
	return true;
}

void cdb_debug_unpin(cdb_db* db, uint32_t page_id)
{
	page_unpin(db, page_id);
}
