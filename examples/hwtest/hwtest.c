// Bare-metal ESP8266 hardware test firmware (no SDK). One image per test, picked with -DTEST=n; see README.md.
// Every test starts with a 1 ms calibration pulse on GPIO5 (80000 CPU cycles), then the test body, a gap, repeat.
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define GPIO_OUT_W1TS 0x60000304u
#define GPIO_OUT_W1TC 0x60000308u
#define GPIO_EN_W1TS  0x60000310u
#define GPIO_IN       0x60000318u
#define GPIO_PIN(n)   (0x60000328u + 4u * (n))
#define SIGMA_DELTA   0x60000368u
#define IOMUX(off)    (0x60000800u + (off))
#define UART0         0x60000000u
#define UART1         0x60000F00u
#define SPI1          0x60000100u
#define FRC1          0x60000600u
#define FRC2          0x60000620u
#define WDT_CTL       0x60000900u
#define DPORT_CLKCTL  0x3FF00014u
#ifndef MHZ
#define MHZ 80                                        // 52 (chip's reset clock, PLL untouched), 80 or 160 (PLL as nosdk8266)
#endif
// Runtime clocks: CPU MHz and APB MHz (UART/SPI/FRC1 run from APB: 52 at reset, 80 after the PLL, also with the CPU at 160).
static uint32_t cpu_mhz = 52, apb_mhz = 52;
// The lx106 core has no divider and picolibc is not linked: minimal 32-bit unsigned division for the few divisions we need.
uint32_t __udivsi3(uint32_t n, uint32_t d)
{
    uint32_t q = 0, r = 0;
    for (int i = 31; i >= 0; i--) { r = (r << 1) | ((n >> i) & 1); if (r >= d) { r -= d; q |= 1u << i; } }
    return q;
}

extern void rom_i2c_writeReg(uint8_t block, uint8_t host, uint8_t reg, uint8_t data);
extern void software_reset(void);
extern void rom_i2c_writeReg_Mask(uint8_t block, uint8_t host, uint8_t reg, uint8_t msb, uint8_t lsb, uint8_t data);
extern void Cache_Read_Enable(uint32_t a, uint32_t b, uint32_t c);

static inline uint32_t ccount(void) { uint32_t c; __asm__ volatile("rsr %0, ccount" : "=a"(c)); return c; }
static inline void wait_until(uint32_t t) { while ((int32_t)(ccount() - t) < 0) {} }
static void delay_cyc(uint32_t n) { wait_until(ccount() + n); }
static void delay_us(uint32_t us) { delay_cyc(us * cpu_mhz); }
static void delay_ms(uint32_t ms) { while (ms--) delay_us(1000); }

#define hi(p) REG(GPIO_OUT_W1TS) = 1u << (p)
#define lo(p) REG(GPIO_OUT_W1TC) = 1u << (p)
#define SYNC 5   // frame marker: calibration pulse, then high while the test body runs
#define SIG  4   // main signal for the single-pin tests

static const uint8_t iomux_off[16] = { 0x34, 0x18, 0x38, 0x14, 0x3C, 0x40, 0x1C, 0x20, 0x24, 0x28, 0x2C, 0x30, 0x04, 0x08, 0x0C, 0x10 };
static void pin_func(int pin, int func) { REG(IOMUX(iomux_off[pin])) = ((func & 3) << 4) | ((func & 4) << 6); }
static void pin_gpio_out(int pin) { pin_func(pin, (pin == 0 || pin == 2 || pin == 4 || pin == 5) ? 0 : 3); REG(GPIO_EN_W1TS) = 1u << pin; }

// Clock table after cnlohr/nosdk8266 (nosdk_boot.c / README): PLL register 2 value, DPORT CLK_CTL bit 0 (CPU x2), APB MHz.
// 52 is only valid straight after reset (PLL untouched). 115/173/231/320 are the README's overclock settings.
static const struct { uint16_t cpu, apb; uint8_t reg1, reg2, x2; } clocks[] = {
    {  52,  52, 0x00, 0x00, 0 }, {  80,  80, 0x88, 0x91, 0 }, { 115, 115, 0x88, 0x11, 0 }, { 160,  80, 0x88, 0x91, 1 },
    { 173, 173, 0x88, 0xA1, 0 }, { 231, 115, 0x88, 0x11, 1 }, { 320, 160, 0xC8, 0x91, 1 },
};
static void set_clock_idx(int i)
{
    if (i == 0) { cpu_mhz = apb_mhz = 52; return; }
    REG(DPORT_CLKCTL) &= ~1u;                             // PLL changes with the x2 bit cleared, then x2 on top
    rom_i2c_writeReg(103, 4, 1, clocks[i].reg1);
    rom_i2c_writeReg(103, 4, 2, clocks[i].reg2);
    if (clocks[i].x2) REG(DPORT_CLKCTL) |= 1u;
    cpu_mhz = clocks[i].cpu; apb_mhz = clocks[i].apb;
}
static void set_clock(uint32_t mhz)
{
    for (int i = 0; i < 7; i++) if (clocks[i].cpu == mhz) { set_clock_idx(i); return; }
}

static void init(void)
{
    REG(WDT_CTL) &= ~1u;                                  // hardware watchdog off
    if (TEST < 7 || (TEST >= 9 && TEST != 14)) set_clock(MHZ);   // the sweep images (7, 8, 14) need the 52 MHz reset state
    pin_gpio_out(SYNC);
    pin_gpio_out(SIG);
    lo(SYNC); lo(SIG);
}

static void frame_start(void) { delay_ms(2); hi(SYNC); delay_cyc(cpu_mhz * 1000u); lo(SYNC); delay_us(500); hi(SYNC); }
static void frame_end(void) { lo(SYNC); }

