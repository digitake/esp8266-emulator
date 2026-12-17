// Register-level scenarios; no firmware image or private peripheral state needed.
#include "emu.h"
#include <stdio.h>
#include <string.h>

static int failures;
static uint8_t flash[4096];
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); failures++; } } while (0)

static void reset(void)
{
    memset(&E, 0, sizeof E);
    E.flash = flash; E.flash_size = sizeof flash;
    memset(flash, 0xff, sizeof flash);
    E.tpc = 2; E.cpu_mhz = 80;
    E.slice_end = E.ccomp_tick = UINT64_MAX;
    cpu_reset();
    soc_power_on();
    soc_schedule();
}

static void uart_rx(void)
{
    reset();
    uint8_t data[] = {0x41, 0x42, 0x43};
    mem_st32(0x60000014, 80); // 1 Mbaud; timeout threshold 2 -> 16 us
    mem_st32(0x60000024, 0x82000002); // FULL when count > 2
    mem_st32(0x6000000c, 0x101);
    soc_uart_rx(0, data, 2);
    CHECK(!(mem_ld32(0x60000004) & 0x101));
    CHECK(!(E.irq_lines & (1u << INUM_UART)));
    E.tick = 16 * 160 - 1; soc_events();
    CHECK(!(mem_ld32(0x60000004) & 0x100));
    E.tick++; soc_events();
    CHECK(mem_ld32(0x60000008) & 0x100);
    CHECK(E.irq_lines & (1u << INUM_UART));
    CHECK(mem_ld32(0x60000000) == 0x41);
    CHECK(mem_ld32(0x60000000) == 0x42);
    CHECK(mem_ld32(0x60000004) & 0x100); // latched until W1C
    mem_st32(0x60000010, 0x101);
    CHECK(!(E.irq_lines & (1u << INUM_UART)));
    soc_uart_rx(0, data, 3);
    CHECK(mem_ld32(0x60000008) & 1);
    mem_ld32(0x60000000); // 2 left; clear now succeeds
    mem_st32(0x60000010, 1);
    CHECK(!(mem_ld32(0x60000004) & 1));
    mem_st32(0x60000020, 1u << 17); // FIFO reset cancels timeout
    E.tick += 100 * 160; soc_events();
    CHECK(!(mem_ld32(0x60000004) & 0x101));

    reset();
    mem_st32(0x60000024, 0); // FULL threshold zero
    soc_uart_rx(0, data, 1);
    CHECK(mem_ld32(0x60000004) & 1);
}

static void sigma_delta(void)
{
    reset();
    mem_st32(0x60000310, 1u << 2);                     // GPIO2 output enable
    int lv; char md;
    soc_pin_state(2, &lv, &md);
    CHECK(md == 'o' && soc_sd_duty(2) < 0);
    mem_st32(0x60000330, 1);                           // GPIO_PIN2: source = sigma-delta
    CHECK(soc_sd_duty(2) < 0);                         // modulator still disabled
    mem_st32(0x60000368, (1u << 16) | (0u << 8) | 0x40);   // target +64 -> (64+128)/256 = 75 %
    CHECK(mem_ld32(0x60000368) == ((1u << 16) | 0x40));
    CHECK(soc_sd_duty(2) == 75);
    soc_pin_state(2, &lv, &md);
    CHECK(md == 's' && lv == 1);
    int ones = 0;
    for (int i = 1; i <= 256; i++) ones += soc_sd_bit_at(E.tick + 2ull * i);
    CHECK(ones == 192);                                // 192 of 256 clocks high
    mem_st32(0x60000368, (1u << 16) | (1u << 8) | 0x00);  // target 0 -> 50 %, prescaler 1 -> 40 MHz
    ones = 0;
    for (int i = 1; i <= 256; i++) ones += soc_sd_bit_at(E.tick + 4ull * i);
    CHECK(ones == 128);
    mem_st32(0x60000368, (1u << 16) | 0x80);           // target -128 -> 0 %
    soc_pin_state(2, &lv, &md);
    CHECK(soc_sd_duty(2) == 0 && lv == 0);
    mem_st32(0x60000330, 0);                           // back to the GPIO_OUT source
    soc_pin_state(2, &lv, &md);
    CHECK(md == 'o' && soc_sd_duty(2) < 0);
}

