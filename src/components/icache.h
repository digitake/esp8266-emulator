// Flash instruction/data cache behind the 0x40200000 mapping.
#pragma once
#include <stdint.h>

uint32_t icache_ld32(uint32_t a, int *ok);
uint32_t load_fault_cause(uint32_t a);
