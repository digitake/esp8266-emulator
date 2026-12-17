#include "soc_internal.h"
#include "components/spi_flash_chip.h"
#include "components/spi0_flash.h"

// ---------------------------------------------------------------- SPI flash
uint32_t spi_flash_read(uint32_t addr, void *dst, uint32_t n)
{
    if (addr > E.flash_size || n > E.flash_size - addr) return 1;
    uint8_t *d = dst;
    for (uint32_t i = 0; i < n; i++) d[i] = E.flash[addr + i];
    return 0;
}

uint32_t spi_flash_write(uint32_t addr, const void *src, uint32_t n)
{
    if (addr > E.flash_size || n > E.flash_size - addr) return 1;
    const uint8_t *s = src;
    for (uint32_t i = 0; i < n; i++)
        E.flash[addr + i] &= s[i];   // NOR: program clears bits only
    E.flash_dirty = true;
    return 0;
}

uint32_t spi_flash_erase(uint32_t addr, uint32_t n)
{
    if (addr > E.flash_size || n > E.flash_size - addr) return 1;
    memset(E.flash + addr, 0xFF, n);
    E.flash_dirty = true;
    return 0;
}

static flash_chip_t flash_chip;

// SPI_CTRL read-mode bits -> opcode and lane counts the ESP8266 SPI0 uses for the READ command and the AHB cache.
static void spi0_read_mode(uint32_t ctrl, uint8_t *op, int *al, int *dl, int *addr_bits, int *dummy)
{
    if (ctrl & (1u << 24))      { *op = 0xEB; *al = 4; *dl = 4; *addr_bits = 32; *dummy = 4; }   // QIO: 24 + 8 mode bits
    else if (ctrl & (1u << 20)) { *op = 0x6B; *al = 1; *dl = 4; *addr_bits = 24; *dummy = 8; }   // QOUT
    else if (ctrl & (1u << 23)) { *op = 0xBB; *al = 2; *dl = 2; *addr_bits = 32; *dummy = 0; }   // DIO: 24 + 8 mode bits
    else if (ctrl & (1u << 14)) { *op = 0x3B; *al = 1; *dl = 2; *addr_bits = 24; *dummy = 8; }   // DOUT
    else if (ctrl & (1u << 13)) { *op = 0x0B; *al = 1; *dl = 1; *addr_bits = 24; *dummy = 8; }   // FASTRD
    else                        { *op = 0x03; *al = 1; *dl = 1; *addr_bits = 24; *dummy = 0; }
}

bool soc_flash_qe(void) { return (flash_chip.sr2 & FLASH_SR2_QE) != 0; }
void soc_flash_set_qe(bool on) { if (on) flash_chip.sr2 |= FLASH_SR2_QE; else flash_chip.sr2 &= (uint8_t)~FLASH_SR2_QE; }
uint32_t soc_flash_status(void) { return flash_chip.sr1 | (flash_chip.wel ? 2u : 0) | ((uint32_t)flash_chip.sr2 << 8); }

// ROM SPIFlashCnfig(): SPI_CTRL gets RESANDRES|SHARE_BUS|WP_REG, the mode bit for the image header's flash mode, and
// the clock divider (0x1000 = 80 MHz, else 0x0101/0x0202/0x0313 for 40/26.7/20 MHz).
static void spi0_init_from_header(void)
{
    uint32_t mode = E.flash && E.flash_size > 3 ? E.flash[2] : 2, freq = E.flash && E.flash_size > 3 ? E.flash[3] & 15u : 0;
    static const uint32_t mode_bit[4] = { 1u << 24, 1u << 20, 1u << 23, 1u << 14 };
    uint32_t f = freq == 0xF ? 1 : freq == 1 ? 3 : freq == 2 ? 4 : 2;
    uint32_t ctrl = 0x288000u | mode_bit[mode < 4 ? mode : 2];
    ctrl |= f == 1 ? 0x1000u : (((f - 1) << 8) + f + (((f >> 1) - 1) << 4) - 1);
    peri[SPI0_CTRL_REG] = ctrl;
    peri[SPI0_USER_REG] = 4;                                 // SPI_CS_SETUP
    flash_chip_reset(&flash_chip, mode < 2);                 // the boot ROM enables QE for QIO/QOUT images
}

static void spi0_w_put(const uint8_t *b, uint32_t n, bool high)
{
    uint32_t base = SPI0 + 16 + (high ? 8 : 0);
    for (uint32_t i = 0; i < n && i < 64; i++) {
        uint32_t sh = (i & 3) * 8;
        peri[base + i / 4] = (peri[base + i / 4] & ~(0xFFu << sh)) | ((uint32_t)b[i] << sh);
    }
}
static void spi0_w_get(uint8_t *b, uint32_t n, bool high)
{
    uint32_t base = SPI0 + 16 + (high ? 8 : 0);
    for (uint32_t i = 0; i < n && i < 64; i++) b[i] = (uint8_t)(peri[base + i / 4] >> ((i & 3) * 8));
}

