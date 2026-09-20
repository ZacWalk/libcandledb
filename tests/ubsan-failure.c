/* ubsan-failure.c - a signed overflow, which a sanitizer run must report and fail on (tests/ubsan-failure.cmake).
   SPDX-License-Identifier: MIT */

#include <stdint.h>

int main(void)
{
	volatile int32_t maximum = INT32_MAX;
	volatile int32_t overflow = maximum + 1;
	(void)overflow;
	return 0;
}
