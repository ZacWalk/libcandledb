/* cdb_os_posix.c - candledb_os.h on POSIX. Fenced: the system's calls, and the feature macros that expose them.
   SPDX-License-Identifier: MIT

   Paths are UTF-8 bytes, passed as they are. Each open file's state, and a path's NUL-terminated copy, come from the
   cdb_os's allocator. The lock is an open-file-description lock where the system has one, so two handles in one
   process contend as two processes do; where it has none, flock has the same ownership. */

#define _GNU_SOURCE 1
#define _FILE_OFFSET_BITS 64

#include "candledb_os.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(F_OFD_SETLKW)
static const uint64_t LOCK_OFFSET = UINT64_C(1) << 40;
#endif

typedef struct os_file
{
	int fd;
	int last_errno; /* errno after the last call on it that failed */
	char* stage;
	size_t stage_bytes;
} os_file;

static dd_status os_status(int code)
{
	switch (code)
	{
	case ENOENT:
	case ENOTDIR: return DD_NOT_FOUND;
	case EACCES:
	case EPERM:
	case EROFS: return DD_ACCESS_DENIED;
	case EEXIST: return DD_EXISTS;
	case EISDIR: return DD_IS_DIRECTORY;
	case ENOSPC:
	case EDQUOT:
	case EFBIG: return DD_LIMIT;
	case ENAMETOOLONG: return DD_TOO_LARGE;
	default: return DD_IO;
	}
}

static dd_status os_fail(dd_error* error, int code, const char* what)
{
	char text[128];
	(void)snprintf(text, sizeof text, "%s (system error %d)", what, code);
	return dd_fail(error, os_status(code), dd_string_cstr(text));
}

static uint64_t file_size(void* ctx)
{
	os_file* f = (os_file*)ctx;
	struct stat st;
	if (fstat(f->fd, &st) != 0)
	{
		f->last_errno = errno;
		return UINT64_MAX;
	}
	if (!S_ISREG(st.st_mode) || st.st_size < 0)
	{
		f->last_errno = EINVAL;
		return UINT64_MAX;
	}
	return (uint64_t)st.st_size;
}

static dd_status file_read_at(void* ctx, uint64_t offset, dd_slice_u8 out, size_t* got)
{
	os_file* f = (os_file*)ctx;
	size_t done = 0;
	*got = 0;
	if (offset > (uint64_t)INT64_MAX - out.len)
	{
		return DD_TOO_LARGE;
	}
	while (done < out.len)
	{
		ssize_t n = pread(f->fd, out.p + done, out.len - done, (off_t)(offset + done));
		if (n < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			f->last_errno = errno;
			*got = done;
			return DD_IO;
		}
		if (n == 0)
		{
			break;
		}
		done += (size_t)n;
	}
	*got = done;
	return DD_OK;
}

static dd_status file_write_at(void* ctx, uint64_t offset, dd_view_u8 data)
{
	os_file* f = (os_file*)ctx;
	size_t done = 0;
	if (offset > (uint64_t)INT64_MAX - data.len)
	{
		return DD_TOO_LARGE;
	}
	while (done < data.len)
	{
		ssize_t n = pwrite(f->fd, data.p + done, data.len - done, (off_t)(offset + done));
		if (n < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			f->last_errno = errno;
			return os_status(f->last_errno);
		}
		if (n == 0)
		{
			f->last_errno = EIO;
			return DD_IO;
		}
		done += (size_t)n;
	}
	return DD_OK;
}

static dd_status file_resize(void* ctx, uint64_t size)
{
	os_file* f = (os_file*)ctx;
	if (size > (uint64_t)INT64_MAX)
	{
		return DD_TOO_LARGE;
	}
	if (ftruncate(f->fd, (off_t)size) != 0)
	{
		f->last_errno = errno;
		return os_status(f->last_errno);
	}
	return DD_OK;
}

static dd_status file_flush(void* ctx)
{
	os_file* f = (os_file*)ctx;
#if defined(__APPLE__)
	int r = fsync(f->fd);
#else
	int r = fdatasync(f->fd);
#endif
	if (r != 0)
	{
		f->last_errno = errno;
		return DD_IO;
	}
	return DD_OK;
}

