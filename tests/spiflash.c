// SPI0 flash command model: status register, write enable, protection, read modes, USR path, QE.
#include "../src/components/clock.h"
#include "emu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(e) do { if (!(e)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #e); failures++; } } while (0)
#define R(o) mem_ld32(0x60000200u + (o))
#define W(o, v) mem_st32(0x60000200u + (o), (v))
enum { CMD = 0, ADDR = 4, CTRL = 8, RDST = 0x10, USER = 0x1C, USER1 = 0x20, USER2 = 0x24, WRST = 0x28, W0 = 0x40 };
#define BIT(n) (1u << (n))

static void reset(uint8_t mode, bool strict)
{
    memset(&E, 0, sizeof E);
    E.tpc = 2; E.tpc_fp = 2u<<16; E.cpu_khz = E.apb_khz = 80000; E.cpu_mhz = 80;
    E.slice_end = E.ccomp_tick = UINT64_MAX;
    E.flash_size = 0x100000;
    free(E.flash);
    E.flash = malloc(E.flash_size);
    memset(E.flash, 0xFF, E.flash_size);
    E.flash[0] = 0xE9; E.flash[2] = mode; E.flash[3] = 0x00;
    E.flash_mhz = 40;                               // explicit 40 MHz: a bare header-40m image defaults to APB/4 (measured on hardware)
    E.flash_id = 0x1640EF;
    E.flash_qe_strict = strict;
    for (int i = 0; i < 256; i++) E.flash[0x2000 + i] = (uint8_t)i;
    cpu_reset(); clock_set_reset_khz(80000); soc_power_on();
}

// Run one USR transaction: op, 24-bit address (0 = none), dummy clocks, MISO byte count, extra user flags.
static void usr(uint8_t op, int has_addr, uint32_t addr, int dummy, int nmiso, uint32_t user_extra, uint32_t ctrl)
{
    W(CTRL, ctrl);
    uint32_t user = BIT(31) | user_extra;
    uint32_t user1 = 0;
    if (has_addr) { user |= BIT(30); user1 |= 23u << 26; W(ADDR, addr << 8); }
    if (dummy) { user |= BIT(29); user1 |= (uint32_t)(dummy - 1); }
    if (nmiso) { user |= BIT(28); user1 |= (uint32_t)(nmiso * 8 - 1) << 8; }
    W(USER, user); W(USER1, user1); W(USER2, (7u << 28) | op);
    W(CMD, BIT(18));
    CHECK(R(CMD) == 0);
}

