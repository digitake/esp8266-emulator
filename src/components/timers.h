// FRC1 (countdown, level/NMI interrupt) and FRC2 (free running with alarm), window 0x60000600.
#pragma once
#include <stdint.h>

void     timers_reset(void);
void     timers_clock_changed(void);
uint32_t timer_read(uint32_t off);           // off relative to 0x600
void     timer_write(uint32_t off, uint32_t v);
uint64_t timers_due(void);
void     timers_event(uint64_t now);
