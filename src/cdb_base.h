/* cdb_base.h - what libcandledb's own files share: the trap, the checksum, the audit and the hooks its tests reach.
   Not part of the public API.
   SPDX-License-Identifier: MIT */

#ifndef CDB_BASE_H
#define CDB_BASE_H

#include "candledb.h"

/* A broken invariant: a bug, never malformed input. Reports what failed and where, then stops the program. */
_Noreturn void cdb_trap(const char* what, const char* file, int line);

#define CDB_CHECK(condition) ((condition) ? (void)0 : cdb_trap(#condition, __FILE__, __LINE__))

/* CRC-32C (Castagnoli) of bytes. The table-driven soft one is the reference. The hw one is the processor's
   instruction - SSE4.2's on x64 (cdb_crc_sse42.c) - and runs only where cdb_crc32c_hw_present, which asks the
   processor (cdb_cpu_x64.c), says it has it: a store asks once, as it opens, and uses the table otherwise. Where the
   build has no instruction (cdb_crc_portable.c), it is never present and hw is the reference. The two must agree bit
   for bit, or a file written on one machine is unreadable on another. */
uint32_t cdb_crc32c_soft(dd_view_u8 bytes);
bool cdb_crc32c_hw_present(void);
uint32_t cdb_crc32c_hw(dd_view_u8 bytes);

/* The structural audit (docs/design.md#tests): walks the parts of a handle that never reach the file - the cache slots,
   the page-id hash table, pin counts and transaction flags - where a leak shows up much later as an unrelated
   DD_LIMIT. Call it only when no operation is in flight. Returns the number of problems; the first is described in
   *first, which may be null. A null db is one problem. */
uint32_t cdb_debug_check(const cdb_db* db, dd_error* first);

/* Test hooks: hold a page pinned in the cache, as a leaked pin would, dirty too when asked, and let it go. The suites
   use them to show verify a cache whose slots are taken. false when the cache cannot give the page. */
bool cdb_debug_hold(cdb_db* db, uint32_t page_id, bool dirty);
void cdb_debug_unpin(cdb_db* db, uint32_t page_id);

/* Called at the end of every call that mutates the store: the audit build (cdb_audit_on.c) runs cdb_debug_check and
   traps on a problem, so a leaked pin fails the call that leaked it; the ordinary build (cdb_audit_off.c) does
   nothing. */
void cdb_audit(const cdb_db* db, const char* where);

#endif