static void timers(void)
{
    reset();
    mem_st32(0x60000608, 0x80);
    mem_st32(0x60000600, 3);
    E.tick = 6; soc_events();
    CHECK(mem_ld32(0x60000604) == 0);
    CHECK(C.intpend & (1u << INUM_FRC1));
    C.intpend = 0; irq_update();
    E.tick += 1000000; soc_events();
    CHECK(mem_ld32(0x60000604) == 0);
    CHECK(!(C.intpend & (1u << INUM_FRC1))); // no wrap/retrigger
    mem_st32(0x60000600, 2);
    E.tick += 4; soc_events();
    CHECK(C.intpend & (1u << INUM_FRC1)); // explicit reload restarts

    reset();
    mem_st32(0x60000620, 5);
    mem_st32(0x60000630, 5);
    mem_st32(0x60000628, 0x80);
    CHECK(E.next_event == E.tick);
    soc_events();
    CHECK(C.intpend & (1u << INUM_FRC2));
    C.intpend = 0; irq_update();
    E.tick += 2; soc_events();
    CHECK(!(C.intpend & (1u << INUM_FRC2))); // equal alarm only once
}

static void gpio(void)
{
    reset();
    mem_st32(0x600007a0, 1u << 3); // Arduino INPUT_PULLDOWN_16
    CHECK(mem_ld32(0x6000078c) == 0);
    soc_set_input(16, 1); CHECK(mem_ld32(0x6000078c) == 1);
    soc_set_input(16, -1); CHECK(mem_ld32(0x6000078c) == 0);
    mem_st32(0x60000774, 1); mem_st32(0x60000768, 1);
    CHECK(mem_ld32(0x6000078c) == 1);
    mem_st32(0x60000768, 0); CHECK(mem_ld32(0x6000078c) == 0);

    mem_st32(0x60000338, 4u << 7); // GPIO4 low-level interrupt
    soc_set_input(4, 0);
    CHECK(mem_ld32(0x6000031c) & 16);
    mem_st32(0x60000324, 16);
    CHECK(mem_ld32(0x6000031c) & 16); // level reasserts while held
    soc_set_input(4, 1); mem_st32(0x60000324, 16);
    CHECK(!(mem_ld32(0x6000031c) & 16));
    mem_st32(0x60000338, 2u << 7); // falling edge
    soc_set_input(4, 0); CHECK(mem_ld32(0x6000031c) & 16);
    mem_st32(0x60000324, 16);
    CHECK(!(mem_ld32(0x6000031c) & 16)); // no repeated edge while held
}

static void flash_bounds(void)
{
    reset();
    uint8_t bytes[] = {0x00, 0x12}, out[] = {0x5a, 0xa5};
    CHECK(spi_flash_write(UINT32_MAX, bytes, 2) != 0);
    CHECK(flash[0] == 0xff);
    CHECK(guest_ptr(DRAM_BASE + 1, UINT32_MAX) == NULL);
    CHECK(guest_ptr(IRAM_BASE + 1, UINT32_MAX) == NULL);
    CHECK(guest_ptr(RTCMEM_BASE + 1, UINT32_MAX) == NULL);
    CHECK(spi_flash_read(UINT32_MAX, out, 2) != 0);
    CHECK(out[0] == 0x5a && out[1] == 0xa5);
    CHECK(spi_flash_erase(1, UINT32_MAX) != 0);
    CHECK(spi_flash_write(sizeof flash - 1, bytes, 2) != 0);
    CHECK(spi_flash_write(0, bytes, 2) == 0);
    CHECK(flash[0] == 0 && flash[1] == 0x12);
    CHECK(spi_flash_erase(0, sizeof flash) == 0);
    CHECK(flash[0] == 0xff);
}

static void chip_identity(void)
{
    reset();
    E.chip_profile = chip_profile_find("esp8266");
    E.flash_size = 1u << 20;
    soc_reset(true);
    CHECK(!(mem_ld32(DPORT_BASE + 0x50) & 0x10));
    E.chip_profile = chip_profile_find("esp8285");
    soc_reset(true);
    CHECK(mem_ld32(DPORT_BASE + 0x50) & 0x10);
    E.chip_profile = chip_profile_find("esp8285h16");
    E.flash_size = 2u << 20;
    soc_reset(true);
    CHECK(mem_ld32(DPORT_BASE + 0x50) & 0x10);
}


// ---- HSPI master ----
static uint8_t slave_log[64]; static int slave_n; static int slave_widths[64];
// Flash-like slave: records command/address/dummy beats, answers data beats from a counter (0x10, 0x11, ...)
static uint32_t hspi_slave(void *ctx, int phase, uint32_t out, int width)
{
    (void)ctx;
    if (phase == HSPI_PH_DATA && width == 1 && slave_n < 64) { slave_log[slave_n] = (uint8_t)out; slave_widths[slave_n++] = width; }
    static uint32_t cnt;
    if (phase == HSPI_PH_READ || (phase == HSPI_PH_DATA && ctx)) { cnt++; return (cnt & 1) ? ((1u << width) - 1) : 0; }
    return (phase == HSPI_PH_CMD || phase == HSPI_PH_ADDR) ? out : 0;
}

