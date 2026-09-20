/* cdb_test.c - the suites' file system in memory, and their helpers.
   SPDX-License-Identifier: MIT */

#include "cdb_test.h"

uint32_t cdb_test_cache_pages = 512;

/* ---- The file system ---------------------------------------------------------------------------------------- */

void cdb_mem_fs_init(cdb_mem_fs* fs, const dd_allocator* alloc)
{
	memset(fs, 0, sizeof *fs);
	fs->alloc = alloc;
	fs->os_error = 5;
}

void cdb_mem_fs_free(cdb_mem_fs* fs)
{
	size_t i;
	for (i = 0; i < CDB_MEM_FILES; ++i)
	{
		cdb_mem_file* f = &fs->files[i];
		if (f->used && f->bytes != NULL)
		{
			dd_free(fs->alloc, f->bytes, f->cap);
		}
		if (f->durable != NULL)
		{
			dd_free(fs->alloc, f->durable, f->durable_cap);
		}
		memset(f, 0, sizeof *f);
	}
}

void cdb_mem_fs_fault(cdb_mem_fs* fs, cdb_mem_op op, uint64_t nth)
{
	fs->fault = op;
	fs->fault_at = nth;
	fs->fault_calls = 0;
	fs->fault_fired = false;
}

/* Whether this call of op is the one to fail. */
static bool fault_fires(cdb_mem_fs* fs, cdb_mem_op op)
{
	if (fs->kill_at != 0 && !fs->killed && (op == CDB_MEM_WRITE || op == CDB_MEM_FLUSH))
	{
		fs->kill_calls += 1;
		fs->killed = fs->kill_calls == fs->kill_at;
	}
	if (fs->killed)
	{
		return true;
	}
	if (fs->fault != op)
	{
		return false;
	}
	fs->fault_calls += 1;
	if (fs->fault_calls != fs->fault_at)
	{
		return false;
	}
	fs->fault_fired = true;
	return true;
}

static cdb_mem_file* find_file(cdb_mem_fs* fs, dd_string name)
{
	size_t i;
	for (i = 0; i < CDB_MEM_FILES; ++i)
	{
		cdb_mem_file* f = &fs->files[i];
		if (f->used && f->name_len == name.len && memcmp(f->name, name.p, name.len) == 0)
		{
			return f;
		}
	}
	return NULL;
}

static const cdb_mem_file* find_file_c(const cdb_mem_fs* fs, const char* name)
{
	dd_string n = dd_string_cstr(name);
	size_t i;
	for (i = 0; i < CDB_MEM_FILES; ++i)
	{
		const cdb_mem_file* f = &fs->files[i];
		if (f->used && f->name_len == n.len && memcmp(f->name, n.p, n.len) == 0)
		{
			return f;
		}
	}
	return NULL;
}

static cdb_mem_file* add_file(cdb_mem_fs* fs, dd_string name)
{
	size_t i;
	if (name.len >= CDB_MEM_NAME)
	{
		return NULL;
	}
	for (i = 0; i < CDB_MEM_FILES; ++i)
	{
		cdb_mem_file* f = &fs->files[i];
		if (!f->used)
		{
			memset(f, 0, sizeof *f);
			if (name.len != 0)
			{
				memcpy(f->name, name.p, name.len);
			}
			f->name[name.len] = '\0';
			f->name_len = name.len;
			f->used = true;
			return f;
		}
	}
	return NULL;
}

/* Room for need bytes, zeroing what is added past the length. */
static dd_status file_reserve(cdb_mem_fs* fs, cdb_mem_file* f, size_t need)
{
	size_t cap;
	uint8_t* p;
	if (need == 0 || (f->bytes != NULL && need <= f->cap))
	{
		return DD_OK;
	}
	cap = f->cap < 65536 ? (size_t)65536 : f->cap;
	while (cap < need)
	{
		cap *= 2;
	}
	p = (uint8_t*)dd_alloc(fs->alloc, cap);
	if (p == NULL)
	{
		return DD_NO_MEMORY;
	}
	memset(p, 0, cap);
	if (f->bytes != NULL)
	{
		memcpy(p, f->bytes, f->len);
		dd_free(fs->alloc, f->bytes, f->cap);
	}
	f->bytes = p;
	f->cap = cap;
	return DD_OK;
}

