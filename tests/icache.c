// Flash instruction cache: Cache_Read_Enable/Disable register effects, miss stalls, the cache living in IRAM blocks,
// and flash being unreadable while the cache is off.
#include "../src/components/clock.h"
#include "emu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(e) do { if (!(e)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #e); failures++; } } while (0)

#define FN_OFF   0x1000u                  // flash offset of the test function
#define FN_ADDR  (FLASHMAP_BASE + FN_OFF)
#define SET_OF(a) ((((a) - FLASHMAP_BASE) >> 5) & (ICACHE_SETS - 1))

static void rom_call(uint32_t entry, uint32_t a2, uint32_t a3, uint32_t a4)
{
    C.a[0] = IRAM_BASE; C.a[2] = a2; C.a[3] = a3; C.a[4] = a4;
    rom_hle(entry);
}
static void cache_enable(uint32_t size32) { rom_call(0x40004678, 0, 0, size32); }
static void cache_disable(void) { rom_call(0x400047f0, 0, 0, 0); }

static uint32_t call_fn(uint32_t a2, uint32_t a3, uint32_t a4)
{
    uint32_t args[3] = { a2, a3, a4 };
    C.a[1] = DRAM_BASE + DRAM_SIZE - 64;
    C.pc = IRAM_BASE + 0x500;
    C.ps = PS_UM;
    E.irq_req = 0;
    E.next_event = E.slice_end = E.ccomp_tick = UINT64_MAX;
    return guest_call(FN_ADDR, 3, args);
}

int main(void)
{
    memset(&E, 0, sizeof E);
    E.tpc = 2; E.tpc_fp = 2u<<16; E.cpu_khz = E.apb_khz = 80000; E.cpu_mhz = 80;
    E.slice_end = E.ccomp_tick = UINT64_MAX;
    E.flash_size = 0x100000;
    E.flash = malloc(E.flash_size);
    memset(E.flash, 0xFF, E.flash_size);
    E.flash[0] = 0xE9; E.flash[2] = 0; E.flash[3] = 0x20;   // QIO, 40 MHz: 84 SPI clocks per line
    E.flash_mhz = 40;                                        // explicit: a header-40m image defaults to APB/4 (20 MHz), as measured on hardware
    // add a2, a2, a3; ret.n
    const uint8_t code[] = { 0x30, 0x22, 0x80, 0x0d, 0xf0 };
    memcpy(E.flash + FN_OFF, code, sizeof code);
    cpu_reset(); clock_set_reset_khz(80000); soc_power_on(); rom_init();

    // Reset: cache off, so flash is not readable (the boot ROM itself only uses SPIRead).
    CHECK(IC.model && !IC.enabled);
    CHECK(icache_fetch(FN_ADDR) == NULL && IC.fault);
    CHECK(hle_rd32(FN_ADDR) == 0 && IC.refused == 2);

    // Cache_Read_Enable(0, 0, 1): read enable, both IRAM blocks handed to the cache.
    cache_enable(1);
    CHECK(IC.enabled && IC.ways == 2);
    CHECK((hle_rd32(0x3FF0000C) & 0x101) == 0x100);
    CHECK((hle_rd32(0x3FF00024) & 0x18) == 0x18);
    CHECK(IC.miss_ticks == 84 * 4);

    // First call misses once (the function sits in one line), the second hits: the difference is one line fill.
    uint64_t m0 = IC.misses, t0 = E.tick;
    CHECK(call_fn(40, 2, 7) == 42);
    uint64_t cold = E.tick - t0;
    CHECK(IC.misses == m0 + 1);
    t0 = E.tick;
    CHECK(call_fn(40, 2, 7) == 42);
    uint64_t warm = E.tick - t0;
    CHECK(IC.misses == m0 + 1);
    CHECK(cold == warm + IC.miss_ticks);

    // The line lives in IRAM block 0x4010C000 (way 0); writing there changes the code the CPU runs, as on hardware.
    uint32_t slot = IRAM_BASE + ICACHE_WAY0_OFF + SET_OF(FN_ADDR) * ICACHE_LINE;
    CHECK(!memcmp(mem_iram + (slot - IRAM_BASE), code, sizeof code));
    hle_wr8(slot, 0x40);                             // add a2, a2, a4
    CHECK(call_fn(40, 2, 7) == 47);
    cache_disable();                                 // flushes
    CHECK(!IC.enabled);
    CHECK(icache_fetch(FN_ADDR) == NULL && IC.fault);
    cache_enable(1);
    CHECK(call_fn(40, 2, 7) == 42);                  // refilled from flash

    // 32 KiB mode: a second line in the same set goes to way 1, which is IRAM 0x40108000.., overwriting what was there.
    uint32_t alias = FN_ADDR + ICACHE_SETS * ICACHE_LINE;
    uint32_t way1 = IRAM_BASE + ICACHE_WAY1_OFF + SET_OF(FN_ADDR) * ICACHE_LINE;
    hle_wr32(way1, 0x12345678);
    m0 = IC.misses;
    CHECK(hle_rd32(alias) == 0xFFFFFFFFu && IC.misses == m0 + 1 && IC.data_misses >= 1);
    CHECK(hle_rd32(way1) == 0xFFFFFFFFu);
    CHECK(call_fn(40, 2, 7) == 42 && IC.misses == m0 + 1);   // the code line (way 0) survived

    // 16 KiB mode after a reset: one way, 0x40108000.. stays plain IRAM.
    soc_reset(false);
    cache_enable(0);
    CHECK(IC.enabled && IC.ways == 1);
    CHECK((hle_rd32(0x3FF00024) & 0x18) == 0x08);
    hle_wr32(way1, 0x12345678);
    CHECK(call_fn(40, 2, 7) == 42);
    CHECK(hle_rd32(alias) == 0xFFFFFFFFu);           // evicts the code line from the only way
    CHECK(hle_rd32(way1) == 0x12345678);
    m0 = IC.misses;
    CHECK(call_fn(40, 2, 7) == 42 && IC.misses == m0 + 1);

    // An instruction that spans two lines is fetched from both.
    const uint32_t span_off = 0x2000 + ICACHE_LINE - 2;      // 3-byte add at line offset 30
    memcpy(E.flash + span_off, code, 3);
    m0 = IC.misses;
    const uint8_t *p = icache_fetch(FLASHMAP_BASE + span_off);
    CHECK(p && !memcmp(p, code, 3) && IC.misses == m0 + 2);
    // ...but a narrow one at offset 30 needs only its own line.
    E.flash[0x3000 + ICACHE_LINE - 2] = 0x0d; E.flash[0x3000 + ICACHE_LINE - 1] = 0xf0;
    m0 = IC.misses;
    p = icache_fetch(FLASHMAP_BASE + 0x3000 + ICACHE_LINE - 2);
    CHECK(p && p[0] == 0x0d && p[1] == 0xf0 && IC.misses == m0 + 1);

    // --icache off: the old ideal model (flash always readable, no stalls).
    soc_reset(false);
    IC.model = 0;
    t0 = E.tick;
    CHECK(call_fn(40, 2, 7) == 42);
    CHECK(hle_rd32(FN_ADDR) == 0x0d802230u);

    printf("icache: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    free(E.flash);
    return failures != 0;
}
