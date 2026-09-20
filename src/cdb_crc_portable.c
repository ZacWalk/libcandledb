/* cdb_crc_portable.c - CRC-32C where the build has no CRC instruction: the reference, table-driven, alone.
   SPDX-License-Identifier: MIT */

#include "cdb_base.h"

bool cdb_crc32c_hw_present(void)
{
	return false;
}

uint32_t cdb_crc32c_hw(dd_view_u8 bytes)
{
	return cdb_crc32c_soft(bytes);
}