static cdb_mem_file* handle_file(cdb_mem_handle* h)
{
	return &h->fs->files[h->file];
}

static uint64_t mem_size(void* ctx)
{
	cdb_mem_handle* h = (cdb_mem_handle*)ctx;
	if (fault_fires(h->fs, CDB_MEM_SIZE))
	{
		return UINT64_MAX;
	}
	return (uint64_t)handle_file(h)->len;
}

static dd_status mem_read_at(void* ctx, uint64_t offset, dd_slice_u8 out, size_t* got)
{
	cdb_mem_handle* h = (cdb_mem_handle*)ctx;
	cdb_mem_file* f = handle_file(h);
	size_t n = 0;
	h->fs->reads += 1;
	*got = 0;
	if (fault_fires(h->fs, CDB_MEM_READ))
	{
		return DD_IO;
	}
	if (offset < (uint64_t)f->len)
	{
		size_t at = (size_t)offset;
		n = f->len - at < out.len ? f->len - at : out.len;
		if (n != 0)
		{
			memcpy(out.p, f->bytes + at, n);
		}
	}
	*got = n;
	return DD_OK;
}

static dd_status mem_write_at(void* ctx, uint64_t offset, dd_view_u8 data)
{
	cdb_mem_handle* h = (cdb_mem_handle*)ctx;
	cdb_mem_file* f = handle_file(h);
	size_t end;
	dd_status s;
	bool dead = h->fs->killed;
	bool fails = fault_fires(h->fs, CDB_MEM_WRITE);
	h->fs->writes += 1;
	/* The write a process dies in may have reached the storage, whole or in part: the crash decides. */
	if (fails && (dead || !(h->fs->killed || h->fs->fault_landed)))
	{
		return DD_IO;
	}
	if (offset > (uint64_t)SIZE_MAX || !dd_add_size((size_t)offset, data.len, &end))
	{
		return DD_TOO_LARGE;
	}
	s = file_reserve(h->fs, f, end);
	if (s != DD_OK)
	{
		return s;
	}
	if (data.len != 0)
	{
		memcpy(f->bytes + (size_t)offset, data.p, data.len);
	}
	if (end > f->len)
	{
		f->len = end;
	}
	return fails ? DD_IO : DD_OK;
}

static dd_status mem_resize(void* ctx, uint64_t size)
{
	cdb_mem_handle* h = (cdb_mem_handle*)ctx;
	cdb_mem_file* f = handle_file(h);
	dd_status s;
	if (size > (uint64_t)SIZE_MAX)
	{
		return DD_TOO_LARGE;
	}
	s = file_reserve(h->fs, f, (size_t)size);
	if (s != DD_OK)
	{
		return s;
	}
	if ((size_t)size > f->len)
	{
		memset(f->bytes + f->len, 0, (size_t)size - f->len);
	}
	else if (f->bytes != NULL)
	{
		memset(f->bytes + (size_t)size, 0, f->len - (size_t)size);
	}
	f->len = (size_t)size;
	return DD_OK;
}

/* Records the file as flushed. */
static dd_status file_settle(cdb_mem_fs* fs, cdb_mem_file* f)
{
	if (f->durable_cap < f->cap)
	{
		uint8_t* p = (uint8_t*)dd_alloc(fs->alloc, f->cap);
		if (p == NULL)
		{
			return DD_NO_MEMORY;
		}
		if (f->durable != NULL)
		{
			dd_free(fs->alloc, f->durable, f->durable_cap);
		}
		f->durable = p;
		f->durable_cap = f->cap;
	}
	/* Zeroed past the length: the crash reads both sides to the longer. */
	if (f->bytes != NULL && f->durable != NULL)
	{
		memcpy(f->durable, f->bytes, f->len);
		memset(f->durable + f->len, 0, f->durable_cap - f->len);
	}
	f->durable_len = f->len;
	return DD_OK;
}

