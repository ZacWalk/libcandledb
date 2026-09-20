/* cdb_audit_off.c - the ordinary build's hook, which does nothing.
   SPDX-License-Identifier: MIT */

#include "cdb_base.h"

void cdb_audit(const cdb_db* db, const char* where)
{
	(void)db;
	(void)where;
}