// ---- TEST 1: GPIO timing. GPIO4 square waves from 100 us down to the fastest the CPU can write, then a binary
// counter on GPIO4,12,13,14,15 stepping every 10 us.
#if TEST == 1 || TEST == 0 || TEST == 7 || TEST == 8
static void body1(void)
{
    static const uint32_t half_us[] = { 100, 10, 1 };
    for (int k = 0; k < 3; k++) {
        for (int i = 0; i < 8; i++) { hi(SIG); delay_us(half_us[k]); lo(SIG); delay_us(half_us[k]); }
        delay_us(200);
    }
    for (int i = 0; i < 8; i++) { hi(SIG); lo(SIG); }     // back-to-back writes: shows the real minimum pulse
    delay_us(200);
    for (int i = 0; i < 8; i++) { hi(SIG); __asm__ volatile("nop;nop;nop;nop;nop;nop;nop;nop"); lo(SIG); __asm__ volatile("nop;nop;nop;nop"); }
    delay_us(200);
    for (int p = 12; p <= 15; p++) pin_gpio_out(p);
    for (uint32_t n = 0; n < 32; n++) {
        uint32_t m = ((n & 1) << SIG) | (((n >> 1) & 15) << 12);
        REG(GPIO_OUT_W1TC) = (1u << SIG) | (15u << 12);
        REG(GPIO_OUT_W1TS) = m;
        delay_us(10);
    }
    REG(GPIO_OUT_W1TC) = (1u << SIG) | (15u << 12);
}
#endif

// ---- TEST 2: UART TX. UART0 on GPIO1, UART1 on GPIO2. Several baud rates and frame formats.
#if TEST == 2 || TEST == 0 || TEST == 7 || TEST == 8
#define BAUD(b) ((apb_mhz * 1000000u) / (b))              // CLKDIV for a baud rate
static void uart_send(uint32_t base, uint32_t div, uint32_t conf0, const uint8_t *s, int n)
{
    REG(base + 0x14) = div;                               // CLKDIV: APB clocks per bit
    REG(base + 0x20) = conf0 | 3u << 16;                  // CONF0 + reset both FIFOs below
    REG(base + 0x20) = conf0;
    for (int i = 0; i < n; i++) {
        while (((REG(base + 0x1C) >> 16) & 0xFF) > 100) {}
        REG(base + 0x00) = s[i];
    }
    while (((REG(base + 0x1C) >> 16) & 0xFF) != 0) {}    // FIFO empty; last frame still shifting out
    delay_cyc((div * 14u * cpu_mhz) / apb_mhz);
}
// CONF0: bit0 parity odd, bit1 parity enable, 3:2 data bits (0..3 = 5..8), 5:4 stop (1 = 1, 2 = 1.5, 3 = 2), 8 break, 22 TXD invert
static void body2(void)
{
    static const uint8_t d1[] = { 0x55, 0x00, 0xFF, 0xA5, 'H', 'i' };
    static const uint8_t d2[] = { 0x55, 0x2A };
    pin_func(1, 0); pin_func(2, 2);                       // U0TXD on GPIO1, U1TXD on GPIO2 (IOMUX function 0 / 2)
    REG(UART0 + 0x28) = 0; REG(UART1 + 0x28) = 0;         // no flow control
    uart_send(UART0, BAUD(115200), 0x1C, d1, sizeof d1);
    uart_send(UART0, BAUD(9600),   0x1C, d1, sizeof d1);
    uart_send(UART0, BAUD(9600),   (3u << 2) | (1u << 4) | 2u, d1, sizeof d1);       // 8E1
    uart_send(UART0, BAUD(9600),   (3u << 2) | (1u << 4) | 3u, d1, sizeof d1);       // 8O1
    uart_send(UART0, BAUD(9600),   (3u << 2) | (3u << 4), d1, sizeof d1);            // 8N2
    uart_send(UART0, BAUD(9600),   (2u << 2) | (1u << 4), d1, sizeof d1);            // 7N1
    uart_send(UART0, BAUD(9600),   (0u << 2) | (1u << 4), d2, sizeof d2);            // 5N1
    uart_send(UART0, BAUD(9600),   (3u << 2) | (1u << 4) | (1u << 22), d2, sizeof d2); // 8N1 inverted TXD
    uart_send(UART1, BAUD(115200), (3u << 2) | (1u << 4), d1, sizeof d1);
    uart_send(UART1, BAUD(4800),   (3u << 2) | (1u << 4), d2, sizeof d2);
    REG(UART0 + 0x20) = (3u << 2) | (1u << 4) | (1u << 8);                     // break: TX held low for 2 ms
    delay_ms(2);
    REG(UART0 + 0x20) = (3u << 2) | (1u << 4);
    delay_us(200);
}
#endif