static dd_status mem_flush(void* ctx)
{
	cdb_mem_handle* h = (cdb_mem_handle*)ctx;
	h->fs->flushes += 1;
	if (fault_fires(h->fs, CDB_MEM_FLUSH))
	{
		return DD_IO;
	}
	return h->fs->tracked ? file_settle(h->fs, handle_file(h)) : DD_OK;
}

void cdb_mem_fs_track(cdb_mem_fs* fs)
{
	size_t i;
	fs->tracked = true;
	for (i = 0; i < CDB_MEM_FILES; ++i)
	{
		if (fs->files[i].used)
		{
			(void)file_settle(fs, &fs->files[i]);
		}
	}
}

void cdb_mem_fs_kill(cdb_mem_fs* fs, uint64_t nth)
{
	fs->kill_at = nth;
	fs->kill_calls = 0;
	fs->killed = false;
}

/* xorshift64*: the crash's choices, the same for a seed everywhere. */
static uint64_t next_random(uint64_t* state)
{
	uint64_t x = *state;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	*state = x;
	return (x * UINT64_C(0x2545F4914F6CDD1D)) >> 32;
}

static void file_crash(cdb_mem_file* f, uint64_t seed)
{
	enum
	{
		SECTOR = 4096
	};
	uint64_t state = seed * UINT64_C(0x9E3779B97F4A7C15) + 1;
	size_t longest = f->len;
	size_t at;
	for (at = 0; at < longest; at += CDB_PAGE_SIZE)
	{
		uint64_t fate = seed < 2 ? seed : next_random(&state) % 3; /* kept, lost, or torn */
		size_t sector;
		for (sector = at; sector < at + CDB_PAGE_SIZE && sector < longest; sector += SECTOR)
		{
			size_t n = longest - sector < SECTOR ? longest - sector : SECTOR;
			if (fate == 0 || (fate == 2 && (next_random(&state) & 1) == 0))
			{
				continue;
			}
			if (sector + n <= f->durable_cap)
			{
				memcpy(f->bytes + sector, f->durable + sector, n);
			}
			else
			{
				memset(f->bytes + sector, 0, n);
			}
		}
	}
	/* The growth, all of it or some: what was not kept is gone. */
	if (seed != 0 && f->durable_len < f->len)
	{
		size_t grown = (f->len - f->durable_len) / SECTOR;
		size_t kept = seed == 1 ? 0 : (size_t)(next_random(&state) % (2 * (uint64_t)grown + 1));
		size_t len = kept >= grown ? f->len : f->durable_len + kept * SECTOR;
		memset(f->bytes + len, 0, f->len - len);
		f->len = len;
	}
}

void cdb_mem_fs_crash(cdb_mem_fs* fs, uint64_t seed)
{
	size_t i;
	for (i = 0; i < CDB_MEM_FILES; ++i)
	{
		if (fs->files[i].used && fs->files[i].bytes != NULL)
		{
			file_crash(&fs->files[i], seed);
		}
	}
	cdb_mem_fs_kill(fs, 0);
	cdb_mem_fs_track(fs);
}

