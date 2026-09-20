/* candledb_os.h - a cdb_host over the operating system: Windows, or POSIX.
   SPDX-License-Identifier: MIT

   The library itself makes no system call; this, a separate target (candledb_os), is what an application links to
   give it real files. Paths are UTF-8 on every platform: Windows receives them as UTF-16. Locks are held per handle:
   Windows LockFileEx and POSIX F_OFD_SETLKW use a byte at 1 TiB; POSIX builds without F_OFD_SETLKW use flock.
   Do not mix processes using different lock protocols on one file.
   Use a trusted destination directory for backups. POSIX publication requires hard-link support. */

#ifndef CANDLEDB_OS_H
#define CANDLEDB_OS_H

#include "candledb.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* The host's state: where each open file's handle and a path's system form come from. It must outlive every store
   and iterator using the host, and not move while they do. */
typedef struct cdb_os
{
	const dd_allocator* alloc;
} cdb_os;

/* A host over the operating system, its ctx the cdb_os. */
cdb_host cdb_os_host(cdb_os* os);

/* Removes the file at path, UTF-8: DD_NOT_FOUND when there is none. The caller must ensure no one is using it. */
dd_status cdb_os_remove(cdb_os* os, dd_string path, dd_error* error);

#ifdef __cplusplus
}
#endif

#endif
