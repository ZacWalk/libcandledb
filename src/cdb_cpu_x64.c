/* cdb_cpu_x64.c - whether the processor has SSE4.2's crc32 instruction, asked with CPUID. Fenced: the compilers'
   intrinsics, and the #if that chooses between them; x86-64 only, and compiled for the x86-64 baseline as the engine
   is, so it runs on any processor and decides whether cdb_crc_sse42.c may.
   SPDX-License-Identifier: MIT */

#include "cdb_base.h"

#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif

bool cdb_crc32c_hw_present(void)
{
#if defined(_MSC_VER)
	int regs[4] = {0, 0, 0, 0}; /* __cpuid's own type: EAX, EBX, ECX, EDX */
	__cpuid(regs, 1);
	return ((uint32_t)regs[2] & (UINT32_C(1) << 20)) != 0; /* ECX bit 20: SSE4.2 */
#else
	unsigned int eax = 0; /* <cpuid.h>'s own type */
	unsigned int ebx = 0;
	unsigned int ecx = 0;
	unsigned int edx = 0;
	if (__get_cpuid(1u, &eax, &ebx, &ecx, &edx) == 0)
	{
		return false;
	}
	return ((uint32_t)ecx & (UINT32_C(1) << 20)) != 0; /* ECX bit 20: SSE4.2 */
#endif
}