static dd_status mem_open(void* ctx, dd_string path, cdb_open_mode mode, cdb_file* out, dd_error* error)
{
	cdb_mem_fs* fs = (cdb_mem_fs*)ctx;
	cdb_mem_file* f = find_file(fs, path);
	size_t i;
	fs->opens += 1;
	if (mode == CDB_OPEN_STAGE && f != NULL)
	{
		return dd_fail(error, DD_EXISTS, dd_string_cstr("the backup destination already exists"));
	}
	if (f == NULL)
	{
		if (mode == CDB_OPEN_READ)
		{
			return dd_fail(error, DD_NOT_FOUND, dd_string_cstr("no such file"));
		}
		f = add_file(fs, mode == CDB_OPEN_STAGE ? dd_string_make(NULL, 0) : path);
		if (f == NULL)
		{
			return dd_fail(error, DD_LIMIT, dd_string_cstr("the file system in memory is full"));
		}
	}
	for (i = 0; i < CDB_MEM_HANDLES; ++i)
	{
		cdb_mem_handle* h = &fs->handles[i];
		if (!h->open)
		{
			memset(h, 0, sizeof *h);
			h->fs = fs;
			h->file = (size_t)(f - fs->files);
			h->open = true;
			h->writable = mode != CDB_OPEN_READ;
			memset(out, 0, sizeof *out);
			out->reader.size = mem_size;
			out->reader.read_at = mem_read_at;
			out->reader.ctx = h;
			if (h->writable)
			{
				out->writer.write_at = mem_write_at;
				out->writer.resize = mem_resize;
				out->writer.flush = mem_flush;
				out->writer.ctx = h;
			}
			out->handle = h;
			return DD_OK;
		}
	}
	if (mode == CDB_OPEN_STAGE)
	{
		f->used = false;
	}
	return dd_fail(error, DD_LIMIT, dd_string_cstr("too many open files in memory"));
}

static void mem_close(void* ctx, cdb_file* file)
{
	cdb_mem_fs* fs = (cdb_mem_fs*)ctx;
	cdb_mem_handle* h = (cdb_mem_handle*)file->handle;
	cdb_mem_file* f;
	if (h == NULL || !h->open)
	{
		return;
	}
	f = handle_file(h);
	/* As a system does: closing a file lets go of its locks. */
	f->shared -= h->shared_held;
	if (h->exclusive_held)
	{
		f->exclusive -= 1;
	}
	if (f->name_len == 0)
	{
		if (f->bytes != NULL)
		{
			dd_free(fs->alloc, f->bytes, f->cap);
		}
		if (f->durable != NULL)
		{
			dd_free(fs->alloc, f->durable, f->durable_cap);
		}
		memset(f, 0, sizeof *f);
	}
	memset(h, 0, sizeof *h);
	memset(file, 0, sizeof *file);
	fs->closes += 1;
}

static dd_status mem_lock(void* ctx, const cdb_file* file, bool exclusive)
{
	cdb_mem_fs* fs = (cdb_mem_fs*)ctx;
	cdb_mem_handle* h = (cdb_mem_handle*)file->handle;
	cdb_mem_file* f = handle_file(h);
	fs->locks += 1;
	if (fault_fires(fs, CDB_MEM_LOCK))
	{
		return DD_IO;
	}
	if (exclusive)
	{
		if (f->exclusive != 0 || f->shared != 0)
		{
			fs->conflicts += 1;
			return DD_TIMEOUT;
		}
		f->exclusive = 1;
		h->exclusive_held = true;
		return DD_OK;
	}
	if (f->exclusive != 0)
	{
		fs->conflicts += 1;
		return DD_TIMEOUT;
	}
	f->shared += 1;
	h->shared_held += 1;
	return DD_OK;
}

static void mem_unlock(void* ctx, const cdb_file* file)
{
	cdb_mem_fs* fs = (cdb_mem_fs*)ctx;
	cdb_mem_handle* h = (cdb_mem_handle*)file->handle;
	cdb_mem_file* f = handle_file(h);
	fs->unlocks += 1;
	if (h->exclusive_held)
	{
		h->exclusive_held = false;
		f->exclusive -= 1;
	}
	else if (h->shared_held > 0)
	{
		h->shared_held -= 1;
		f->shared -= 1;
	}
}

static dd_status mem_publish(void* ctx, const cdb_file* staged, dd_string path, dd_error* error)
{
	cdb_mem_fs* fs = (cdb_mem_fs*)ctx;
	cdb_mem_file* f = handle_file((cdb_mem_handle*)staged->handle);
	if (fault_fires(fs, CDB_MEM_PUBLISH))
	{
		return dd_fail(error, DD_IO, dd_string_cstr("publishing the backup failed"));
	}
	if (find_file(fs, path) != NULL)
	{
		return dd_fail(error, DD_EXISTS, dd_string_cstr("the backup destination already exists"));
	}
	if (path.len == 0 || path.len >= CDB_MEM_NAME)
	{
		return dd_fail(error, DD_INVALID_ARGUMENT, dd_string_cstr("invalid backup destination"));
	}
	memcpy(f->name, path.p, path.len);
	f->name[path.len] = '\0';
	f->name_len = path.len;
	return DD_OK;
}

