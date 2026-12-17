// 8-channel logic analyzer ring buffer listening to the GPIO levels.
#pragma once
#include <stdint.h>

void soc_la_step(uint32_t gpio_levels, uint32_t changed);