/* path, NUL-terminated, in *out of path.len + 1 bytes from the allocator. */
static dd_status os_path(const cdb_os* os, dd_string path, char** out, dd_error* error)
{
	char* p;
	if (path.p == NULL || path.len == 0 || path.len == SIZE_MAX)
	{
		return dd_fail(error, DD_INVALID_ARGUMENT, dd_string_cstr("the path is missing or too long"));
	}
	if (memchr(path.p, 0, path.len) != NULL)
	{
		return dd_fail(error, DD_INVALID_ARGUMENT, dd_string_cstr("a path must not hold a NUL"));
	}
	p = (char*)dd_alloc(os->alloc, path.len + 1);
	if (p == NULL)
	{
		return dd_fail(error, DD_NO_MEMORY, dd_string_cstr("the allocator refused a path"));
	}
	memcpy(p, path.p, path.len);
	p[path.len] = '\0';
	*out = p;
	return DD_OK;
}

static dd_status stage_open(const cdb_os* os, const char* name, os_file* f, dd_error* error)
{
	struct stat info;
	const char* slash = strrchr(name, '/');
	size_t prefix = slash != NULL ? (size_t)(slash - name) + 1 : 0;
	uint32_t pid = (uint32_t)getpid();
	int code = EEXIST;
	uint32_t i;
	if (lstat(name, &info) == 0)
	{
		return os_fail(error, EEXIST, "the backup destination already exists");
	}
	if (errno != ENOENT)
	{
		return os_fail(error, errno, "the backup destination could not be checked");
	}
	if (!dd_add_size(prefix, 40, &f->stage_bytes))
	{
		return dd_fail(error, DD_TOO_LARGE, dd_string_cstr("the staging path is too long"));
	}
	f->stage = (char*)dd_alloc(os->alloc, f->stage_bytes);
	if (f->stage == NULL)
	{
		return dd_fail(error, DD_NO_MEMORY, dd_string_cstr("the allocator refused the staging path"));
	}
	memcpy(f->stage, name, prefix);
	for (i = 0; i < 128 && code == EEXIST; ++i)
	{
		(void)snprintf(f->stage + prefix, 40, ".candledb-%08" PRIx32 "-%08" PRIx32 ".tmp", pid, i);
		if (strcmp(f->stage, name) == 0)
		{
			continue;
		}
		do
		{
			f->fd = open(f->stage, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			code = errno;
		} while (f->fd < 0 && code == EINTR);
		if (f->fd >= 0)
		{
			return DD_OK;
		}
	}
	dd_free(os->alloc, f->stage, f->stage_bytes);
	return os_fail(error, code, "the backup staging file could not be created");
}

static dd_status host_open(void* ctx, dd_string path, cdb_open_mode mode, cdb_file* out, dd_error* error)
{
	cdb_os* os = (cdb_os*)ctx;
	char* name = NULL;
	int flags = O_RDONLY;
	os_file* f;
	dd_status s;
	switch (mode)
	{
	case CDB_OPEN_READ: flags = O_RDONLY; break;
	case CDB_OPEN_WRITE: flags = O_RDWR | O_CREAT; break;
	case CDB_OPEN_STAGE: break;
	}
	s = os_path(os, path, &name, error);
	if (s != DD_OK)
	{
		return s;
	}
	f = (os_file*)dd_alloc(os->alloc, sizeof(os_file));
	if (f == NULL)
	{
		dd_free(os->alloc, name, path.len + 1);
		return dd_fail(error, DD_NO_MEMORY, dd_string_cstr("the allocator refused a file's state"));
	}
	memset(f, 0, sizeof *f);
	if (mode == CDB_OPEN_STAGE)
	{
		s = stage_open(os, name, f, error);
	}
	else
	{
		int code;
		struct stat info;
		do
		{
			f->fd = open(name, flags | O_CLOEXEC, 0644);
			code = errno;
		} while (f->fd < 0 && code == EINTR);
		if (f->fd < 0)
		{
			s = os_fail(error, code, "the file could not be opened");
		}
		else if (fstat(f->fd, &info) == 0 && S_ISDIR(info.st_mode))
		{
			(void)close(f->fd);
			s = dd_fail(error, DD_IS_DIRECTORY, dd_string_cstr("the path names a folder"));
		}
	}
	dd_free(os->alloc, name, path.len + 1);
	if (s != DD_OK)
	{
		dd_free(os->alloc, f, sizeof *f);
		return s;
	}
	memset(out, 0, sizeof *out);
	out->reader.size = file_size;
	out->reader.read_at = file_read_at;
	out->reader.ctx = f;
	if (mode != CDB_OPEN_READ)
	{
		out->writer.write_at = file_write_at;
		out->writer.resize = file_resize;
		out->writer.flush = file_flush;
		out->writer.ctx = f;
	}
	out->handle = f;
	return DD_OK;
}

static void host_close(void* ctx, cdb_file* file)
{
	cdb_os* os = (cdb_os*)ctx;
	os_file* f = (os_file*)file->handle;
	if (f == NULL)
	{
		return;
	}
	if (f->stage != NULL)
	{
		(void)unlink(f->stage);
		dd_free(os->alloc, f->stage, f->stage_bytes);
	}
	(void)close(f->fd);
	dd_free(os->alloc, f, sizeof(os_file));
	memset(file, 0, sizeof *file);
}

static int lock_file(int fd, bool unlock, bool exclusive)
{
#if defined(F_OFD_SETLKW)
	struct flock fl;
	memset(&fl, 0, sizeof fl);
	fl.l_type = (short)(unlock ? F_UNLCK : exclusive ? F_WRLCK : F_RDLCK);
	fl.l_whence = SEEK_SET;
	fl.l_start = (off_t)LOCK_OFFSET;
	fl.l_len = 1;
	return fcntl(fd, unlock ? F_OFD_SETLK : F_OFD_SETLKW, &fl);
#else
	return flock(fd, unlock ? LOCK_UN : exclusive ? LOCK_EX : LOCK_SH);
#endif
}

static dd_status host_lock(void* ctx, const cdb_file* file, bool exclusive)
{
	os_file* f = (os_file*)file->handle;
	(void)ctx;
	for (;;)
	{
		if (lock_file(f->fd, false, exclusive) == 0)
		{
			return DD_OK;
		}
		if (errno != EINTR)
		{
			f->last_errno = errno;
			return DD_IO;
		}
	}
}

static void host_unlock(void* ctx, const cdb_file* file)
{
	os_file* f = (os_file*)file->handle;
	(void)ctx;
	while (lock_file(f->fd, true, false) != 0 && errno == EINTR)
	{
	}
}

static dd_status host_publish(void* ctx, const cdb_file* staged, dd_string path, dd_error* error)
{
	const cdb_os* os = (const cdb_os*)ctx;
	const os_file* f = (const os_file*)staged->handle;
	char* name = NULL;
	dd_status s = os_path(os, path, &name, error);
	if (s == DD_OK)
	{
		if (link(f->stage, name) != 0)
		{
			s = os_fail(error, errno, "the backup could not be published");
		}
		dd_free(os->alloc, name, path.len + 1);
	}
	return s;
}

static uint32_t host_os_error(void* ctx, const cdb_file* file)
{
	const os_file* f = (const os_file*)file->handle;
	(void)ctx;
	return f != NULL && f->last_errno > 0 ? (uint32_t)f->last_errno : 0;
}

static void host_sleep_ms(void* ctx, uint32_t ms)
{
	struct timespec wait;
	struct timespec left;
	(void)ctx;
	wait.tv_sec = (time_t)(ms / 1000);
	wait.tv_nsec = (long)((ms % 1000) * UINT32_C(1000000));
	while (nanosleep(&wait, &left) != 0 && errno == EINTR)
	{
		wait = left;
	}
}

cdb_host cdb_os_host(cdb_os* os)
{
	cdb_host host;
	host.open = host_open;
	host.close = host_close;
	host.lock = host_lock;
	host.unlock = host_unlock;
	host.publish = host_publish;
	host.os_error = host_os_error;
	host.sleep_ms = host_sleep_ms;
	host.ctx = os;
	return host;
}

dd_status cdb_os_remove(cdb_os* os, dd_string path, dd_error* error)
{
	char* name = NULL;
	int r;
	int code;
	dd_status s = os_path(os, path, &name, error);
	if (s != DD_OK)
	{
		return s;
	}
	r = unlink(name);
	code = errno;
	dd_free(os->alloc, name, path.len + 1);
	if (r != 0)
	{
		return os_fail(error, code, "the file could not be removed");
	}
	return DD_OK;
}
