/* cdb_crc_sse42.c - CRC-32C with SSE4.2's crc32 instruction. Fenced: SIMD intrinsics, x86-64 only.
   SPDX-License-Identifier: MIT

   The engine is compiled for the x86-64 baseline, which has no SSE4.2; this file alone is compiled with it, and is
   called only where cdb_crc32c_hw_present (cdb_cpu_x64.c) found the instruction. cdb_crc32c_soft is its twin, and the
   tests hold the two to each other. */

#include "cdb_base.h"

#include <nmmintrin.h>

uint32_t cdb_crc32c_hw(dd_view_u8 bytes)
{
	uint64_t wide = UINT64_C(0xFFFFFFFF);
	uint32_t crc;
	size_t i = 0;
	for (; bytes.len - i >= 8; i += 8)
	{
		uint64_t word;
		memcpy(&word, bytes.p + i, 8);
		wide = _mm_crc32_u64(wide, word);
	}
	crc = (uint32_t)wide;
	for (; i < bytes.len; ++i)
	{
		crc = _mm_crc32_u8(crc, bytes.p[i]);
	}
	return ~crc;
}