// ---- TEST 3: HSPI master on GPIO14 (CLK), 13 (MOSI), 12 (MISO), 15 (CS). Clock rates, modes, command/address/data.
#if TEST == 3 || TEST == 0 || TEST == 7 || TEST == 8
// SCLK = APB / (pre * n); the CLKCNT_N/H/L fields are 6 bits wide (n = 2..64), the prescaler 13 bits.
static void spi_clock(uint32_t pre, uint32_t n)
{
    REG(SPI1 + 0x18) = ((pre - 1) << 18) | ((n - 1) << 12) | (((n >> 1) - 1) << 6) | (n - 1);
}
// Start a transfer and wait for SPI_USR to clear. If it never does (about 3 ms), give up so the test cannot hang: GPIO4 gets
// 3 short pulses and the test goes on, so a capture shows how many transfers timed out.
static void spi_run(void)
{
    REG(SPI1 + 0x00) |= 1u << 18;
    uint32_t t = ccount() + cpu_mhz * 3000u;
    while (REG(SPI1 + 0x00) & (1u << 18)) {
        if ((int32_t)(ccount() - t) >= 0) { for (int i = 0; i < 3; i++) { hi(SIG); delay_us(20); lo(SIG); delay_us(20); } return; }
    }
}
// plain MOSI-only transfer of nbits from W0..
static void spi_out(int nbits, uint32_t w0, uint32_t w1)
{
    REG(SPI1 + 0x1C) = (1u << 27) | (1u << 4) | (1u << 5);                    // USR_MOSI, CS hold/setup
    REG(SPI1 + 0x20) = (uint32_t)(nbits - 1) << 17;
    REG(SPI1 + 0x40) = w0; REG(SPI1 + 0x44) = w1;
    spi_run();
}
static void body3(void)
{
    for (int p = 12; p <= 15; p++) pin_func(p, 2);        // HSPI MISO/MOSI/CLK/CS0
    REG(SPI1 + 0x08) = 0;                                 // CTRL: MSB-first bits, standard 1-bit
    REG(SPI1 + 0x34) = 0;                                 // PIN: CS0 enabled, CLK idles low
    REG(SPI1 + 0x14) = 0;
    static const struct { uint32_t pre, n; } rates[] = { { 20, 40 }, { 2, 40 }, { 1, 20 }, { 1, 8 }, { 1, 4 } };  // 100 kHz, 1, 4, 10, 20 MHz (at 80 MHz APB)
    for (unsigned r = 0; r < 5; r++) {
        spi_clock(rates[r].pre, rates[r].n);
        spi_out(8, 0xA5, 0);
        delay_us(50);
        spi_out(32, 0x11223344, 0);                       // byte order little endian: 0x44 goes first
        delay_us(50);
        spi_out(64, 0xDEADBEEF, 0x01234567);
        delay_us(100);
    }
    spi_clock(2, 40);                                     // 1 MHz: command 8 bit + address 24 bit + 16 dummy + data 32 bit
    REG(SPI1 + 0x1C) = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 27) | (1u << 4) | (1u << 5);
    REG(SPI1 + 0x24) = (7u << 28) | 0x9F;                 // USER2: command length-1, value
    REG(SPI1 + 0x20) = (23u << 26) | (31u << 17) | 15u;   // USER1: addr bits-1, MOSI bits-1, dummy cycles-1
    REG(SPI1 + 0x04) = 0xABCDEF00;                        // ADDR left aligned
    REG(SPI1 + 0x40) = 0x0F1E2D3C;
    spi_run();
    delay_us(100);
    REG(SPI1 + 0x34) = 1u << 29;                          // CLK idles high (CPOL = 1)
    REG(SPI1 + 0x1C) = (1u << 27) | (1u << 4) | (1u << 5) | (1u << 7);         // + CK_OUT_EDGE (CPHA = 1)
    spi_out(16, 0xA55A, 0);
    delay_us(100);
    REG(SPI1 + 0x34) = 0;
    REG(SPI1 + 0x1C) = (1u << 27) | (1u << 7);            // no CS setup/hold; CPOL 0, CPHA 1
    REG(SPI1 + 0x20) = 15u << 17;
    REG(SPI1 + 0x40) = 0xC3C3;
    spi_run();
    delay_us(100);
    REG(SPI1 + 0x1C) = (1u << 27) | (1u << 0) | (1u << 28) | (1u << 4) | (1u << 5);  // full duplex 16 bits (MISO = floating GPIO12)
    REG(SPI1 + 0x20) = (15u << 17) | (15u << 8);
    REG(SPI1 + 0x40) = 0x5AA5;
    spi_run();
    delay_us(100);
    for (int p = 12; p <= 15; p++) pin_gpio_out(p);       // park the pins again
    REG(GPIO_OUT_W1TC) = 15u << 12;
}
#endif

// ---- TEST 4: sigma-delta modulator on GPIO4: targets -128..127 at modulator clocks 80 MHz/(prescaler+1).
#if TEST == 4 || TEST == 0 || TEST == 7 || TEST == 8
static void body4(void)
{
    static const struct { uint32_t pre; int8_t t; } steps[] = {
        { 255, -128 }, { 255, -64 }, { 255, 0 }, { 255, 64 }, { 255, 127 }, { 255, -1 },
        { 79, 0 }, { 79, 32 }, { 39, 0 }, { 39, -100 },
    };
    REG(GPIO_PIN(SIG)) |= 1u;                             // GPIO4 driven by the modulator
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++) {
        REG(SIGMA_DELTA) = (1u << 16) | (steps[i].pre << 8) | (uint8_t)steps[i].t;
        delay_ms(2);
    }
    REG(SIGMA_DELTA) = 0;
    REG(GPIO_PIN(SIG)) &= ~1u;
    lo(SIG);
}
#endif

// ---- TEST 9: slow sigma-delta. Slowest modulator clock is prescaler 255 = 80 MHz/256 = 3.2 us per bit (256-bit frame = 819 us).
// Step i: prescaler pre, target t, 5 ms each, no calibration between steps. Each step is announced by a 100 us pulse on GPIO5 (SYNC).
#if TEST == 9
static void body9(void)
{
    static const struct { uint32_t pre; uint8_t t; } steps[] = {
        { 255, 1 }, { 255, 64 }, { 255, 85 }, { 255, 128 }, { 255, 192 }, { 255, 255 },
        { 191, 64 }, { 127, 64 }, { 63, 64 }, { 31, 64 }, { 15, 64 }, { 7, 64 }, { 3, 64 }, { 1, 64 }, { 0, 64 },
    };
    REG(GPIO_PIN(SIG)) |= 1u;
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++) {
        lo(SYNC); delay_us(50); hi(SYNC); delay_us(100); lo(SYNC); delay_us(50); hi(SYNC);
        REG(SIGMA_DELTA) = (1u << 16) | (steps[i].pre << 8) | steps[i].t;
        delay_ms(5);
    }
    REG(SIGMA_DELTA) = 0;
    REG(GPIO_PIN(SIG)) &= ~1u;
    lo(SIG);
}
#endif

