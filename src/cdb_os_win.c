/* cdb_os_win.c - candledb_os.h on Windows. Fenced: the Windows API.
   SPDX-License-Identifier: MIT

   Paths arrive as UTF-8 and go to the wide API as UTF-16; a path that is not valid UTF-8 goes to the ANSI API as it
   is, so a caller still passing code-page paths keeps working. Each open file's state, and a path's system form, come
   from the cdb_os's allocator. */

#include "candledb_os.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <inttypes.h>
#include <stdio.h>

/* The cooperating handles' lock byte. */
static const uint64_t LOCK_OFFSET = UINT64_C(1) << 40;

typedef struct os_file
{
	HANDLE handle;
	DWORD last_error; /* GetLastError() after the last call on it that failed */
	void* stage;
	size_t stage_bytes;
	size_t stage_dir_len;
	bool stage_wide;
	bool published;
} os_file;

static dd_status os_status(DWORD code)
{
	switch (code)
	{
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND: return DD_NOT_FOUND;
	case ERROR_ACCESS_DENIED:
	case ERROR_SHARING_VIOLATION:
	case ERROR_LOCK_VIOLATION:
	case ERROR_WRITE_PROTECT: return DD_ACCESS_DENIED;
	case ERROR_FILE_EXISTS:
	case ERROR_ALREADY_EXISTS: return DD_EXISTS;
	case ERROR_DISK_FULL:
	case ERROR_HANDLE_DISK_FULL:
	case ERROR_DISK_QUOTA_EXCEEDED: return DD_LIMIT;
	case ERROR_FILENAME_EXCED_RANGE: return DD_TOO_LARGE;
	default: return DD_IO;
	}
}

static dd_status os_fail(dd_error* error, DWORD code, const char* what)
{
	char text[128];
	(void)snprintf(text, sizeof text, "%s (system error %" PRIu32 ")", what, (uint32_t)code);
	return dd_fail(error, os_status(code), dd_string_cstr(text));
}

static void os_overlapped(OVERLAPPED* ov, uint64_t offset)
{
	memset(ov, 0, sizeof *ov);
	ov->Offset = (DWORD)(offset & UINT64_C(0xFFFFFFFF));
	ov->OffsetHigh = (DWORD)(offset >> 32);
}

static uint64_t file_size(void* ctx)
{
	os_file* f = (os_file*)ctx;
	LARGE_INTEGER size;
	if (!GetFileSizeEx(f->handle, &size))
	{
		f->last_error = GetLastError();
		return UINT64_MAX;
	}
	if (size.QuadPart < 0)
	{
		f->last_error = ERROR_INVALID_PARAMETER;
		return UINT64_MAX;
	}
	return (uint64_t)size.QuadPart;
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
		OVERLAPPED ov;
		DWORD want = out.len - done > (size_t)0x40000000 ? (DWORD)0x40000000 : (DWORD)(out.len - done);
		DWORD read = 0;
		os_overlapped(&ov, offset + done);
		if (!ReadFile(f->handle, out.p + done, want, &read, &ov))
		{
			DWORD code = GetLastError();
			if (code == ERROR_HANDLE_EOF)
			{
				break;
			}
			f->last_error = code;
			*got = done;
			return DD_IO;
		}
		if (read == 0)
		{
			break;
		}
		done += read;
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
		OVERLAPPED ov;
		DWORD want = data.len - done > (size_t)0x40000000 ? (DWORD)0x40000000 : (DWORD)(data.len - done);
		DWORD wrote = 0;
		os_overlapped(&ov, offset + done);
		if (!WriteFile(f->handle, data.p + done, want, &wrote, &ov))
		{
			f->last_error = GetLastError();
			return os_status(f->last_error);
		}
		if (wrote == 0)
		{
			f->last_error = ERROR_WRITE_FAULT;
			return DD_IO;
		}
		done += wrote;
	}
	return DD_OK;
}

