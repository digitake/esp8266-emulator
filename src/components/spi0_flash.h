// SPI0: the flash controller (window 0x60000200) and the host-side flash image accessors.
#pragma once
#include <stdint.h>

#define SPI0           (0x200 / 4)           // word index of SPI0 in peri[]
#define SPI0_CTRL_REG  (SPI0 + 2)
#define SPI0_USER_REG  (SPI0 + 7)
#define SPI0_CLOCK_REG (SPI0 + 6)           // 0x60000218, SPI_CLOCK

void spi0_reset(void);                       // after the peri[] backing store was cleared
void spi0_icache_read(uint32_t flash_off, uint8_t *dst, uint32_t n, uint64_t start_tick, uint32_t ticks_per_clk);

// APB clocks per SPI0 (flash) clock. Once the guest has written SPI_CLOCK (bit 31 CLK_EQU_SYSCLK = /1, else
// (CLKDIV_PRE bits 30:18 + 1) * (CLKCNT_N bits 17:12 + 1), e.g. 0x1001 = /2, 0x2002 = /3, 0x3003 = /4) it sets the flash clock;
// before that the divider the boot ROM left in SPI_CTRL (from the image header) applies.
uint32_t spi0_clock_div(void);