// ---- TEST 13: sigma-delta matrix at the build's CPU clock (52/80/160 builds): prescaler x target. Step = SYNC dip + 100 us pulse, then 3 ms.
//  A: targets 64/128/192 at prescalers 255,128,64,32,16,8,4,2,1,0 (30 steps); B: targets 1,2,3,4,8,16,32,96,127,129,160,224,240,254,255 at prescaler 63.
// ---- TEST 14: sigma-delta at every CPU/APB clock step (52, 80, 115, 160, 173, 231, 320 MHz): step j announced by j+1 pulses of 200 us on GPIO5,
//  then (prescaler,target) = (255,64), (63,128), (15,192), 3 ms each, then GPIO5 low; software reset after the last step.
#if TEST == 13 || TEST == 14
static void sd_step(uint32_t pre, uint32_t t, uint32_t us)
{
    lo(SYNC); delay_us(50); hi(SYNC); delay_us(100); lo(SYNC); delay_us(50); hi(SYNC);
    REG(SIGMA_DELTA) = (1u << 16) | (pre << 8) | t;
    delay_us(us);
}
static void sd_begin(void) { REG(GPIO_PIN(SIG)) |= 1u; }
static void sd_end(void) { REG(SIGMA_DELTA) = 0; REG(GPIO_PIN(SIG)) &= ~1u; lo(SIG); }
#endif
#if TEST == 13
static void body13(void)
{
    static const uint16_t pres[] = { 255, 128, 64, 32, 16, 8, 4, 2, 1, 0 };
    static const uint8_t tg[] = { 1, 2, 3, 4, 8, 16, 32, 96, 127, 129, 160, 224, 240, 254, 255 };
    sd_begin();
    for (unsigned i = 0; i < sizeof pres / sizeof *pres; i++)
        for (uint32_t t = 64; t <= 192; t += 64) sd_step(pres[i], t, 3000);
    for (unsigned i = 0; i < sizeof tg; i++) sd_step(63, tg[i], 3000);
    sd_end();
}
#endif

// ---- TEST 5: FRC1/FRC2 timer counting rates. GPIO4 toggles every 1000 timer counts, polling the counter.
#if TEST == 5 || TEST == 0 || TEST == 7 || TEST == 8
static void frc2_run(uint32_t ctrl, int toggles)
{
    REG(FRC2 + 0x08) = 0;                                 // stop
    REG(FRC2 + 0x00) = 0;                                 // count = 0
    REG(FRC2 + 0x08) = ctrl | 0x80;
    uint32_t next = 1000;
    for (int i = 0; i < toggles; i++, next += 1000) {
        while (REG(FRC2 + 0x04) < next) {}
        if (i & 1) lo(SIG); else hi(SIG);
    }
    REG(FRC2 + 0x08) = 0;
    lo(SIG);
    delay_us(300);
}
static void body5(void)
{
    frc2_run(0 << 2, 6);                                  // /1: 1000 counts = 12.5 us at 80 MHz
    frc2_run(1 << 2, 6);                                  // /16: 200 us
    frc2_run(2 << 2, 4);                                  // /256: 3.2 ms
    REG(FRC1 + 0x08) = 0;
    for (int ps = 0; ps < 3; ps++) {                      // FRC1 counts down from load; toggle every 1000 counts
        uint32_t ctrl = (uint32_t)ps << 2;
        REG(FRC1 + 0x00) = 100000;
        REG(FRC1 + 0x08) = ctrl | 0x80;
        uint32_t next = 100000 - 1000;
        for (int i = 0; i < (ps == 2 ? 4 : 6); i++, next -= 1000) {
            while (REG(FRC1 + 0x04) > next) {}
            if (i & 1) lo(SIG); else hi(SIG);
        }
        REG(FRC1 + 0x08) = 0;
        lo(SIG);
        delay_us(300);
    }
}
#endif

// ---- TEST 6: instruction cache. The same toggling code runs from IRAM, then from flash (cold, then warm cache).
// 1500 toggle pairs = ~9 KB of straight-line code, so every 32-byte cache line it crosses is a visible miss.
#if TEST == 6 || TEST == 0 || TEST == 7 || TEST == 8
#define T1  "s32i %0, %1, 0\n"
#define T2  "s32i %2, %1, 4\n"
#define P4  T1 T2 T1 T2
#define P16 P4 P4 P4 P4
#define P64 P16 P16 P16 P16
#define P256 P64 P64 P64 P64
#define P1024 P256 P256 P256 P256
static void __attribute__((noinline, section(".iram.text"))) run_iram(void)
{
    uint32_t s = 1u << SIG;
    __asm__ volatile(P1024 : : "a"(s), "a"(0x60000304), "a"(s) : "memory");
}
// W1TS at +0, W1TC at +4 from 0x60000304: pointer register a(1) is the W1TS address; "%1,4" hits 0x60000308
static void __attribute__((noinline, section(".irom0.text"))) run_flash(void)
{
    uint32_t s = 1u << SIG;
    __asm__ volatile(P1024 : : "a"(s), "a"(0x60000304), "a"(s) : "memory");
}
static void body6(void)
{
    Cache_Read_Enable(0, 0, 1);
    run_iram(); delay_us(300);
    run_flash(); delay_us(300);                           // cold cache
    run_flash(); delay_us(300);                           // warm
}
#endif