static dd_status file_resize(void* ctx, uint64_t size)
{
	os_file* f = (os_file*)ctx;
	FILE_END_OF_FILE_INFO info;
	if (size > (uint64_t)INT64_MAX)
	{
		return DD_TOO_LARGE;
	}
	info.EndOfFile.QuadPart = (LONGLONG)size;
	if (!SetFileInformationByHandle(f->handle, FileEndOfFileInfo, &info, sizeof info))
	{
		f->last_error = GetLastError();
		return os_status(f->last_error);
	}
	return DD_OK;
}

static dd_status file_flush(void* ctx)
{
	os_file* f = (os_file*)ctx;
	if (!FlushFileBuffers(f->handle))
	{
		f->last_error = GetLastError();
		return DD_IO;
	}
	return DD_OK;
}

/* path as the system takes it: UTF-16, or for bytes that are not UTF-8, the bytes themselves. Either way
   NUL-terminated, in *out of *bytes from the allocator. */
static dd_status os_path(const cdb_os* os, dd_string path, void** out, size_t* bytes, bool* wide, dd_error* error)
{
	int n;
	uint8_t* p;
	if (path.p == NULL || path.len == 0 || path.len > (size_t)INT32_MAX - 1)
	{
		(void)dd_fail(error, DD_INVALID_ARGUMENT, dd_string_cstr("a path must have 1 to 2^31 bytes"));
		return DD_INVALID_ARGUMENT;
	}
	if (memchr(path.p, 0, path.len) != NULL)
	{
		(void)dd_fail(error, DD_INVALID_ARGUMENT, dd_string_cstr("a path must not hold a NUL"));
		return DD_INVALID_ARGUMENT;
	}
	n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)path.p, (int)path.len, NULL, 0);
	*wide = n > 0;
	*bytes = *wide ? ((size_t)n + 1) * sizeof(wchar_t) : path.len + 1;
	p = (uint8_t*)dd_alloc(os->alloc, *bytes);
	if (p == NULL)
	{
		(void)dd_fail(error, DD_NO_MEMORY, dd_string_cstr("the allocator refused a path"));
		return DD_NO_MEMORY;
	}
	if (*wide)
	{
		wchar_t* w = (wchar_t*)(void*)p;
		(void)MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)path.p, (int)path.len, w, n);
		w[n] = 0;
	}
	else
	{
		memcpy(p, path.p, path.len);
		p[path.len] = 0;
	}
	*out = p;
	return DD_OK;
}

static HANDLE open_named(const void* name, bool wide, DWORD access, DWORD share, DWORD creation)
{
	return wide ? CreateFileW((const wchar_t*)name, access, share, NULL, creation, FILE_ATTRIBUTE_NORMAL, NULL)
	            : CreateFileA((const char*)name, access, share, NULL, creation, FILE_ATTRIBUTE_NORMAL, NULL);
}

static DWORD named_attributes(const void* name, bool wide)
{
	return wide ? GetFileAttributesW((const wchar_t*)name) : GetFileAttributesA((const char*)name);
}

static void stage_path_append(void* p, bool wide, size_t at, const char* suffix)
{
	size_t len = strlen(suffix);
	if (wide)
	{
		size_t i;
		for (i = 0; i < len; ++i)
		{
			((wchar_t*)p)[at + i] = (wchar_t)(uint8_t)suffix[i];
		}
		((wchar_t*)p)[at + len] = L'\0';
	}
	else
	{
		memcpy((char*)p + at, suffix, len + 1);
	}
}

static void stage_remove_dir(const cdb_os* os, os_file* f)
{
	stage_path_append(f->stage, f->stage_wide, f->stage_dir_len, "");
	if (f->stage_wide)
	{
		(void)RemoveDirectoryW((const wchar_t*)f->stage);
	}
	else
	{
		(void)RemoveDirectoryA((const char*)f->stage);
	}
	dd_free(os->alloc, f->stage, f->stage_bytes);
}

