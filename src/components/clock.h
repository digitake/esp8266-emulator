// CPU / APB clock tree: boot at 52 MHz (26 MHz crystal x2), PLL via the BBPLL I2C registers (block 0x67, host 4, regs 1 and 2),
// DPORT CLK_CTL bit 0 doubles the CPU only. Settings and their clocks come from cnlohr/nosdk8266 and the hwtest14 capture.
#pragma once
#include <stdint.h>

void clock_reset(int keep_pll);                 // soc reset: the PLL registers survive a software reset (keep_pll), DPORT x2 does not
void clock_pll_write(uint32_t reg, uint32_t value);   // rom_i2c_writeReg(0x67, 4, reg, value) as seen by the CPU
void clock_set_x2(int on);                       // DPORT_CLKCTL bit 0
void clock_set_reset_khz(uint32_t khz);          // clock before any PLL setting: 52000 (hardware) or 80000 (default, what the SDK leaves)
uint32_t clock_pll_reg(uint32_t reg);