// ---- TEST 10: iCache layout probe with data loads from the flash window (0x40280000+, flash offset 0x80000, unused area).
// Every probe is one pulse on GPIO4 around a single l32i, so pulse width = load latency (a miss adds the SPI refill, ~4 us at 40 MHz DIO).
// Probe flash CS (GPIO11 on ESP-12 modules; pad on the flash chip, pin 1 of the SOIC-8) on a third channel: each miss = one CS pulse.
// Phases, each announced by a low dip of 50 us on GPIO5 (SYNC) and p*20 us: 
//  1 line walk: 16 word reads at stride 4 (2 lines): cold, then warm.     miss only at index 0 and 8 when cold.
//  2 stride 32: 16 reads (16 lines): cold, then warm.
//  3 stride 64: 8 reads cold, then 8 of those at stride 32 offset 32 (the odd lines).
//  4 aliasing: for S = 1K,2K,4K,8K,16K,32K,64K,128K,256K, 5 probes: A, A+S, A, A+2S, A+S. Pulse 3 wide = A+S evicted A (direct-mapped
//    and S a multiple of the cache size). Pulse 5 wide with pulse 3 narrow = 2-way LRU, A+2S evicted A+S. All narrow = no alias.
//    The 9 groups are separated by 100 us. Emulator: 2 ways x 16 KB, so the first alias is S=16K.
#if TEST == 10 || TEST == 15 || TEST == 16 || TEST == 17
#if TEST == 16
#define PROBE_GAP 150      // a miss at /16 takes ~35 us; keep the probes well separated
#else
#define PROBE_GAP 8
#endif
static inline void probe(uint32_t addr)
{
    uint32_t m = 1u << SIG, tmp;
    __asm__ volatile("s32i %1, %2, 0\n memw\n l32i %0, %3, 0\n memw\n s32i %1, %4, 0\n memw\n"
                     : "=&a"(tmp) : "a"(m), "a"(0x60000304), "a"(addr), "a"(0x60000308) : "memory");
    (void)tmp;
    delay_us(PROBE_GAP);
}
static void phase(int p)
{
    lo(SYNC); delay_us(50); hi(SYNC);
    for (int i = 0; i < p; i++) { delay_us(20); lo(SYNC); delay_us(20); hi(SYNC); }
    delay_us(100);
}
#define FB 0x40280000u
#endif
#if TEST == 10
static void body10(void)
{
    Cache_Read_Enable(0, 0, 1);
    phase(1);
    for (int r = 0; r < 2; r++) { for (int i = 0; i < 16; i++) probe(FB + i * 4); delay_us(50); }
    phase(2);
    for (int r = 0; r < 2; r++) { for (int i = 0; i < 16; i++) probe(FB + 0x1000 + i * 32); delay_us(50); }
    phase(3);
    for (int i = 0; i < 8; i++) probe(FB + 0x2000 + i * 64);
    delay_us(50);
    for (int i = 0; i < 8; i++) probe(FB + 0x2000 + 32 + i * 64);
    delay_us(50);
    phase(4);
    for (int k = 0; k < 9; k++) {
        uint32_t a = FB + 0x4000 + k * 0x40, s = 0x400u << k;
        probe(a); probe(a + s); probe(a); probe(a + 2 * s); probe(a + s);
        delay_us(100);
    }
}
#endif

// ---- TEST 15: iCache capacity and associativity (follow-up to test 10, whose aliasing groups showed no conflict at all up to S = 128 KB).
// Capacity: for N = 128, 256, 512, 768, 1024, 1536, 2048 lines (32 B each, from 0x40280000): cache flush, two passes over the N lines. Phase k = 1..7.
//   Misses in pass 2 (CS pulses / wide GPIO4 pulses) show how many lines were lost.
// Associativity: for S = 4K, 8K, 16K, 32K, 64K (phases 8..12): flush, read A + k*S for k = 0..7 forward, then k = 7..0 backwards.
//   The hits at the start of the backward pass = how many same-set lines the cache keeps (LRU: ways).
#if TEST == 15
static void body15(void)
{
    static const uint16_t ns[] = { 128, 256, 512, 768, 1024, 1536, 2048 };
    static const uint32_t ss[] = { 4096, 8192, 16384, 32768, 65536 };
    for (unsigned k = 0; k < 7; k++) {
        Cache_Read_Enable(0, 0, 1);
        phase(k + 1);
        for (int pass = 0; pass < 2; pass++) {
            for (uint32_t i = 0; i < ns[k]; i++) probe(FB + i * 32);
            delay_us(100);
        }
    }
    for (unsigned k = 0; k < 5; k++) {
        Cache_Read_Enable(0, 0, 1);
        phase(8 + k);
        for (int j = 0; j < 8; j++) probe(FB + j * ss[k]);
        delay_us(50);
        for (int j = 7; j >= 0; j--) probe(FB + j * ss[k]);
        delay_us(100);
    }
}
#endif