static dd_status stage_open(const cdb_os* os, const void* name, bool wide, os_file* f, dd_error* error)
{
	size_t prefix = 0;
	size_t unit = wide ? sizeof(wchar_t) : 1;
	size_t chars = 0;
	DWORD code;
	uint32_t pid = (uint32_t)GetCurrentProcessId();
	uint32_t attempt;
	if (named_attributes(name, wide) != INVALID_FILE_ATTRIBUTES)
	{
		return os_fail(error, ERROR_ALREADY_EXISTS, "the backup destination already exists");
	}
	code = GetLastError();
	if (code != ERROR_FILE_NOT_FOUND)
	{
		return os_fail(error, code, "the backup destination could not be checked");
	}
	for (;; ++chars)
	{
		uint32_t ch = wide ? ((const wchar_t*)name)[chars] : ((const uint8_t*)name)[chars];
		if (ch == 0)
		{
			break;
		}
		if (ch == '\\' || ch == '/' || (chars == 1 && ch == ':'))
		{
			prefix = chars + 1;
		}
	}
	if (!dd_add_size(prefix, 48, &chars) || !dd_mul_size(chars, unit, &f->stage_bytes))
	{
		return dd_fail(error, DD_TOO_LARGE, dd_string_cstr("the staging path is too long"));
	}
	f->stage = dd_alloc(os->alloc, f->stage_bytes);
	if (f->stage == NULL)
	{
		return dd_fail(error, DD_NO_MEMORY, dd_string_cstr("the allocator refused the staging path"));
	}
	f->stage_wide = wide;
	memcpy(f->stage, name, prefix * unit);
	code = ERROR_ALREADY_EXISTS;
	/* A separate directory keeps even a Windows short-name alias from exposing the staged file at the final path. */
	for (attempt = 0; attempt < 128 && code == ERROR_ALREADY_EXISTS; ++attempt)
	{
		char suffix[32];
		(void)snprintf(suffix, sizeof suffix, ".candledb-%08" PRIx32 "-%08" PRIx32, pid, attempt);
		stage_path_append(f->stage, wide, prefix, suffix);
		if (wide ? CreateDirectoryW((const wchar_t*)f->stage, NULL) : CreateDirectoryA((const char*)f->stage, NULL))
		{
			f->stage_dir_len = prefix + strlen(suffix);
			stage_path_append(f->stage, wide, f->stage_dir_len, "\\copy.cdb");
			f->handle = open_named(f->stage, wide, GENERIC_READ | GENERIC_WRITE | DELETE,
			                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, CREATE_NEW);
			if (f->handle != INVALID_HANDLE_VALUE)
			{
				return DD_OK;
			}
			code = GetLastError();
			stage_remove_dir(os, f);
			return os_fail(error, code, "the backup staging file could not be opened");
		}
		code = GetLastError();
	}
	dd_free(os->alloc, f->stage, f->stage_bytes);
	return os_fail(error, code, "the backup staging directory could not be made");
}

