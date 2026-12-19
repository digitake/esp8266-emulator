// Unit tests for --icache-spi: SPI0 flash_chip_xfer() on iCache instruction & PROGMEM data refills + GPIO6..11 waveforms.
#include "soc_internal.h"
#include "components/icache.h"
#include "components/spi0_flash.h"
#include "components/spi_flash_chip.h"
#include "components/gpio_export.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal emulator globals needed by icache.c + spi0_flash.c + spi_flash_chip.c + gpio_export.c
emu_t E;
cpu_t C;
uint8_t  mem_iram[IRAM_SIZE + 8];
uint32_t peri[PERI_SIZE / 4];
uint32_t dport[DPORT_SIZE / 4];
void ev_log(const char *fmt, ...) { (void)fmt; }
const char *emu_sym_lookup(uint32_t a, uint32_t *o) { (void)a; (void)o; return NULL; }

static uint8_t test_flash[65536];

static void setup_flash(uint8_t flash_mode, bool strict_qe)
{
    memset(&E, 0, sizeof E);
    memset(&C, 0, sizeof C);
    memset(mem_iram, 0, sizeof mem_iram);
    memset(peri, 0, sizeof peri);
    memset(dport, 0, sizeof dport);
    memset(&IC, 0, sizeof IC);
    IC.model = 1;
    IC.ways = 1;
    IC.last_line = ~0u;
    IC.spi_emu = 1;

    memset(test_flash, 0xFF, sizeof test_flash);
    test_flash[0] = 0xE9;
    test_flash[2] = flash_mode; // 0=QIO, 1=QOUT, 2=DIO, 3=DOUT
    test_flash[3] = 0x00;       // 40 MHz
    // Put known instruction bytes at 0x1000 and PROGMEM data at 0x2000
    for (int i = 0; i < 64; i++) {
        test_flash[0x1000 + i] = (uint8_t)(0x10 + i);
        test_flash[0x2000 + i] = (uint8_t)(0xA0 + i);
    }

    E.flash = test_flash;
    E.flash_size = sizeof test_flash;
    E.flash_map_off = 0;
    E.flash_qe_strict = strict_qe;
    E.tpc = 2; E.tpc_fp = 2u<<16; E.cpu_khz = E.apb_khz = 80000;

    spi0_reset();
    dport[0x0C / 4] = 1u << 8; // enable icache
    icache_sync();
    icache_flush();
}

static void test_ifetch_and_progmem_refill(void)
{
    setup_flash(2 /* DIO */, false);

    // 1) Instruction fetch miss at 0x40201000
    const uint8_t *ins = icache_fetch(FLASHMAP_BASE + 0x1000);
    assert(ins != NULL);
    assert(ins[0] == 0x10 && ins[1] == 0x11 && ins[2] == 0x12 && ins[3] == 0x13);
    assert(IC.spi_xfers == 1 && IC.data_spi_xfers == 0 && IC.spi_bytes == 32);

    // Cache hit should NOT issue another SPI transfer
    const uint8_t *ins2 = icache_fetch(FLASHMAP_BASE + 0x1004);
    assert(ins2 != NULL && ins2[0] == 0x14);
    assert(IC.spi_xfers == 1);

    // 2) PROGMEM data read miss at 0x40202000
    int ok = 1;
    uint32_t w = icache_ld32(FLASHMAP_BASE + 0x2000, &ok);
    assert(ok == 1);
    assert(w == 0xA3A2A1A0u);
    assert(IC.spi_xfers == 2 && IC.data_spi_xfers == 1 && IC.spi_bytes == 64);

    // PROGMEM byte read in same line is a cache hit
    uint32_t w2 = icache_ld32(FLASHMAP_BASE + 0x2010, &ok);
    assert(ok == 1 && (w2 & 0xFFu) == 0xB0u);
    assert(IC.spi_xfers == 2 && IC.data_spi_xfers == 1);
}

static void test_strict_qe_and_dpd_enforcement(void)
{
    setup_flash(0 /* QIO */, true /* strict_qe */);

    // Clear QE bit: QIO PROGMEM read must get 0xFF from flash_chip_xfer
    soc_flash_set_qe(false);
    icache_flush();
    int ok = 1;
    uint32_t bad = icache_ld32(FLASHMAP_BASE + 0x2000, &ok);
    assert(ok == 1 && bad == 0xFFFFFFFFu);

    // Re-enable QE bit and flush cache -> real PROGMEM bytes return
    soc_flash_set_qe(true);
    icache_flush();
    uint32_t good = icache_ld32(FLASHMAP_BASE + 0x2000, &ok);
    assert(ok == 1 && good == 0xA3A2A1A0u);

    // Put flash chip into Deep Power-Down (SPI0 cmd bit 21 = 0xB9)
    soc_flash_command(1u << 21);
    icache_flush();
    uint32_t dpd_val = icache_ld32(FLASHMAP_BASE + 0x2000, &ok);
    assert(ok == 1 && dpd_val == 0xFFFFFFFFu);

    // Release Power-Down (SPI0 cmd bit 20 = 0xAB) -> PROGMEM works again
    soc_flash_command(1u << 20);
    icache_flush();
    uint32_t woke = icache_ld32(FLASHMAP_BASE + 0x2000, &ok);
    assert(ok == 1 && woke == 0xA3A2A1A0u);
}