int main(void)
{
    // Header mode/clock become SPI_CTRL like the ROM's SPIFlashCnfig: QIO 40 MHz.
    reset(0, false);
    CHECK((R(CTRL) & 0x1000101) == 0x1000101 && (R(CTRL) & 0x288000) == 0x288000);
    CHECK(soc_flash_qe());
    reset(2, false);
    CHECK((R(CTRL) & BIT(23)) && !(R(CTRL) & BIT(24)) && !soc_flash_qe());

    // READ command works in every mode (framing is derived from SPI_CTRL).
    uint32_t modes[] = { BIT(24), BIT(20), BIT(23), BIT(14), BIT(13), 0 };
    for (unsigned m = 0; m < 6; m++) {
        reset(2, true);
        soc_flash_set_qe(true);
        W(CTRL, modes[m]);
        W(ADDR, 0x2000 | (16u << 24));
        W(CMD, BIT(31));
        CHECK(R(W0) == 0x03020100u);
        CHECK(mem_ld32(0x60000200u + W0 + 12) == 0x0F0E0D0Cu);
    }
    // Strict QE: quad modes read 0xFF until QE is set; dual modes never need it.
    reset(2, true);
    W(CTRL, BIT(24)); W(ADDR, 0x2000 | (4u << 24)); W(CMD, BIT(31));
    CHECK(R(W0) == 0xFFFFFFFFu);
    W(CTRL, BIT(20)); W(CMD, BIT(31));
    CHECK(R(W0) == 0xFFFFFFFFu);
    W(CTRL, BIT(23)); W(CMD, BIT(31));
    CHECK(R(W0) == 0x03020100u);
    reset(2, false);                               // default: QE is tracked but not required
    W(CTRL, BIT(24)); W(ADDR, 0x2000 | (4u << 24)); W(CMD, BIT(31));
    CHECK(R(W0) == 0x03020100u);

    // Status register, WEL and WRSR (two-byte status, QE = SR2 bit 1).
    reset(2, true);
    W(CMD, BIT(27)); CHECK((R(RDST) & 3) == 0);
    W(CMD, BIT(30)); W(CMD, BIT(27)); CHECK((R(RDST) & 3) == 2);
    W(CMD, BIT(29)); W(CMD, BIT(27)); CHECK((R(RDST) & 3) == 0);
    W(CTRL, BIT(22));
    W(WRST, 0x0200);                               // WRSR without WREN is ignored
    W(CMD, BIT(26)); W(CMD, BIT(27)); CHECK(R(RDST) == 0);
    W(CMD, BIT(30)); W(CMD, BIT(26));              // sets QE, clears WEL
    W(CMD, BIT(27)); CHECK(R(RDST) == 0x0200 && soc_flash_qe());
    W(CTRL, BIT(24)); W(ADDR, 0x2000 | (4u << 24)); W(CMD, BIT(31));
    CHECK(R(W0) == 0x03020100u);                   // quad read now works

    // Program/erase need WREN and clear it afterwards; program ANDs bits.
    reset(2, false);
    W(W0, 0x11223344u); W(ADDR, 0x2000 | (4u << 24));
    W(CMD, BIT(25)); CHECK(E.flash[0x2000] == 0);                 // no WREN: unchanged (byte 0 stays 0)
    W(W0, 0xF0F0F0F0u);
    W(CMD, BIT(30)); W(CMD, BIT(25));
    CHECK(E.flash[0x2000] == 0x00 && E.flash[0x2001] == (0x01 & 0xF0) && E.flash[0x2003] == (0x03 & 0xF0));
    W(W0, 0xFFFFFFFFu); W(CMD, BIT(25)); CHECK(E.flash[0x2001] == 0x00);   // WEL was cleared by the first program
    W(ADDR, 0x2000);
    W(CMD, BIT(24)); CHECK(E.flash[0x2005] == 0x05);              // SE without WREN
    W(CMD, BIT(30)); W(CMD, BIT(24)); CHECK(E.flash[0x2005] == 0xFF && E.flash[0x2FFF] == 0xFF);
    W(CMD, BIT(24)); W(CMD, BIT(27)); CHECK((R(RDST) & 2) == 0);

    // Block protect: BP=7 (status 0x1C, what ROM SPILock writes) blocks erase until SPIUnlock writes 0.
    reset(2, false);
    memset(E.flash + 0x10000, 0, 0x100);
    W(CMD, BIT(30)); W(WRST, 0x1C); W(CMD, BIT(26));
    W(ADDR, 0x10000); W(CMD, BIT(30)); W(CMD, BIT(23));
    CHECK(E.flash[0x10000] == 0x00);
    W(CMD, BIT(30)); W(WRST, 0); W(CMD, BIT(26));
    W(CMD, BIT(30)); W(CMD, BIT(23));
    CHECK(E.flash[0x10000] == 0xFF);
    W(CMD, BIT(30)); W(CMD, BIT(22)); CHECK(E.flash[0x2001] == 0xFF);   // chip erase

    // RDID, deep power-down and release.
    reset(2, false);
    W(CMD, BIT(28)); CHECK(R(W0) == 0x1640EFu);
    W(CMD, BIT(21)); W(ADDR, 0x2000 | (4u << 24)); W(CMD, BIT(31)); CHECK(R(W0) == 0xFFFFFFFFu);
    W(CMD, BIT(20)); CHECK(R(W0) == 0x16);
    W(CMD, BIT(31)); CHECK(R(W0) == 0x03020100u);

    // USR path: 0x9F RDID, 0x05/0x35 status, 0x03 and 0x0B reads, 0xBB/0xEB framing, WREN + page program.
    reset(2, true);
    usr(0x9F, 0, 0, 0, 3, 0, BIT(23));
    CHECK((R(W0) & 0xFFFFFF) == 0x1640EFu);
    usr(0x06, 0, 0, 0, 0, 0, 0);
    usr(0x05, 0, 0, 0, 1, 0, 0);
    CHECK((R(W0) & 0xFF) == 2);
    usr(0x03, 1, 0x2010, 0, 4, 0, 0);
    CHECK(R(W0) == 0x13121110u);
    usr(0x03, 1, 0x2010, 8, 4, 0, 0);               // extra dummy clocks mis-frame a 0x03 read
    CHECK(R(W0) == 0xFFFFFFFFu);
    usr(0x0B, 1, 0x2010, 8, 4, 0, 0);
    CHECK(R(W0) == 0x13121110u);
    usr(0x0B, 1, 0x2010, 4, 4, 0, 0);               // too few dummy clocks
    CHECK(R(W0) == 0xFFFFFFFFu);
    usr(0x3B, 1, 0x2010, 8, 4, 0, BIT(14));         // dual output
    CHECK(R(W0) == 0x13121110u);
    usr(0x3B, 1, 0x2010, 8, 4, 0, 0);               // master still single lane
    CHECK(R(W0) == 0xFFFFFFFFu);
    usr(0x6B, 1, 0x2010, 8, 4, 0, BIT(20));         // quad output needs QE under strict
    CHECK(R(W0) == 0xFFFFFFFFu);
    usr(0x06, 0, 0, 0, 0, 0, 0);
    W(W0, 0xAABBCCDDu);
    {   // page program of 4 bytes at the end of a page wraps inside the page
        W(CTRL, 0); W(ADDR, 0); W(USER, BIT(31) | BIT(30) | BIT(27)); W(USER1, (23u << 26) | (31u << 17));
        W(ADDR, 0x30FEu << 8); W(USER2, (7u << 28) | 0x02);
        usr(0x06, 0, 0, 0, 0, 0, 0);
        W(W0, 0x44332211u);
        W(USER, BIT(31) | BIT(30) | BIT(27)); W(USER1, (23u << 26) | (31u << 17));
        W(ADDR, 0x30FEu << 8); W(USER2, (7u << 28) | 0x02); W(CMD, BIT(18));
        CHECK(E.flash[0x30FE] == 0x11 && E.flash[0x30FF] == 0x22 && E.flash[0x3000] == 0x33 && E.flash[0x3001] == 0x44);
        CHECK(E.flash[0x3100] == 0xFF);
    }

    // Cache miss timing follows SPI_CTRL (QIO at 40 MHz = 84 clocks x 4 ticks), not just the header.
    reset(0, false);
    icache_sync();
    CHECK(IC.miss_ticks == 84 * 4);
    W(CTRL, (R(CTRL) & ~BIT(24)) | BIT(23));        // guest switches to DIO
    icache_sync();
    CHECK(IC.miss_ticks == (8 + 12 + 4 + 128) * 4);
    W(CTRL, 0x1000 | BIT(14));                      // DOUT at 80 MHz
    icache_sync();
    CHECK(IC.miss_ticks == (8 + 24 + 8 + 128) * 2);

    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    puts("spiflash: ok");
    return 0;
}