static dd_status host_open(void* ctx, dd_string path, cdb_open_mode mode, cdb_file* out, dd_error* error)
{
	cdb_os* os = (cdb_os*)ctx;
	const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
	DWORD access = GENERIC_READ;
	DWORD creation = OPEN_EXISTING;
	void* name = NULL;
	size_t name_bytes = 0;
	bool wide = false;
	os_file* f;
	dd_status s;
	switch (mode)
	{
	case CDB_OPEN_READ:
		access = GENERIC_READ;
		creation = OPEN_EXISTING;
		break;
	case CDB_OPEN_WRITE:
		access = GENERIC_READ | GENERIC_WRITE;
		creation = OPEN_ALWAYS;
		break;
	case CDB_OPEN_STAGE: break;
	}
	s = os_path(os, path, &name, &name_bytes, &wide, error);
	if (s != DD_OK)
	{
		return s;
	}
	f = (os_file*)dd_alloc(os->alloc, sizeof(os_file));
	if (f == NULL)
	{
		dd_free(os->alloc, name, name_bytes);
		return dd_fail(error, DD_NO_MEMORY, dd_string_cstr("the allocator refused a file's state"));
	}
	memset(f, 0, sizeof *f);
	if (mode == CDB_OPEN_STAGE)
	{
		s = stage_open(os, name, wide, f, error);
	}
	else
	{
		DWORD attributes = named_attributes(name, wide);
		if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
		{
			s = dd_fail(error, DD_IS_DIRECTORY, dd_string_cstr("the path names a folder"));
		}
		else
		{
			f->handle = open_named(name, wide, access, share, creation);
			if (f->handle == INVALID_HANDLE_VALUE)
			{
				s = os_fail(error, GetLastError(), "the file could not be opened");
			}
		}
	}
	dd_free(os->alloc, name, name_bytes);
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
	if (f->stage != NULL && !f->published)
	{
		FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
		(void)SetFileInformationByHandle(f->handle, FileDispositionInfo, &disposition, sizeof disposition);
	}
	CloseHandle(f->handle);
	if (f->stage != NULL)
	{
		stage_remove_dir(os, f);
	}
	dd_free(os->alloc, f, sizeof(os_file));
	memset(file, 0, sizeof *file);
}

static dd_status host_lock(void* ctx, const cdb_file* file, bool exclusive)
{
	os_file* f = (os_file*)file->handle;
	OVERLAPPED ov;
	(void)ctx;
	os_overlapped(&ov, LOCK_OFFSET);
	if (!LockFileEx(f->handle, exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0, 0, 1, 0, &ov))
	{
		f->last_error = GetLastError();
		return DD_IO;
	}
	return DD_OK;
}

static void host_unlock(void* ctx, const cdb_file* file)
{
	os_file* f = (os_file*)file->handle;
	OVERLAPPED ov;
	(void)ctx;
	os_overlapped(&ov, LOCK_OFFSET);
	(void)UnlockFileEx(f->handle, 0, 1, 0, &ov);
}

static dd_status host_publish(void* ctx, const cdb_file* staged, dd_string path, dd_error* error)
{
	const cdb_os* os = (const cdb_os*)ctx;
	os_file* f = (os_file*)staged->handle;
	void* name = NULL;
	size_t bytes = 0;
	bool wide = false;
	dd_status s = os_path(os, path, &name, &bytes, &wide, error);
	if (s == DD_OK)
	{
		BOOL moved = wide ? MoveFileExW((const wchar_t*)f->stage, (const wchar_t*)name, MOVEFILE_WRITE_THROUGH)
		                  : MoveFileExA((const char*)f->stage, (const char*)name, MOVEFILE_WRITE_THROUGH);
		if (moved)
		{
			f->published = true;
		}
		else
		{
			DWORD code = GetLastError();
			if (named_attributes(name, wide) != INVALID_FILE_ATTRIBUTES)
			{
				code = ERROR_ALREADY_EXISTS;
			}
			s = os_fail(error, code, "the backup could not be published");
		}
		dd_free(os->alloc, name, bytes);
	}
	return s;
}

static uint32_t host_os_error(void* ctx, const cdb_file* file)
{
	const os_file* f = (const os_file*)file->handle;
	(void)ctx;
	return f != NULL ? (uint32_t)f->last_error : 0;
}

static void host_sleep_ms(void* ctx, uint32_t ms)
{
	(void)ctx;
	Sleep(ms);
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
	void* name = NULL;
	size_t name_bytes = 0;
	bool wide = false;
	BOOL removed;
	DWORD code;
	dd_status s = os_path(os, path, &name, &name_bytes, &wide, error);
	if (s != DD_OK)
	{
		return s;
	}
	removed = wide ? DeleteFileW((const wchar_t*)name) : DeleteFileA((const char*)name);
	code = GetLastError();
	dd_free(os->alloc, name, name_bytes);
	if (!removed)
	{
		return os_fail(error, code, "the file could not be removed");
	}
	return DD_OK;
}