static uint32_t mem_os_error(void* ctx, const cdb_file* file)
{
	const cdb_mem_fs* fs = (const cdb_mem_fs*)ctx;
	(void)file;
	return fs->fault_fired ? fs->os_error : 0;
}

static void mem_sleep_ms(void* ctx, uint32_t ms)
{
	cdb_mem_fs* fs = (cdb_mem_fs*)ctx;
	fs->sleeps_ms += ms;
}

cdb_host cdb_mem_host(cdb_mem_fs* fs)
{
	cdb_host host;
	host.open = mem_open;
	host.close = mem_close;
	host.lock = mem_lock;
	host.unlock = mem_unlock;
	host.publish = mem_publish;
	host.os_error = mem_os_error;
	host.sleep_ms = mem_sleep_ms;
	host.ctx = fs;
	return host;
}

dd_slice_u8 cdb_mem_fs_bytes(cdb_mem_fs* fs, const char* name)
{
	cdb_mem_file* f = find_file(fs, dd_string_cstr(name));
	if (f == NULL)
	{
		return dd_slice_u8_make(NULL, 0);
	}
	return dd_slice_u8_make(f->bytes, f->len);
}

bool cdb_mem_fs_exists(const cdb_mem_fs* fs, const char* name)
{
	return find_file_c(fs, name) != NULL;
}

size_t cdb_mem_fs_size(const cdb_mem_fs* fs, const char* name)
{
	const cdb_mem_file* f = find_file_c(fs, name);
	return f != NULL ? f->len : 0;
}

bool cdb_mem_fs_put(cdb_mem_fs* fs, const char* name, dd_view_u8 bytes)
{
	dd_string n = dd_string_cstr(name);
	cdb_mem_file* f = find_file(fs, n);
	if (f == NULL)
	{
		f = add_file(fs, n);
	}
	if (f == NULL || file_reserve(fs, f, bytes.len) != DD_OK)
	{
		return false;
	}
	/* A file holds bytes once it has any: file_reserve made room for these. */
	if (f->bytes != NULL)
	{
		memset(f->bytes, 0, f->cap);
		if (bytes.len != 0)
		{
			memcpy(f->bytes, bytes.p, bytes.len);
		}
	}
	f->len = bytes.len;
	return true;
}

void cdb_mem_fs_cut(cdb_mem_fs* fs, const char* name, size_t len)
{
	cdb_mem_file* f = find_file(fs, dd_string_cstr(name));
	if (f != NULL && len < f->len)
	{
		memset(f->bytes + len, 0, f->len - len);
		f->len = len;
	}
}

bool cdb_mem_fs_damage(cdb_mem_fs* fs, const char* name, uint32_t page, uint32_t offset)
{
	dd_slice_u8 bytes = cdb_mem_fs_bytes(fs, name);
	size_t at = (size_t)page * CDB_PAGE_SIZE + offset;
	if (at >= bytes.len)
	{
		return false;
	}
	bytes.p[at] ^= 0x40u;
	return true;
}

uint32_t cdb_mem_fs_locks_held(const cdb_mem_fs* fs, const char* name)
{
	const cdb_mem_file* f = find_file_c(fs, name);
	return f != NULL ? f->shared + f->exclusive : 0;
}

/* ---- Helpers over the API ----------------------------------------------------------------------------------- */

static cdb_config test_config(cdb_mem_fs* fs, const char* name, uint32_t cache_pages, bool readonly)
{
	cdb_config config;
	memset(&config, 0, sizeof config);
	config.host = cdb_mem_host(fs);
	config.path = dd_string_cstr(name);
	config.cache_pages = cache_pages;
	config.readonly = readonly;
	return config;
}

