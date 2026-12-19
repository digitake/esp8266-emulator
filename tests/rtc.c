// RTC block: free-running timer, SLP_VAL match + interrupt, deep sleep entry, and what survives a reset.
#include "../src/components/clock.h"
#include "emu.h"
#include <stdio.h>
#include <string.h>

static int failures;
static uint8_t flash[4096];
#define CHECK(e) do { if (!(e)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #e); failures++; } } while (0)
#define RTC 0x60000700u
#define US(n) ((uint64_t)(n) * 160)

static void reset(void)
{
    memset(&E, 0, sizeof E);
    E.flash = flash; E.flash_size = sizeof flash;
    E.tpc = 2; E.tpc_fp = 2u<<16; E.cpu_khz = E.apb_khz = 80000; E.cpu_mhz = 80;
    E.slice_end = E.ccomp_tick = UINT64_MAX;
    cpu_reset(); clock_set_reset_khz(80000); soc_power_on(); soc_schedule();
}

int main(void)
{
    // The counter runs from power-on at the period RTC_CALIB_VALUE reports (us * 4096 per tick).
    reset();
    uint32_t cal = mem_ld32(0x60000370) & 0xFFFFF;
    CHECK(cal > 20000 && cal < 40000 && (mem_ld32(0x60000370) >> 31));
    CHECK(mem_ld32(RTC + 0x1C) == 0);
    E.tick = US(1000000);
    uint32_t n = mem_ld32(RTC + 0x1C);
    CHECK(n >= (uint32_t)(1000000ull * 4096 / cal) - 1 && n <= (uint32_t)(1000000ull * 4096 / cal) + 1);

    // SLP_VAL match: INT_ST latches, the interrupt follows INT_ENA, INT_CLR clears.
    mem_st32(RTC + 0x04, n + 100);
    CHECK(E.next_event <= E.tick + soc_rtc_ticks(100));
    mem_st32(RTC + 0x20, 1);
    E.tick += soc_rtc_ticks(99); soc_events();
    CHECK(!(E.irq_lines & (1u << INUM_RTC)));
    E.tick += soc_rtc_ticks(2); soc_events();
    CHECK(mem_ld32(RTC + 0x1C) >= n + 100);
    CHECK(mem_ld32(RTC + 0x28) & 1);
    CHECK(E.irq_lines & (1u << INUM_RTC));
    mem_st32(RTC + 0x24, 1);
    CHECK(!(E.irq_lines & (1u << INUM_RTC)));

    // Light sleep (0x744 clear, as the SDK's modem sleep leaves it) neither resets nor stops: no-op without a radio.
    mem_st32(RTC + 0x04, mem_ld32(RTC + 0x1C) + 1000);
    mem_st32(RTC + 0x08, 1u << 20);
    CHECK(!(mem_ld32(RTC + 0x08) & (1u << 20)));

    // Deep sleep: SLP_VAL ahead -> timed wake at the matching tick.
    uint32_t now = mem_ld32(RTC + 0x1C);
    mem_st32(RTC + 0x04, now + 150000);          // 1 s
    mem_st32(RTC + 0x30, 0xCAFE);                // scratch
    mem_rtc[0] = 0x5A;
    uint64_t t0 = E.tick;
    mem_st32(RTC + 0x44, 0x20);                  // what system_deep_sleep_instant() sets before sleeping
    if (!setjmp(E.reset_jmp)) { mem_st32(RTC + 0x08, 1u << 20); CHECK(0); }
    else {
        CHECK(E.sleep_wake_tick != UINT64_MAX);
        uint64_t d = E.sleep_wake_tick - t0;
        CHECK(d > US(990000) && d < US(1100000));
        // reset keeps the RTC domain; RAM and peripheral registers are lost
        mem_dram[0] = 7;
        uint32_t before = mem_ld32(RTC + 0x1C);
        E.tick = E.sleep_wake_tick; soc_reset(true);
        CHECK(mem_ld32(RTC + 0x1C) >= before + 149000);
        CHECK(mem_ld32(RTC + 0x30) == 0xCAFE && mem_rtc[0] == 0x5A && mem_dram[0] == 0);
        CHECK(!(mem_ld32(RTC + 0x08) & (1u << 20)));
    }

    // deepSleep(0): SLP_VAL not ahead of the counter -> asleep until reset. Same when GPIO16 is not wired to RST.
    mem_st32(RTC + 0x04, mem_ld32(RTC + 0x1C));
    if (!setjmp(E.reset_jmp)) mem_st32(RTC + 0x08, 1u << 20); else CHECK(E.sleep_wake_tick == UINT64_MAX);
    mem_st32(RTC + 0x04, mem_ld32(RTC + 0x1C) + 1000);
    E.rtc_unwired = 1;
    if (!setjmp(E.reset_jmp)) mem_st32(RTC + 0x08, 1u << 20); else CHECK(E.sleep_wake_tick == UINT64_MAX);
    E.rtc_unwired = 0;

    // A power cycle restarts the counter and clears the scratch registers.
    E.tick += US(5000000);
    soc_power_on();
    CHECK(mem_ld32(RTC + 0x1C) == 0 && mem_ld32(RTC + 0x30) == 0);

    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    puts("rtc ok");
    return 0;
}