// SPI_USR: command / address / dummy / MOSI / MISO phases per SPI_USER and SPI_USER1/2, lanes per SPI_CTRL and SPI_USER.
static void spi0_user(void)
{
    uint32_t user = peri[SPI0 + 7], user1 = peri[SPI0 + 8], user2 = peri[SPI0 + 9], ctrl = peri[SPI0 + 2];
    uint8_t op = 0xFF, mosi[64], miso[64];
    bool have_cmd = (user >> 31) & 1;
    if (have_cmd) op = (uint8_t)(user2 & 0xFF);
    int abits = (user & (1u << 30)) ? (int)(user1 >> 26) + 1 : 0;
    uint32_t addr = abits ? (peri[SPI0 + 1] >> (32 - abits)) : 0;
    int dummy = (user & (1u << 29)) ? (int)(user1 & 0xFF) + 1 : 0;
    uint32_t nmosi = (user & (1u << 27)) ? (((user1 >> 17) & 0x1FF) + 8) / 8 : 0;
    uint32_t nmiso = (user & (1u << 28)) ? (((user1 >> 8) & 0x1FF) + 8) / 8 : 0;
    if (nmosi > 64) nmosi = 64;
    if (nmiso > 64) nmiso = 64;
    spi0_w_get(mosi, nmosi, (user >> 25) & 1);
    // Master lanes: FWRITE_* in SPI_USER shape what the master drives, the read-mode bits in SPI_CTRL what it samples.
    int al = (user & (1u << 15)) ? 4 : (user & (1u << 14)) ? 2 : 1;
    int dl = (ctrl & ((1u << 24) | (1u << 20))) ? 4 : (ctrl & ((1u << 23) | (1u << 14))) ? 2 : 1;
    if (nmosi && !nmiso) dl = (user & ((1u << 15) | (1u << 13))) ? 4 : (user & ((1u << 14) | (1u << 12))) ? 2 : 1;
    if (ctrl & (1u << 24)) al = 4; else if (ctrl & (1u << 23)) al = 2;
    memset(miso, 0xFF, sizeof miso);
    if (have_cmd) flash_chip_xfer(&flash_chip, op, addr, abits, al, dummy, dl, mosi, nmosi, miso, nmiso);
    if (nmiso) spi0_w_put(miso, nmiso, (user >> 24) & 1);
}

void soc_flash_command(uint32_t cmd)
{
    uint32_t addr = peri[SPI0 + 1] & 0xFFFFFF, len = peri[SPI0 + 1] >> 24;
    uint32_t ctrl = peri[SPI0 + 2];
    uint8_t buf[64], out[64];
    if (len > 64) len = 64;
    if (cmd & (1u << 31)) {                                 // READ: opcode and lanes from SPI_CTRL
        uint8_t op; int al, dl, ab, dm;
        spi0_read_mode(ctrl, &op, &al, &dl, &ab, &dm);
        memset(out, 0, sizeof out);
        flash_chip_xfer(&flash_chip, op, addr, ab, al, dm, dl, NULL, 0, out, len);
        spi0_w_put(out, 64, false);
    }
    if (cmd & (1u << 30)) flash_chip_xfer(&flash_chip, 0x06, 0, 0, 1, 0, 1, NULL, 0, out, 0);   // WREN
    if (cmd & (1u << 29)) flash_chip_xfer(&flash_chip, 0x04, 0, 0, 1, 0, 1, NULL, 0, out, 0);   // WRDI
    if (cmd & (1u << 28)) {                                 // RDID: manufacturer in the low byte of W0
        flash_chip_xfer(&flash_chip, 0x9F, 0, 0, 1, 0, 1, NULL, 0, out, 3);
        peri[SPI0 + 16] = out[0] | (out[1] << 8) | ((uint32_t)out[2] << 16);
    }
    if (cmd & (1u << 27)) {                                 // RDSR: SPI_RD_STATUS; with TWO_BYTE_STATUS_EN also SR2
        uint8_t s1, s2;
        flash_chip_xfer(&flash_chip, 0x05, 0, 0, 1, 0, 1, NULL, 0, &s1, 1);
        flash_chip_xfer(&flash_chip, 0x35, 0, 0, 1, 0, 1, NULL, 0, &s2, 1);
        peri[SPI0 + 4] = s1 | ((ctrl & (1u << 22)) ? (uint32_t)s2 << 8 : 0);
    }
    if (cmd & (1u << 26)) {                                 // WRSR: SPI_WR_STATUS
        uint32_t st = peri[SPI0 + 10];
        buf[0] = (uint8_t)st; buf[1] = (uint8_t)(st >> 8);
        flash_chip_xfer(&flash_chip, 0x01, 0, 0, 1, 0, 1, buf, (ctrl & (1u << 22)) ? 2 : 1, out, 0);
    }
    if (cmd & (1u << 25)) {                                 // PP: up to 64 bytes from W0
        spi0_w_get(buf, len, false);
        flash_chip_xfer(&flash_chip, 0x02, addr, 24, 1, 0, 1, buf, len, out, 0);
    }
    if (cmd & (1u << 24)) flash_chip_xfer(&flash_chip, 0x20, addr, 24, 1, 0, 1, NULL, 0, out, 0);   // SE
    if (cmd & (1u << 23)) flash_chip_xfer(&flash_chip, 0xD8, addr, 24, 1, 0, 1, NULL, 0, out, 0);   // BE
    if (cmd & (1u << 22)) flash_chip_xfer(&flash_chip, 0xC7, 0, 0, 1, 0, 1, NULL, 0, out, 0);       // CE
    if (cmd & (1u << 21)) flash_chip_xfer(&flash_chip, 0xB9, 0, 0, 1, 0, 1, NULL, 0, out, 0);       // DP
    if (cmd & (1u << 20)) {                                 // RES: electronic signature in W0
        flash_chip_xfer(&flash_chip, 0xAB, 0, 0, 1, 0, 1, NULL, 0, out, 1);
        peri[SPI0 + 16] = out[0];
    }
    if (cmd & (1u << 18)) spi0_user();
    peri[SPI0] = 0;
}

// Reset: the chip model follows --flash-qe, SPI_CTRL comes from the image header.
void spi0_reset(void)
{
    flash_chip.strict_qe = E.flash_qe_strict;
    spi0_init_from_header();
}
