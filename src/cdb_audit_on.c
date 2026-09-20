/* cdb_audit_on.c - the audit build's hook: every mutating call ends with the structural audit.
   SPDX-License-Identifier: MIT */

#include "cdb_base.h"

#include <inttypes.h>
#include <stdio.h>

void cdb_audit(const cdb_db* db, const char* where)
{
	dd_error first;
	uint32_t problems;
	char what[512];
	first.status = DD_OK;
	first.text[0] = '\0';
	problems = cdb_debug_check(db, &first);
	if (problems != 0)
	{
		(void)snprintf(what, sizeof what, "%" PRIu32 " invariant failure(s) after %s: %s", problems, where, first.text);
		cdb_trap(what, __FILE__, __LINE__);
	}
}