#define H(o) (0x60000100u + (o))
static void hspi_read_and_timing(void)
{
    reset();
    soc_hspi_set_slave(hspi_slave, NULL);
    // 8-bit command + 24-bit address + 8 dummy + 32-bit MISO read, 20 MHz (pre=1,N=1 -> div 4)
    mem_st32(H(0x18), (1u << 18) | (1u << 12) | (0u << 6) | 0u);          // CLKDIV_PRE=1, N=1(cnt 2): div (1+1)*(1+1)=4
    mem_st32(H(0x24), (7u << 28) | 0x9F);
    mem_st32(H(0x04), 0x123456u << 8);
    mem_st32(H(0x1C), (1u << 31) | (1u << 30) | (1u << 29) | (1u << 28));
    mem_st32(H(0x20), (23u << 26) | (31u << 8) | 7u);                      // addr 24 bits, miso 32 bits, dummy 8 cycles
    uint64_t t0 = E.tick;
    mem_st32(H(0x00), 1u << 18);
    CHECK(mem_ld32(H(0x00)) & (1u << 18));                                  // still clocking
    // beats: 8 + 24 + 8 + 32 = 72, 8 ticks each (div 4)
    E.tick = t0 + 72 * 8 - 1; CHECK(mem_ld32(H(0x00)) & (1u << 18));
    E.tick = t0 + 72 * 8;     CHECK(!(mem_ld32(H(0x00)) & (1u << 18)));
    soc_events();
    CHECK(mem_ld32(H(0x30)) & (1u << 4));                                   // SPI_TRANS_DONE
    // Slave answers 1,0,1,0,... on MISO, MSB first -> 0xAAAAAAAA
    CHECK(mem_ld32(H(0x40)) == 0xAAAAAAAAu);
    // byte order + bit order on read: RD_BYTE_ORDER big endian within word, RD_BIT_ORDER LSB first
    mem_st32(H(0x1C), (1u << 28) | (1u << 10));
    mem_st32(H(0x20), (7u << 8));
    mem_st32(H(0x08), 1u << 25);
    mem_st32(H(0x00), 1u << 18);
    E.tick += 1000; soc_events();
    CHECK((mem_ld32(H(0x40)) >> 24) == 0x55u);                               // 0xAA bit-reversed, byte 0 in the top byte
}

static void hspi_duplex_quad(void)
{
    reset();
    soc_hspi_set_slave(hspi_slave, (void *)1);                              // ctx != NULL: answer data beats too
    // full duplex 16 bits, sent buffer is overwritten by what was received (hspi_cmd_write semantics)
    mem_st32(H(0x1C), (1u << 27) | 1u);
    mem_st32(H(0x20), 15u << 17);
    mem_st32(H(0x40), 0xFFFFu);
    mem_st32(H(0x18), 1u << 31);                                            // CLK_EQU_SYSCLK: 2 ticks/beat
    uint64_t t0 = E.tick;
    mem_st32(H(0x00), 1u << 18);
    E.tick = t0 + 32; soc_events();
    CHECK(!(mem_ld32(H(0x00)) & (1u << 18)));
    CHECK((mem_ld32(H(0x40)) & 0xFFFFu) == 0xAAAAu);
    // QUAD write: 32 bits = 8 beats of 4 bits; DIO/QIO flags widen the address too. Timing only, data goes to slave.
    reset();
    soc_hspi_set_slave(hspi_slave, NULL);
    mem_st32(H(0x18), 1u << 31);
    mem_st32(H(0x1C), (1u << 27) | (1u << 13));                             // MOSI + FWRITE_QUAD
    mem_st32(H(0x20), 31u << 17);
    mem_st32(H(0x40), 0xDEADBEEFu);
    t0 = E.tick;
    mem_st32(H(0x00), 1u << 18);
    E.tick = t0 + 8 * 2 - 1; CHECK(mem_ld32(H(0x00)) & (1u << 18));
    E.tick = t0 + 8 * 2;     CHECK(!(mem_ld32(H(0x00)) & (1u << 18)));
    soc_hspi_set_slave(NULL, NULL);
}

int main(void)
{
    uart_rx(); timers(); gpio(); sigma_delta(); flash_bounds(); chip_identity();
    hspi_read_and_timing(); hspi_duplex_quad();
    printf("peripherals: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