cdb_db* cdb_test_open(dd_test* t, cdb_mem_fs* fs, const char* name, uint32_t cache_pages, bool readonly)
{
	cdb_config config = test_config(fs, name, cache_pages, readonly);
	cdb_db* db = NULL;
	dd_error e;
	dd_status s = cdb_db_create(&config, t->alloc, &db, &e);
	if (!DD_EXPECT_OK(t, s))
	{
		dd_test_note(t, e.text);
		return NULL;
	}
	return db;
}

dd_status cdb_test_open_status(dd_test* t, cdb_mem_fs* fs, const char* name, uint32_t cache_pages, bool readonly)
{
	cdb_config config = test_config(fs, name, cache_pages, readonly);
	cdb_db* db = NULL;
	dd_status s = cdb_db_create(&config, t->alloc, &db, NULL);
	if (s == DD_OK)
	{
		cdb_db_destroy(db, t->alloc);
	}
	return s;
}

void cdb_test_close(dd_test* t, cdb_db* db)
{
	cdb_db_destroy(db, t->alloc);
}

bool cdb_fixture_open(dd_test* t, cdb_fixture* f, uint32_t cache_pages)
{
	cdb_mem_fs_init(&f->fs, t->alloc);
	f->db = cdb_test_open(t, &f->fs, cdb_test_db, cache_pages != 0 ? cache_pages : cdb_test_cache_pages, false);
	return f->db != NULL;
}

bool cdb_fixture_reopen(dd_test* t, cdb_fixture* f, uint32_t cache_pages, bool readonly)
{
	cdb_test_close(t, f->db);
	f->db = cdb_test_open(t, &f->fs, cdb_test_db, cache_pages != 0 ? cache_pages : cdb_test_cache_pages, readonly);
	return f->db != NULL;
}

void cdb_fixture_close(dd_test* t, cdb_fixture* f)
{
	cdb_test_close(t, f->db);
	f->db = NULL;
	cdb_mem_fs_free(&f->fs);
}

cdb_batch* cdb_test_batch(dd_test* t)
{
	cdb_batch_config config;
	cdb_batch* b = NULL;
	memset(&config, 0, sizeof config);
	config.alloc = t->alloc;
	if (!DD_EXPECT_OK(t, cdb_batch_create(&config, t->alloc, &b)))
	{
		return NULL;
	}
	return b;
}

void cdb_test_batch_free(dd_test* t, cdb_batch* batch)
{
	cdb_batch_destroy(batch, t->alloc);
}

dd_status cdb_test_put(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, const void* value, size_t len)
{
	return cdb_batch_put(batch, symbol, time, seq, dd_view_u8_make((const uint8_t*)value, len), 0);
}

dd_status cdb_test_put_over(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, const void* value,
                            size_t len)
{
	return cdb_batch_put(batch, symbol, time, seq, dd_view_u8_make((const uint8_t*)value, len), CDB_PUT_OVERWRITE);
}

dd_status cdb_test_put_text(cdb_batch* batch, uint64_t symbol, uint64_t time, uint32_t seq, const char* text)
{
	return cdb_batch_put(batch, symbol, time, seq, dd_string_bytes(dd_string_cstr(text)), 0);
}

dd_status cdb_test_write(cdb_db* db, cdb_batch* batch)
{
	return cdb_write(db, batch, 0, NULL);
}

dd_status cdb_test_seed(dd_test* t, cdb_db* db, uint64_t symbol, uint64_t from, uint64_t to)
{
	cdb_batch* b = cdb_test_batch(t);
	uint64_t i;
	dd_status s = DD_OK;
	if (b == NULL)
	{
		return DD_NO_MEMORY;
	}
	for (i = from; i < to && s == DD_OK; ++i)
	{
		s = cdb_test_put_text(b, symbol, i, 0, "0123456789abcdef");
	}
	if (s == DD_OK)
	{
		s = cdb_test_write(db, b);
	}
	cdb_test_batch_free(t, b);
	return s;
}

static uint8_t value_buffer[CDB_MAX_VALUE];