static void test_spi0_gpio_waveform_export(void)
{
    setup_flash(2 /* DIO */, false);
    // Force standard 1-lane READ (0x03) so MOSI=GPIO8 carries opcode+addr and MISO=GPIO7 carries data
    peri[SPI0_CTRL_REG] = 0x0101u; // 40 MHz, 1-lane standard READ
    icache_sync();
    icache_flush();

    const char *csv_path = "/tmp/test_icache_spi_waves.csv";
    assert(gpio_export_open(NULL, csv_path, NULL, 0x0FC0u /* GPIO6..11 */, 0, 0x0800u /* CS0 high */));
    int ok = 1;
    uint32_t w = icache_ld32(FLASHMAP_BASE + 0x2000, &ok);
    assert(ok == 1 && w == 0xA3A2A1A0u);
    gpio_export_close(E.tick);

    FILE *f = fopen(csv_path, "r");
    assert(f != NULL);
    int cs_low = 0, cs_high = 0, clk_edges = 0, miso_edges = 0, mosi_edges = 0;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        unsigned long long tk, ns; double us; int pin, lv; char md;
        if (sscanf(line, "%llu,%llu,%lf,%d,%d,%c", &tk, &ns, &us, &pin, &lv, &md) == 6) {
            if (pin == 11 && lv == 0) cs_low++;
            if (pin == 11 && lv == 1) cs_high++;
            if (pin == 6) clk_edges++;
            if (pin == 7) miso_edges++;
            if (pin == 8) mosi_edges++;
        }
    }
    fclose(f);
    remove(csv_path);
    // 1-lane READ of 32 bytes = 8 cmd + 24 addr + 256 data = 288 clocks -> 576+ CLK edges
    assert(cs_low == 1 && cs_high == 1);
    assert(clk_edges >= 576);
    assert(mosi_edges > 0 && miso_edges > 0);
}

// SPI_CLOCK (0x60000218) sets the flash clock once the guest writes it: 80/40/26.7/20 MHz and other dividers.
static void test_spi0_clock_register(void)
{
    setup_flash(2 /* DIO */, false);
    E.tpc = 2; E.apb_khz = 80000;
    peri[SPI0_CTRL_REG] = (peri[SPI0_CTRL_REG] & ~0x1F00u) | 0x0200u;   // boot-ROM style divider in SPI_CTRL (/3)
    assert(spi0_clock_div() == 3);      // not written yet: SPI_CTRL decides
    static const struct { uint32_t clk, div; } cases[] = {
        { 0x80000000u, 1 },   // CLK_EQU_SYSCLK: 80 MHz
        { 0x00001001u, 2 },   // 40 MHz
        { 0x00002002u, 3 },   // 26.7 MHz
        { 0x00003003u, 4 },   // 20 MHz
        { 0x00005005u, 6 },
        { 0x00041000u, 4 },   // CLKDIV_PRE = 1, CLKCNT_N = 1
        { 0x0000F00Fu, 16 },
    };
    icache_sync(); uint32_t base = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        peri[SPI0_CLOCK_REG] = cases[i].clk;
        assert(spi0_clock_div() == cases[i].div);
        icache_sync();
        if (cases[i].div == 1) base = IC.miss_ticks;
        assert(base && IC.miss_ticks == base * cases[i].div);
    }
    // Flash reads work at every divider, and a refill takes longer at a slower clock.
    peri[SPI0_CLOCK_REG] = 0x80000000u; icache_sync(); icache_flush();
    int ok = 1; uint64_t t0 = E.tick;
    assert(icache_ld32(FLASHMAP_BASE + 0x2000, &ok) == 0xA3A2A1A0u && ok);
    uint64_t fast = E.tick - t0;
    peri[SPI0_CLOCK_REG] = 0x00003003u; icache_sync(); icache_flush();
    t0 = E.tick;
    assert(icache_ld32(FLASHMAP_BASE + 0x2000, &ok) == 0xA3A2A1A0u && ok);
    assert(E.tick - t0 == fast * 4);
}

int main(void)
{
    test_ifetch_and_progmem_refill();
    test_strict_qe_and_dpd_enforcement();
    test_spi0_gpio_waveform_export();
    test_spi0_clock_register();
    puts("test_icache_spi: all 4 suites passed");
    return 0;
}