// ---- TEST 16: does SPI0_CLOCK (0x60000218), not only SPI_CTRL (0x60000208), set the real flash clock? (follow-up to the Minespclone V64ae/ae
// observation that its SPI0_CLOCK programming is unconfirmed on hardware). Frame: the original SPI_CTRL then SPI_CLOCK as 32 bits each, MSB first,
// 10 us per bit on GPIO4 (bit 1 = high), each word started by a falling edge pair on GPIO5; then phases 1..10: write the setting, flush the cache,
// read 3 probes (line A miss, line B miss, line A hit); flash CS low time per miss = flash clock. Original values are restored after each phase.
//   1 original   2 CLOCK=0x80000000 (sysclk)   3 CLOCK /2 (N=1)   4 /4 (N=3)   5 /8 (N=7)   6 /16 (N=15)
//   7 CLOCK pre=1,N=1 (/4 by prescaler)   8 CLOCK=0 and CTRL bit 12 set (CTRL fast clock)   9 CLOCK=0 and CTRL bits 11:8 = 3 (CTRL divider)   10 CLOCK=0, CTRL as original
#if TEST == 16
#define SPI0_CTRL_A  (*(volatile uint32_t *)0x60000208)
#define SPI0_CLOCK_A (*(volatile uint32_t *)0x60000218)
static void send_word(uint32_t w)
{
    lo(SYNC); delay_us(30); hi(SYNC); delay_us(30); lo(SYNC); delay_us(30); hi(SYNC); delay_us(100);
    for (int i = 31; i >= 0; i--) { if ((w >> i) & 1) hi(SIG); else lo(SIG); delay_us(10); }
    lo(SIG); delay_us(100);
}
static void body16(void)
{
    uint32_t octrl = SPI0_CTRL_A, oclk = SPI0_CLOCK_A;
    send_word(octrl); send_word(oclk);
    for (int k = 1; k <= 10; k++) {
        phase(k);
        switch (k) {
        case 2: SPI0_CLOCK_A = 0x80000000u; break;
        case 3: SPI0_CLOCK_A = 0x1001u; break;
        case 4: SPI0_CLOCK_A = 0x3043u; break;
        case 5: SPI0_CLOCK_A = 0x70C7u; break;
        case 6: SPI0_CLOCK_A = 0xF1CFu; break;
        case 7: SPI0_CLOCK_A = 0x41001u; break;
        case 8: SPI0_CLOCK_A = 0; SPI0_CTRL_A = octrl | 0x1000u; break;
        case 9: SPI0_CLOCK_A = 0; SPI0_CTRL_A = (octrl & ~0x1F00u) | 0x0300u; break;
        case 10: SPI0_CLOCK_A = 0; break;
        default: break;
        }
        Cache_Read_Enable(0, 0, 1);
        probe(FB); probe(FB + 32); probe(FB);
        SPI0_CTRL_A = octrl; SPI0_CLOCK_A = oclk;
        delay_us(100);
    }
}
#endif

// ---- TEST 17: interrupt-driven timers, polled through the Xtensa INTERRUPT register (no vectors needed). GPIO4 goes high when a timer is
// armed and low when its interrupt bit shows up, so the pulse width is the timer period + latency. Phases (announced by SYNC pulses):
//   1 CCOMPARE0 (the CPU timer, Arduino's timer0, interrupt 6): 40 cycles, 10 us, 100 us, 1 ms, 3 times each
//   2 FRC1 (timer1, interrupt 9) with auto-reload, load 1000 counts /1 (12.5 us at 80 MHz APB): GPIO4 toggles on every interrupt, 8 times
//   3 FRC1 one-shot (no reload) 1000 counts /16 (200 us): one pulse, then a wait that must show no second interrupt (a short blip on GPIO4 if one appears)
//   4 FRC2 (interrupt 10) alarm: re-armed 4 times at count+2000 (25 us at 80 MHz), GPIO4 toggles on each
// Phases 5..7 repeat phase 4 with exactly one extra DPORT EDGE_INT_ENABLE bit (2, 3, 4). First capture of phase 4/5: FRC2 only reported with extra bits set (all of 2..4). On a timeout GPIO4 then also carries the pending INTERRUPT word (16 bits MSB first, 10 us each).
// Every wait times out after 3 ms with 3 short GPIO4 pulses, so a timer that never reports shows up instead of hanging the image.
// First real capture: phase 1 matched; phase 2 hung (FRC1 interrupt never visible) because DPORT EDGE_INT_ENABLE bit 1 was not set (added).
#if TEST == 17
static inline uint32_t rsr_interrupt(void) { uint32_t v; __asm__ volatile("rsr %0, interrupt" : "=a"(v)); return v; }
static inline void intclear(uint32_t m) { __asm__ volatile("wsr %0, intclear\n esync" :: "a"(m)); }
static inline void set_ccompare0(uint32_t v) { __asm__ volatile("wsr %0, ccompare0\n esync" :: "a"(v)); }
// Wait for interrupt bit(s) m in INTERRUPT, at most 'us' microseconds. On timeout GPIO4 gets 3 short pulses (the timer never reported) and 0 is returned.
static int wait_int(uint32_t m, uint32_t us)
{
    uint32_t end = ccount() + us * cpu_mhz;
    while (!(rsr_interrupt() & m)) {
        if ((int32_t)(ccount() - end) >= 0) {
            lo(SIG); delay_us(20);
            for (int i = 0; i < 3; i++) { hi(SIG); delay_us(2); lo(SIG); delay_us(2); }
            delay_us(50);
            uint32_t w = rsr_interrupt();                  // what was pending: 16 bits MSB first, 10 us each (bit 1 = high)
            for (int i = 15; i >= 0; i--) { if ((w >> i) & 1) hi(SIG); else lo(SIG); delay_us(10); }
            lo(SIG); delay_us(50);
            return 0;
        }
    }
    return 1;
}
static void body17(void)
{
    static const uint16_t us[4] = { 0, 10, 100, 1000 };
    REG(0x3FF00004) |= 2;                                  // DPORT EDGE_INT_ENABLE: TM1_EDGE_INT_ENABLE (FRC1 interrupt reaches the core only with this bit set)
    phase(1);
    for (int k = 0; k < 4; k++) for (int r = 0; r < 3; r++) {
        intclear(1u << 6);
        uint32_t t = ccount() + (k ? us[k] * cpu_mhz : 40);
        set_ccompare0(t);
        hi(SIG);
        wait_int(1u << 6, 3000);
        lo(SIG);
        intclear(1u << 6);
        delay_us(50);
    }
    phase(2);
    REG(FRC1 + 0x08) = 0; REG(FRC1 + 0x00) = 1000;
    intclear(1u << 9);
    REG(FRC1 + 0x08) = 0x80 | 0x40;                       // enable, auto reload, /1, edge
    for (int i = 0; i < 8; i++) {
        if (!wait_int(1u << 9, 3000)) break;
        intclear(1u << 9); REG(FRC1 + 0x0C) = 1;
        if (i & 1) lo(SIG); else hi(SIG);
    }
    REG(FRC1 + 0x08) = 0; lo(SIG); delay_us(100);
    phase(3);
    REG(FRC1 + 0x08) = 0; REG(FRC1 + 0x00) = 1000;
    intclear(1u << 9); REG(FRC1 + 0x0C) = 1;
    REG(FRC1 + 0x08) = 0x80 | (1 << 2);                   // enable, one-shot, /16
    hi(SIG);
    if (wait_int(1u << 9, 3000)) {
        lo(SIG);
        intclear(1u << 9); REG(FRC1 + 0x0C) = 1;
        delay_us(1000);
        if (rsr_interrupt() & (1u << 9)) { hi(SIG); delay_us(5); lo(SIG); }
    }
    REG(FRC1 + 0x08) = 0; delay_us(100);
    for (int ph = 4; ph <= 7; ph++) {
        phase(ph);
        if (ph >= 5) REG(0x3FF00004) = (REG(0x3FF00004) & ~0x1Cu) | (1u << (ph - 3));   // phases 5, 6, 7: only DPORT EDGE_INT_ENABLE bit 2, 3, 4 (plus bit 1)
        REG(FRC2 + 0x08) = 0; REG(FRC2 + 0x00) = 0;
        intclear(1u << 10);
        REG(FRC2 + 0x08) = 0x80;
        for (int i = 0; i < 4; i++) {
            intclear(1u << 10); REG(FRC2 + 0x0C) = 1;
            REG(FRC2 + 0x10) = REG(FRC2 + 0x04) + 2000;       // alarm 2000 counts (25 us at 80 MHz) from now
            hi(SIG);
            if (!wait_int(1u << 10, 3000)) break;
            lo(SIG);
            delay_us(50);
        }
        REG(FRC2 + 0x08) = 0; lo(SIG); delay_us(100);
    }
}
#endif

