#include "../emu.h"
#include "clock.h"

// BBPLL runs at 1040 MHz and divides down (nosdk8266 README). PLL base clock (= APB) for the register pairs seen on hardware:
//   reg1 0x88: reg2 0x91 -> 80 MHz, 0x11 -> 115.56 MHz (README: 115.5), 0xA1 -> 173.33 MHz
//   reg1 0xC8 doubles those: 0x91 -> 160 MHz (hwtest14: APB 160 at the "320 MHz" setting); 0x11 and 0xA1 are inferred.
// CPU = base, or 2 x base with DPORT CLK_CTL bit 0 (hwtest14: 160/231/320 MHz settings have APB 80/115.5/160 MHz).
static const struct { uint8_t r1, r2; uint32_t khz; } pll_table[] = {
    { 0x88, 0x91, 80000 }, { 0x88, 0x11, 115556 }, { 0x88, 0xA1, 173333 },
    { 0xC8, 0x91, 160000 }, { 0xC8, 0x11, 231111 }, { 0xC8, 0xA1, 346667 },
};

static uint32_t reg1, reg2, base_khz, reset_khz = 52000;
static int x2;

static void apply(void)
{
    uint32_t apb = base_khz ? base_khz : reset_khz;
    cpu_set_clocks(x2 ? apb * 2 : apb, apb);
    soc_clock_changed();
}

static void pll_changed(void)
{
    for (unsigned i = 0; i < sizeof pll_table / sizeof *pll_table; i++)
        if (pll_table[i].r1 == reg1 && pll_table[i].r2 == reg2) { base_khz = pll_table[i].khz; apply(); return; }
    // a pair not seen on hardware (including the half-written states between the two register writes): keep the clock
}

void clock_set_reset_khz(uint32_t khz) { reset_khz = khz; }

void clock_reset(int keep_pll)
{
    if (!keep_pll) { reg1 = reg2 = 0; base_khz = 0; }
    x2 = 0;
    apply();
}

void clock_pll_write(uint32_t reg, uint32_t value)
{
    if (reg == 1) reg1 = value & 0xFF; else if (reg == 2) reg2 = value & 0xFF; else return;
    pll_changed();
}

uint32_t clock_pll_reg(uint32_t reg) { return reg == 1 ? reg1 : reg == 2 ? reg2 : 0; }

void clock_set_x2(int on)
{
    if (on == x2) return;
    x2 = on;
    apply();
}
