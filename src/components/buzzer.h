// Virtual buzzers (active and passive) listening to the GPIO levels.
#pragma once
#include <stdint.h>

void soc_buzzer_step(uint32_t lv);
