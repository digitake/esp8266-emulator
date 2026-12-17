// Hardware watchdog (window 0x60000900).
#pragma once
#include <stdint.h>

#define WDT_OFF 0x900u
#define WDT_END 0x918u                       // last register (inclusive)

void     wdt_reset(void);
uint32_t wdt_read(uint32_t off);             // off relative to WDT_OFF
void     wdt_write(uint32_t off, uint32_t v);
uint64_t wdt_due(void);
void     wdt_pause(int on);
void     wdt_event(void);