// ---- TESTS 11/12: I2S transmitter (11: words written by the CPU into the TX FIFO; 12: same words fed by the SLC DMA from a descriptor).
// Pins (Arduino-core I2S map, IOMUX function 1): GPIO15 = BCK (D8), GPIO2 = WS (D4), GPIO3 = DATA (RX pin). Capture BCK, WS, DATA, GPIO5, GPIO4.
// Variants (announced by n 20 us pulses on GPIO4): 1) 1 MHz BCK 16-bit stereo, 2) 2 MHz BCK, 3) 500 kHz BCK. Each sends 16 words
// (32 bits each: 0x5A5A0034, 0xA5A50134, 0x5A5A0234 ...) then stops. Test 12 reports on GPIO4: 1 short pulse after DMA completion, 3 pulses on timeout.
#if TEST == 11 || TEST == 12
#define I2S_BASE 0x60000E00u
#define SLC_BASE 0x60000B00u
#define I2S_R(o) REG(I2S_BASE + (o))
#define SLC_R(o) REG(SLC_BASE + (o))
static uint32_t i2s_words[16];
static void i2s_pins(void)
{
    pin_func(15, 1); pin_func(2, 1); pin_func(3, 1);
    rom_i2c_writeReg_Mask(0x67, 4, 4, 7, 7, 1);           // enable the audio clock output of the BBPLL (as the Arduino core does)
}
static void i2s_cfg(uint32_t clkm, uint32_t bck)
{
    I2S_R(0x08) = 0xF;                                    // reset TX/RX and both FIFOs
    I2S_R(0x08) = 0;
    I2S_R(0x08) = (clkm << 16) | (bck << 22);             // BITS_MOD = 0 (16 bit), master, stereo
    I2S_R(0x20) = 0;                                      // FIFO_CONF: CPU-fed FIFO (DSCR_EN = bit 12 is set for DMA)
    I2S_R(0x2C) = 0;
}
static void i2s_pulses(int n) { for (int i = 0; i < n; i++) { hi(SIG); delay_us(20); lo(SIG); delay_us(20); } }
#if TEST == 12
static uint32_t __attribute__((aligned(4))) dma_desc[3];
static void dma_send(void)
{
    SLC_R(0x00) = 3; SLC_R(0x00) = 0;                     // reset TX/RX links
    SLC_R(0x10) = 0xFFFFFFFFu; SLC_R(0x0C) = 0;           // clear + disable SLC interrupts
    SLC_R(0x00) = 1u << 12;                               // SLC mode 1 (as the Arduino core)
    dma_desc[0] = (1u << 31) | (1u << 30) | (64u << 12) | 64u;   // owner = DMA, eof, datalen 64 (16 words), blocksize 64
    dma_desc[1] = (uint32_t)i2s_words;
    dma_desc[2] = 0;
    I2S_R(0x20) = 1u << 12;                               // FIFO_CONF.DSCR_EN
    SLC_R(0x24) = (1u << 29) | ((uint32_t)dma_desc & 0xFFFFF);   // RX link start (memory -> I2S TX)
}
#endif
#if TEST == 12
#define BODY_I2S body12
#else
#define BODY_I2S body11
#endif
static void BODY_I2S(void)
{
    static const uint32_t cfg[3][2] = { { 10, 16 }, { 5, 16 }, { 20, 16 } };    // 160 MHz / (clkm * bck) = 1 MHz, 2 MHz, 0.5 MHz
    for (int i = 0; i < 16; i++) i2s_words[i] = ((i & 1) ? 0xA5A50000u : 0x5A5A0000u) + (i << 8) + 0x34u;
    i2s_pins();
    for (int v = 0; v < 3; v++) {
        i2s_pulses(v + 1);
        i2s_cfg(cfg[v][0], cfg[v][1]);
#if TEST == 11
        for (int i = 0; i < 16; i++) I2S_R(0x00) = i2s_words[i];
#else
        dma_send();
#endif
        delay_us(50);
        I2S_R(0x08) |= 1u << 8;                           // TX_START
#if TEST == 12
        uint32_t t = ccount() + cpu_mhz * 4000u;
        while (!(SLC_R(0x04) & (1u << 16))) {             // SLC_RX_DONE
            if ((int32_t)(ccount() - t) >= 0) { i2s_pulses(3); break; }
        }
        if ((int32_t)(ccount() - t) < 0) i2s_pulses(1);
#endif
        delay_ms(2);                                      // 16 words * 32 bits = 512 BCK = 512 us at 1 MHz; 1.02 ms at 500 kHz
        I2S_R(0x08) &= ~(1u << 8);
        delay_ms(1);
    }
    pin_func(15, 3); pin_func(2, 0); pin_func(3, 3);
}
#endif