bool cdb_test_get(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, dd_view_u8* out)
{
	cdb_found found;
	if (cdb_get(db, symbol, time, seq, dd_slice_u8_make(value_buffer, sizeof value_buffer), &found, NULL) != DD_OK)
	{
		return false;
	}
	*out = dd_view_u8_make(value_buffer, found.len);
	return true;
}

dd_status cdb_test_lookup(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq)
{
	cdb_found found;
	return cdb_get(db, symbol, time, seq, dd_slice_u8_make(value_buffer, sizeof value_buffer), &found, NULL);
}

bool cdb_test_value_is(cdb_db* db, uint64_t symbol, uint64_t time, uint32_t seq, const char* text)
{
	dd_view_u8 v;
	return cdb_test_get(db, symbol, time, seq, &v) && dd_view_u8_eq(v, dd_string_bytes(dd_string_cstr(text)));
}

cdb_iter* cdb_test_scan(dd_test* t, cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi, uint32_t flags)
{
	cdb_scan scan;
	cdb_iter* it = NULL;
	dd_error e;
	memset(&scan, 0, sizeof scan);
	scan.symbols.p = &symbol;
	scan.symbols.len = 1;
	scan.time_lo = time_lo;
	scan.time_hi = time_hi;
	scan.flags = flags;
	if (!DD_EXPECT_OK(t, cdb_iter_create(db, &scan, t->alloc, &it, &e)))
	{
		dd_test_note(t, e.text);
		return NULL;
	}
	return it;
}

cdb_iter* cdb_test_scan_merge(dd_test* t, cdb_db* db, const uint64_t* symbols, size_t count, uint64_t time_lo,
                              uint64_t time_hi, uint32_t flags)
{
	cdb_scan scan;
	cdb_iter* it = NULL;
	dd_error e;
	memset(&scan, 0, sizeof scan);
	scan.symbols.p = symbols;
	scan.symbols.len = count;
	scan.time_lo = time_lo;
	scan.time_hi = time_hi;
	scan.flags = flags | CDB_SCAN_MERGE;
	if (!DD_EXPECT_OK(t, cdb_iter_create(db, &scan, t->alloc, &it, &e)))
	{
		dd_test_note(t, e.text);
		return NULL;
	}
	return it;
}

void cdb_test_iter_free(dd_test* t, cdb_iter* it)
{
	cdb_iter_destroy(it, t->alloc);
}

size_t cdb_test_scan_count(dd_test* t, cdb_db* db, uint64_t symbol, uint64_t time_lo, uint64_t time_hi)
{
	cdb_iter* it = cdb_test_scan(t, db, symbol, time_lo, time_hi, 0);
	cdb_record r;
	size_t n = 0;
	dd_status s;
	if (it == NULL)
	{
		return SIZE_MAX;
	}
	while (cdb_iter_next(it, &r))
	{
		n += 1;
	}
	s = cdb_iter_status(it, NULL);
	cdb_test_iter_free(t, it);
	return s == DD_OK ? n : SIZE_MAX;
}

uint64_t cdb_test_disk_count(dd_test* t, cdb_mem_fs* fs, const char* name, uint64_t symbol)
{
	cdb_config config = test_config(fs, name, CDB_MIN_CACHE_PAGES, true);
	cdb_db* db = NULL;
	uint64_t count = 0;
	if (cdb_db_create(&config, t->alloc, &db, NULL) != DD_OK)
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

dd_status cdb_test_last_status(const cdb_db* db)
{
	cdb_diagnostic d;
	cdb_db_last_error(db, &d);
	return d.error.status;
}

dd_view_u64 cdb_test_u64s(const uint64_t* p, size_t len)
{
	dd_view_u64 v;
	v.p = len != 0 ? p : NULL;
	v.len = p != NULL ? len : 0;
	return v;
}

dd_slice_u64 cdb_test_u64s_out(uint64_t* p, size_t len)
{
	dd_slice_u64 s;
	s.p = len != 0 ? p : NULL;
	s.len = p != NULL ? len : 0;
	return s;
}
