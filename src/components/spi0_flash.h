// SPI0: the flash controller (window 0x60000200) and the host-side flash image accessors.
#pragma once
#include <stdint.h>

#define SPI0           (0x200 / 4)           // word index of SPI0 in peri[]
#define SPI0_CTRL_REG  (SPI0 + 2)
#define SPI0_USER_REG  (SPI0 + 7)

void spi0_reset(void);                       // after the peri[] backing store was cleared
void spi0_icache_read(uint32_t flash_off, uint8_t *dst, uint32_t n, uint64_t start_tick, uint32_t ticks_per_clk);