#define BODY_CAT(a, b) a##b
#define BODY_EXP(a, b) BODY_CAT(a, b)
#define BODY_N BODY_EXP(body, TEST)
void __attribute__((section(".entry"), noreturn)) entry(void)
{
    init();
    for (;;) {
#define RUN(k) do { for (int i = 0; i < (k); i++) { hi(SYNC); delay_us(20); lo(SYNC); delay_us(20); } frame_start(); body##k(); frame_end(); delay_ms(20); } while (0)
#if TEST == 8
        // Stress sweep (survives its own resets with a counter in RTC user memory): 4 rounds of the safe clocks 52/80/160 MHz, then
        // one low-to-high ramp through every clock in the table (52, 80, 115, 160, 173, 231, 320), then a reset and the cycle starts again.
        // Clock step i (1-based index into the table) is announced by i pulses on GPIO5: 200 us wide in the safe rounds, 500 us in the ramp.
        volatile uint32_t *rtc = (volatile uint32_t *)0x60001200;
        if (rtc[0] != 0xC10C5EE9u) { rtc[0] = 0xC10C5EE9u; rtc[1] = 0; }
        uint32_t round = rtc[1];
        rtc[1] = round >= 4 ? 0 : round + 1;
        static const uint8_t safe[3] = { 0, 1, 3 };
        int n = round >= 4 ? 7 : 3;
        for (int j = 0; j < n; j++) {
            int idx = round >= 4 ? j : safe[j];
            set_clock_idx(idx);
            delay_ms(1);
            uint32_t w = round >= 4 ? 500 : 200;
            for (int i = 0; i <= idx; i++) { hi(SYNC); delay_us(w); lo(SYNC); delay_us(w); }
            RUN(1); RUN(2); RUN(3); RUN(4); RUN(5); RUN(6);
            delay_ms(20);
        }
        set_clock_idx(1); delay_ms(1);                    // PLL/x2 state survives a software reset: go back to 80 MHz first, or the next boot hangs at the old clock
        software_reset();
#elif TEST == 14
        for (int j = 0; j < 7; j++) {
            set_clock_idx(j);
            delay_ms(1);
            for (int i = 0; i <= j; i++) { hi(SYNC); delay_us(200); lo(SYNC); delay_us(200); }
            hi(SYNC); delay_cyc(cpu_mhz * 1000u); lo(SYNC); delay_us(500);       // calibration pulse for this clock
            sd_begin();
            sd_step(255, 64, 3000); sd_step(63, 128, 3000); sd_step(15, 192, 3000);
            sd_end();
            lo(SYNC);
            delay_ms(20);
        }
        set_clock_idx(1); delay_ms(1);                    // PLL/x2 state survives a software reset: go back to 80 MHz first, or the next boot hangs at the old clock
        software_reset();
#elif TEST == 7
        // clock sweep: 52 MHz (reset state), 80, 160 MHz (valid, non-overclocked PLL settings of cnlohr/nosdk8266); the whole
        // test set at each step. Step j is announced by j long (200 us) pulses on GPIO5, then the per-test k short pulses.
        static const uint8_t clk[3] = { 52, 80, 160 };
        for (int j = 0; j < 3; j++) {
            set_clock(clk[j]);
            delay_ms(1);
            for (int i = 0; i <= j; i++) { hi(SYNC); delay_us(200); lo(SYNC); delay_us(200); }
            RUN(1); RUN(2); RUN(3); RUN(4); RUN(5); RUN(6);
            delay_ms(20);
        }
        set_clock_idx(1); delay_ms(1);                    // PLL/x2 state survives a software reset: go back to 80 MHz first, or the next boot hangs at the old clock
        software_reset();                                 // back to the 52 MHz reset state
#elif TEST == 0
        // all tests in one image: test k is announced by k short (20 us) pulses on GPIO5, then the usual calibration frame
        RUN(1); RUN(2); RUN(3); RUN(4); RUN(5); RUN(6);
        delay_ms(50);
#else
        frame_start();
        BODY_N();
        frame_end();
        delay_ms(20);
#endif
    }
}
