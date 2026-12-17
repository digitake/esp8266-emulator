// ESP8266 memory map and peripheral register models.
#include "emu.h"
#include "components/spi_flash_chip.h"
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>

#define SLICE_TICKS (160u * 1000u)   // return to the host loop every 1 ms of virtual time

static uint32_t peri[PERI_SIZE / 4];      // 0x60000000..0x60000FFF backing store
static uint32_t dport[DPORT_SIZE / 4];    // 0x3FF00000..0x3FF3FFFF backing store
static uint32_t rng_state = 0x9E3779B9u;

static inline uint32_t rd32le(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

uint64_t now_us(void) { return (E.tick - E.tick_epoch) / 160; }

// ---------------------------------------------------------------- fault helpers
static void __attribute__((noreturn)) fault(uint32_t cause, uint32_t addr)
{
    cpu_exception(cause, addr, C.pc);
    if (E.fault_jmp) longjmp(*E.fault_jmp, 1);
    emu_halt("guest fault outside the run loop: cause %u addr %08x", cause, addr);
}

// ---------------------------------------------------------------- UART
// Modelled on the ESP8266 UART (TRM ch. 11; register map cross-checked with pvvx/esp8266web include/hw/uart_register.h
// and info/libs/bios/uartdev.c). One bit lasts 2*CLKDIV ticks (UART clock is 80 MHz, E.tick 160 MHz).
//  * TX: a 128-byte FIFO feeds a shifter that sends one frame per start+data+parity+stop bits; TXFIFO_CNT counts
//    only bytes still waiting. TXD_BRK holds the line low, TX_FLOW_EN waits for CTS.
//  * RX: bytes injected by the host arrive one frame apart into a 128-byte FIFO; parity/frame errors, break,
//    overflow, line inversion, baud mismatch, RX timeout and RTS flow control are derived from the line state.
//  * LOOPBACK connects TXD->RXD, RTS->CTS and DTR->DSR inside the chip.
//  * AUTOBAUD measures pulse widths of incoming frames (LOWPULSE/HIGHPULSE/PULSE_NUM).
#define U_RXFIFO_FULL 0
#define U_TXFIFO_EMPTY 1
#define U_PARITY_ERR 2
#define U_FRM_ERR 3
#define U_RXFIFO_OVF 4
#define U_DSR_CHG 5
#define U_CTS_CHG 6
#define U_BRK_DET 7
#define U_RXFIFO_TOUT 8
#define UF_SIZE 128
#define UP_SIZE 1024
typedef struct { uint8_t d, f; uint64_t due; uint32_t baud; } uart_pend_t;
typedef struct {
    uint32_t raw, ena, clkdiv, conf0, conf1;
    uint32_t autobaud, lowpulse, highpulse, pulse_num;
    uint8_t rx[UF_SIZE]; int rx_head, rx_count;
    uint8_t txq[UF_SIZE]; int tx_head, tx_count;
    int tx_active; uint8_t tx_cur; uint64_t tx_done;      // frame being shifted out
    uint64_t brk_start; int brk_sent;                      // TXD_BRK held since
    uart_pend_t pend[UP_SIZE]; int pend_head, pend_count; uint64_t rx_free;
    uint32_t host_baud; int host_inv;                      // external sender's line (0 = same as the UART)
    int cts_ext, dsr_ext;                                  // external CTS/DSR input level (1 = idle/deasserted)
    int cts_last, dsr_last;
    uint64_t last_rx, next;
} uart_t;
static uart_t uart[2];

static int uart_frame_halves(const uart_t *U)
{
    int nb = 5 + ((U->conf0 >> 2) & 3), pe = (U->conf0 >> 1) & 1, st = (U->conf0 >> 4) & 3;
    return (1 + nb + pe) * 2 + (st == 3 ? 4 : st == 2 ? 3 : 2);
}
static uint64_t uart_frame_ticks(const uart_t *U, uint32_t baud)
{
    uint64_t halves = (uint64_t)uart_frame_halves(U);
    if (baud) return halves * (80000000u / baud);
    return halves * U->clkdiv;
}
static int uart_rtsn(const uart_t *U)
{
    int n;
    if ((U->conf1 >> 23) & 1) n = U->rx_count >= (int)((U->conf1 >> 16) & 0x7F) ? 1 : 0;   // RX_FLOW: deassert when filling up
    else n = (U->conf0 >> 6 & 1) ? 0 : 1;                                                      // SW_RTS=1 pulls RTS low
    return n ^ (int)(U->conf0 >> 23 & 1);
}
static int uart_dtrn(const uart_t *U) { return ((U->conf0 >> 7 & 1) ? 0 : 1) ^ (int)(U->conf0 >> 24 & 1); }
static int uart_ctsn(const uart_t *U)
{
    int v = (U->conf0 >> 14 & 1) ? uart_rtsn(U) : U->cts_ext;
    return v ^ (int)(U->conf0 >> 20 & 1);
}
static int uart_dsrn(const uart_t *U)
{
    int v = (U->conf0 >> 14 & 1) ? uart_dtrn(U) : U->dsr_ext;
    return v ^ (int)(U->conf0 >> 21 & 1);
}

static int uart_parity_bit(const uart_t *U, uint8_t d)
{
    int x = __builtin_parity(d);
    return (U->conf0 & 1) ? !x : x;        // PARITY=1: odd parity (total ones odd), 0: even
}

// Measure what the baud detector sees in one frame of 'd' sent at 'baud' (bit widths in 80 MHz clocks).
static void uart_autobaud_frame(uart_t *U, uint8_t d, uint32_t baud)
{
    uint32_t tb = baud ? 80000000u / baud : U->clkdiv;
    int nb = 5 + ((U->conf0 >> 2) & 3), bits[16], n = 0;
    bits[n++] = 1; bits[n++] = 0;
    for (int i = 0; i < nb; i++) bits[n++] = (d >> i) & 1;
    if ((U->conf0 >> 1) & 1) bits[n++] = uart_parity_bit(U, d);
    bits[n++] = 1;
    int run = 1;
    for (int i = 1; i <= n; i++) {
        if (i < n && bits[i] == bits[i - 1]) { run++; continue; }
        if (i < n) U->pulse_num = (U->pulse_num + 1) & 0x3FF;
        if (i > 1 && i < n) {                       // runs touching the idle level are not complete pulses
            uint32_t w = run * tb; w = w > 12 ? w - 12 : 1;   // the ROM adds 12 back (uartdev.c: avg + 12)
            if (bits[i - 1] == 0) { if (!U->lowpulse || w < U->lowpulse) U->lowpulse = w; }
            else if (!U->highpulse || w < U->highpulse) U->highpulse = w;
        }
        run = 1;
    }
}

// A frame reached the receiver at time 'at'. 'f' carries UART_F_* flags from the sender.
static void uart_rx_arrive(uart_t *U, uint8_t d, int f, uint32_t baud, uint64_t at)
{
    int nb = 5 + ((U->conf0 >> 2) & 3);
    if (U->autobaud & 1) uart_autobaud_frame(U, d, baud);
    if (baud && U->clkdiv) {                          // sender and receiver disagree on the bit time
        uint32_t sd = 80000000u / baud;
        uint32_t diff = sd > U->clkdiv ? sd - U->clkdiv : U->clkdiv - sd;
        if (diff * 100 > U->clkdiv * 4) {             // > ~4% off: stop bit lands in a data bit
            f |= UART_F_FRAME;
            d = (uint8_t)(d ^ (d << 1) ^ 0xA5);
        }
    }
    d &= (uint8_t)((1u << nb) - 1);
    if (f & UART_F_BREAK) { d = 0; f |= UART_F_FRAME; }
    if ((f & UART_F_PARITY) && ((U->conf0 >> 1) & 1)) U->raw |= 1u << U_PARITY_ERR;
    if (f & UART_F_FRAME) U->raw |= 1u << U_FRM_ERR;
    if (f & UART_F_BREAK) U->raw |= 1u << U_BRK_DET;
    if (U->rx_count >= UF_SIZE) { U->raw |= 1u << U_RXFIFO_OVF; return; }
    U->rx[(U->rx_head + U->rx_count++) % UF_SIZE] = d;
    U->last_rx = at;
}

// Queue a frame from the outside world; it completes one frame time after the previous one on the wire.
static void uart_rx_queue(uart_t *U, uint8_t d, int f)
{
    if (U->pend_count >= UP_SIZE) { U->raw |= 1u << U_RXFIFO_OVF; return; }
    uint64_t start = U->rx_free > E.tick ? U->rx_free : E.tick;
    uint64_t ft = U->clkdiv ? uart_frame_ticks(U, U->host_baud) : 0;
    if (f & UART_F_BREAK) ft += ft;                   // a break is low for longer than a whole frame
    uart_pend_t *p = &U->pend[(U->pend_head + U->pend_count++) % UP_SIZE];
    p->d = d; p->f = (uint8_t)f; p->baud = U->host_baud; p->due = start + ft;
    U->rx_free = p->due;
}

static void uart_tx_finish(int u, uart_t *U)
{
    uint8_t b = U->tx_cur;
    int loop = (U->conf0 >> 14) & 1, ti = (U->conf0 >> 22) & 1, ri = (U->conf0 >> 19) & 1;
    U->tx_active = 0;
    if (loop) {
        // TXD (optionally inverted) feeds RXD (optionally inverted): unequal inversion reads as a low line
        if (ti != ri) uart_rx_arrive(U, 0, UART_F_BREAK, 0, U->tx_done);
        else uart_rx_arrive(U, b, 0, 0, U->tx_done);
    }
    uart_tx_byte(u, b);
}

static int uart_tx_blocked(const uart_t *U)
{
    if ((U->conf0 >> 8) & 1) return 1;                                  // TXD_BRK: line held low
    if (((U->conf0 >> 15) & 1) && uart_ctsn(U)) return 1;               // TX_FLOW_EN waits for CTS (active low)
    return 0;
}

static void uart_update(int u)
{
    uart_t *U = &uart[u];
    uint64_t now = E.tick;
    for (int guard = 0; guard < 4 * UF_SIZE; guard++) {
        int again = 0, chain = 0;
        if (U->tx_active && now >= U->tx_done) { uart_tx_finish(u, U); again = 1; chain = 1; }
        if (!U->tx_active && U->tx_count && !uart_tx_blocked(U) && U->clkdiv) {
            uint64_t t0 = chain ? U->tx_done : now;     // back-to-back when the previous frame just ended
            U->tx_cur = U->txq[U->tx_head]; U->tx_head = (U->tx_head + 1) % UF_SIZE; U->tx_count--;
            U->tx_active = 1; U->tx_done = t0 + uart_frame_ticks(U, 0);
            again = 1;
        }
        if (U->pend_count && now >= U->pend[U->pend_head].due) {
            uart_pend_t *p = &U->pend[U->pend_head];
            int ri = (U->conf0 >> 19) & 1, f = p->f;
            if (ri != U->host_inv) f |= UART_F_BREAK;       // inverted idle looks like a permanent break
            uart_rx_arrive(U, p->d, f, p->baud, p->due);
            U->pend_head = (U->pend_head + 1) % UP_SIZE; U->pend_count--;
            again = 1;
        }
        if (!again) break;
    }
    // TXD_BRK held for longer than a frame reads back as a break when looped back
    if (!((U->conf0 >> 8) & 1)) U->brk_start = 0, U->brk_sent = 0;
    else if (!U->brk_start) U->brk_start = now ? now : 1;
    if (U->brk_start && !U->brk_sent && U->clkdiv && now >= U->brk_start + 2 * uart_frame_ticks(U, 0)) {
        U->brk_sent = 1;
        if ((U->conf0 >> 14) & 1) uart_rx_arrive(U, 0, UART_F_BREAK, 0, now);
    }

    uint32_t full_thr = U->conf1 & 0x7F, tout_en = U->conf1 >> 31;
    // ESP8266 TRM 11.4.3: FULL is count > threshold (including threshold 0).
    if (U->rx_count > (int)full_thr) U->raw |= 1u << U_RXFIFO_FULL;
    if (U->tx_count <= (int)((U->conf1 >> 8) & 0x7F)) U->raw |= 1u << U_TXFIFO_EMPTY;
    int c = uart_ctsn(U), d = uart_dsrn(U);
    if (c != U->cts_last) { U->cts_last = c; U->raw |= 1u << U_CTS_CHG; }
    if (d != U->dsr_last) { U->dsr_last = d; U->raw |= 1u << U_DSR_CHG; }

    // next time something happens: RX timeout counts eight bit periods per threshold unit from the last byte
    uint64_t nx = UINT64_MAX;
    if (U->rx_count && tout_en && U->clkdiv && !(U->raw & (1u << U_RXFIFO_TOUT))) {
        uint64_t delay = 16ull * U->clkdiv * ((U->conf1 >> 24) & 0x7f);
        uint64_t t = U->last_rx + (delay ? delay : 1);
        if (now >= t) U->raw |= 1u << U_RXFIFO_TOUT; else nx = t;
    }
    if (U->tx_active && U->tx_done < nx) nx = U->tx_done;
    if (U->pend_count && U->pend[U->pend_head].due < nx) nx = U->pend[U->pend_head].due;
    if (U->brk_start && !U->brk_sent && U->clkdiv) {
        uint64_t t = U->brk_start + 2 * uart_frame_ticks(U, 0);
        if (t < nx) nx = t;
    }
    U->next = nx;
    uint32_t line = (uart[0].raw & uart[0].ena) | (uart[1].raw & uart[1].ena);
    if (line) E.irq_lines |= 1u << INUM_UART; else E.irq_lines &= ~(1u << INUM_UART);
    irq_update();
    soc_schedule();
}

void soc_uart_rx_flags(int u, const uint8_t *d, int n, int flags)
{
    uart_t *U = &uart[u & 1];
    for (int i = 0; i < n; i++) uart_rx_queue(U, d[i], flags);
    uart_update(u & 1);
}
void soc_uart_rx(int u, const uint8_t *d, int n) { soc_uart_rx_flags(u, d, n, 0); }
void soc_uart_break(int u) { uint8_t z = 0; soc_uart_rx_flags(u, &z, 1, UART_F_BREAK); }
void soc_uart_host_line(int u, uint32_t baud, int inverted)
{
    uart[u & 1].host_baud = baud; uart[u & 1].host_inv = inverted ? 1 : 0;
    uart_update(u & 1);
}
void soc_uart_set_cts(int u, int level) { uart[u & 1].cts_ext = level ? 1 : 0; uart_update(u & 1); }
void soc_uart_set_dsr(int u, int level) { uart[u & 1].dsr_ext = level ? 1 : 0; uart_update(u & 1); }
int soc_uart_rts(int u) { return uart_rtsn(&uart[u & 1]); }      // RTS pin level (0 = asserted)
int soc_uart_dtr(int u) { return uart_dtrn(&uart[u & 1]); }

static uint32_t uart_read(int u, uint32_t off)
{
    uart_t *U = &uart[u];
    if (E.tick >= U->next) uart_update(u);
    switch (off) {
    case 0x00: {
        if (!U->rx_count) return 0;
        uint8_t b = U->rx[U->rx_head];
        U->rx_head = (U->rx_head + 1) % UF_SIZE;
        U->rx_count--;
        uart_update(u);
        return b;
    }
    case 0x04: return U->raw;
    case 0x08: return U->raw & U->ena;
    case 0x0C: return U->ena;
    case 0x14: return U->clkdiv;
    case 0x18: return U->autobaud;
    case 0x1C: {
        int txd = !(((U->conf0 >> 8) & 1) ^ ((U->conf0 >> 22) & 1)) ? 1 : 0;   // idle high; TXD_BRK low; TXD_INV flips
        if (U->tx_active) txd = 1;
        return (uint32_t)(U->rx_count & 0xFF) | (uint32_t)(U->tx_count & 0xFF) << 16 | (1u << 15) |
               (uint32_t)uart_dsrn(U) << 13 | (uint32_t)uart_ctsn(U) << 14 |
               (uint32_t)uart_dtrn(U) << 29 | (uint32_t)uart_rtsn(U) << 30 | (uint32_t)txd << 31;
    }
    case 0x20: return U->conf0;
    case 0x24: return U->conf1;
    case 0x28: return U->lowpulse;
    case 0x2C: return U->highpulse;
    case 0x30: return U->pulse_num;
    case 0x78: return 0x062000;
    case 0x7C: return 0x0500;
    default:   return 0;
    }
}

static void uart_write(int u, uint32_t off, uint32_t v)
{
    uart_t *U = &uart[u];
    if (E.tick >= U->next) uart_update(u);
    switch (off) {
    case 0x00:
        if (U->tx_count < UF_SIZE) { U->txq[(U->tx_head + U->tx_count++) % UF_SIZE] = (uint8_t)v; }
        else U->raw |= 0;                                     // full: the byte is lost
        break;
    case 0x0C: U->ena = v & 0x1FF; break;
    case 0x10: U->raw &= ~v; break;
    case 0x14: U->clkdiv = v & 0xFFFFF; break;
    case 0x18:
        if ((v & 1) && !(U->autobaud & 1)) U->lowpulse = U->highpulse = U->pulse_num = 0;
        U->autobaud = v & 0xFF01;
        break;
    case 0x20:
        U->conf0 = v & 0x1FFFFFF;
        if (v & (1u << 17)) {
            U->rx_count = 0; U->rx_head = 0;
            U->raw &= ~((1u << U_RXFIFO_FULL) | (1u << U_RXFIFO_TOUT));
        }
        if (v & (1u << 18)) { U->tx_count = 0; U->tx_head = 0; }
        break;
    case 0x24: U->conf1 = v; break;
    default: return;
    }
    uart_update(u);
}

uint32_t soc_uart_baud(int u) { return uart[u].clkdiv ? 80000000u / uart[u].clkdiv : 0; }

static int pin_func(int pin);
// Is this UART's TX routed to a pad? U0TXD = GPIO1 function 0 (or GPIO15 function 4 after Serial.swap());
// U1TXD = GPIO2 function 2. Bytes sent while unrouted never reach the wire on a real board.
int soc_uart_on_pad(int u)
{
    if (u == 0) return pin_func(1) == 0 || pin_func(15) == 4;
    return pin_func(2) == 2;
}

// ---------------------------------------------------------------- GPIO
static uint32_t gpio_out, gpio_en, gpio_status, gpio_pin[16];
static uint32_t gp16_out, gp16_en, gp16_conf, gp16_func;
static int ext_level[17];          // -1 = not driven (pull-up), 0/1 = driven by the outside world
static uint32_t level_now;         // current pin levels 0..16
int pins_dirty;

static const uint8_t iomux_off[16] = { 0x34, 0x18, 0x38, 0x14, 0x3C, 0x40, 0x1C, 0x20, 0x24, 0x28, 0x2C, 0x30, 0x04, 0x08, 0x0C, 0x10 };

static int pin_func(int pin)
{
    uint32_t v = peri[(0x800 + iomux_off[pin]) / 4];
    return (int)(((v >> 4) & 3) | ((v >> 6) & 4));
}
static int gpio_func_of(int pin) { return (pin == 0 || pin == 2 || pin == 4 || pin == 5) ? 0 : 3; }

// Pin mode as the outside world sees it: 'o' GPIO output, 'p' GPIO input with the internal pull-up, 'z' GPIO input
// floating (no pull-up: what the board's own resistors make of it is hardware-dependent), 'u' UART/other function.
static char mode_now[17];

// Sigma-delta modulator (GPIO_SIGMA_DELTA 0x60000368: bit 16 enable, 15:8 prescaler, 7:0 signed target). It clocks at
// 80 MHz / (prescaler + 1) and feeds every pin whose GPIO_PINx bit 0 (SOURCE) is set. Density is (target + 128) / 256,
// produced by an 8-bit accumulator whose carry is the output bit (info/ in pvvx/esp8266web, TRM GPIO chapter).
#define SD_REG (peri[(0x300 + 0x68) / 4])
static uint64_t sd_ref;            // tick the accumulator was last cleared at

static int sd_enabled(void) { return (SD_REG >> 16) & 1; }
static int sd_density(void) { return (int)(int8_t)(SD_REG & 0xFF) + 128; }          // 0..255 of 256
static int pin_on_sd(int pin) { return pin < 16 && sd_enabled() && (gpio_pin[pin] & 1); }

// Exact output bit at an emulated tick: one modulator clock = 2 * (prescaler + 1) ticks of the 160 MHz timebase.
int soc_sd_bit_at(uint64_t tick)
{
    uint64_t period = 2ull * (((SD_REG >> 8) & 0xFF) + 1);
    uint64_t n = tick > sd_ref ? (tick - sd_ref) / period : 0;
    uint64_t d = (uint64_t)sd_density();
    return (int)(((n * d) >> 8) - (n ? (((n - 1) * d) >> 8) : 0));
}

// Duty in percent when the pin is driven by the modulator, else -1.
int soc_sd_duty(int pin)
{
    if (pin < 0 || pin > 15 || !pin_on_sd(pin)) return -1;
    return (sd_density() * 100 + 128) / 256;
}

static char pin_mode(int pin)
{
    if (pin == 16) return (gp16_en & 1) ? 'o' : 'z';
    if (pin_func(pin) != gpio_func_of(pin)) return 'u';
    if (gpio_en >> pin & 1) return pin_on_sd(pin) ? 's' : 'o';
    return (peri[(0x800 + iomux_off[pin]) / 4] & 0x80) ? 'p' : 'z';
}

void soc_pin_state(int pin, int *level, char *mode)
{
    *level = (level_now >> pin) & 1;
    *mode = mode_now[pin] ? mode_now[pin] : pin_mode(pin);
}

static int pin_level(int pin)
{
    if (pin == 16) {
        if (gp16_en & 1) return gp16_out & 1;
        return ext_level[16] >= 0 ? ext_level[16] : (gp16_func & (1u << 3)) ? 0 : 1;
    }
    int is_gpio = pin_func(pin) == gpio_func_of(pin);
    if (is_gpio && (gpio_en >> pin & 1)) {
        int out = pin_on_sd(pin) ? sd_density() >= 128 : (gpio_out >> pin) & 1;   // averaged level; exact bits: soc_sd_bit_at
        if (out && (gpio_pin[pin] & (1u << 2))) return ext_level[pin] >= 0 ? ext_level[pin] : 1;
        return out;
    }
    if (pin == 1 && !is_gpio) return 1;                         // U0TXD idles high
    if (ext_level[pin] >= 0) return ext_level[pin];
    if (pin == 15) return 0;                                    // boot strap pull-down on modules
    return 1;                                                   // pulled up (or floating, read as high)
}

static void gpio_irq_line(void)
{
    if (gpio_status) E.irq_lines |= 1u << INUM_GPIO; else E.irq_lines &= ~(1u << INUM_GPIO);
    irq_update();
}

void pin_edge(int pin, int level, char mode);
static void soc_i2c_step(void);   // main.c: timestamped transition record
static void soc_bitbang_spi_step(void);
static void soc_buzzer_step(uint32_t lv);
static void soc_la_step(uint32_t gpio_levels, uint32_t changed);
static void ssd1306_spi_byte(uint8_t b, int dc);

static void gpio_eval(void)
{
    uint32_t nl = 0;
    for (int p = 0; p <= 16; p++) nl |= (uint32_t)pin_level(p) << p;
    uint32_t changed = nl ^ level_now;
    for (int p = 0; p < 16; p++) {
        uint32_t type = (gpio_pin[p] >> 7) & 7, lv = (nl >> p) & 1, ch = (changed >> p) & 1;
        int hit = (type == 1 && ch && lv) || (type == 2 && ch && !lv) || (type == 3 && ch) ||
                  (type == 4 && !lv) || (type == 5 && lv);
        if (hit) gpio_status |= 1u << p;
        if (E.trace && ch) ev_log("gpio%d -> %u type %u hit %d status %04x", p, lv, type, hit, gpio_status);
    }
    level_now = nl;
    for (int p = 0; p <= 16; p++) {
        char m = pin_mode(p);
        if (m != mode_now[p] || (changed >> p & 1)) {
            mode_now[p] = m;
            pin_edge(p, (int)((nl >> p) & 1), m);
            pins_dirty = 1;
        }
    }
    gpio_irq_line();
    soc_i2c_step();
    soc_bitbang_spi_step();
    soc_buzzer_step(level_now);
    soc_la_step(level_now, changed);
}

int soc_get_input(int pin)
{
    if (pin < 0 || pin > 16) return -1;
    return ext_level[pin];
}

void soc_set_input(int pin, int level)
{
    if (pin < 0 || pin > 16) return;
    ext_level[pin] = level;
    gpio_eval();
    if (pin == 13 && pin_func(13) == 4) soc_uart_set_cts(0, level < 0 ? 1 : level);   // U0CTS on MTCK
}

// ---------------------------------------------------------------- RTC block (0x60000700)
// The RTC timer runs from the chip's internal ~150 kHz RC oscillator and keeps counting through deep sleep (it is
// the only thing that does, besides RTC memory and the scratch registers). RTC_CALIB_VALUE reports its period as
// microseconds * 4096, which is what the SDK/Arduino core use to turn deepSleep(us) into RTC ticks.
// Register map (pvvx/esp8266web info/libs/bios/rtc_dtm.c, include/hw/esp8266.h):
//   0x704 SLP_VAL  wake/match value for RTC_COUNTER     0x708 bit 20: enter sleep (rtc_enter_sleep, deep sleep)
//   0x71C COUNTER  free running                         0x720 INT_ENA  0x724 INT_CLR (write 1)  0x728 INT_ST
#define RTC_CAL_Q12  27307u                      // 6.667 us per RTC tick = 150.0 kHz
#define RTC_INT_MATCH 1u                         // INT_ST bit 0: RTC_COUNTER reached SLP_VAL
#define RTC_INT_ENA_OFF 0x720u
static uint32_t rtc_off;                         // RTC_COUNTER = rtc_off + E.tick / ticks-per-RTC-tick
static uint64_t rtc_due = UINT64_MAX;            // E.tick at which RTC_COUNTER reaches SLP_VAL
static uint32_t rtc_st;                          // latched INT_ST bits

static uint64_t rtc_count64(void) { return E.tick * 128ull / (5ull * RTC_CAL_Q12); }
uint32_t soc_rtc_count(void) { return rtc_off + (uint32_t)rtc_count64(); }
uint64_t soc_rtc_ticks(uint32_t n) { return ((uint64_t)n * 5ull * RTC_CAL_Q12 + 127) / 128; }

static void rtc_irq(void)
{
    if (rtc_st & peri[RTC_INT_ENA_OFF / 4] & 7) E.irq_lines |= 1u << INUM_RTC; else E.irq_lines &= ~(1u << INUM_RTC);
    irq_update();
}

// Arm the SLP_VAL match. A value that is not ahead of the counter never matches (the counter would have to wrap).
static void rtc_arm(void)
{
    int32_t delta = (int32_t)(peri[0x704 / 4] - soc_rtc_count());
    rtc_due = delta > 0 ? ((rtc_count64() + (uint64_t)delta) * 5ull * RTC_CAL_Q12 + 127) / 128 : UINT64_MAX;
    soc_schedule();
}

// RTC_CNTL bit 20 after system_deep_sleep_instant() (system_deep_sleep_local_2 -> IO_RTC_2 = 1 << 20): the chip powers down. Everything but the RTC
// domain is lost; the RTC timer wakes it at SLP_VAL by pulsing GPIO16, which only resets the chip if the board wires
// GPIO16 to RST (--gpio16-rst). The main loop owns the sleeping.
static void rtc_enter_sleep(void)
{
    rtc_arm();
    E.sleep_wake_tick = (rtc_due != UINT64_MAX && !E.rtc_unwired) ? rtc_due : UINT64_MAX;
    rtc_due = UINT64_MAX;
    longjmp(E.reset_jmp, RJ_DEEPSLEEP);
}

static uint32_t gpio_read(uint32_t off)
{
    switch (off) {
    case 0x00: return gpio_out;
    case 0x0C: return gpio_en;
    case 0x18: return (level_now & 0xFFFF) | (3u << 16);       // strapping: boot from flash
    case 0x1C: return gpio_status;
    case 0x70: return (1u << 31) | RTC_CAL_Q12;                 // RTC_CALIB_VALUE: ready, RTC clock period in us * 4096
    default:
        if (off >= 0x28 && off < 0x68) return gpio_pin[(off - 0x28) / 4];
        return peri[(0x300 + off) / 4];
    }
}

static void gpio_write(uint32_t off, uint32_t v)
{
    switch (off) {
    case 0x00: gpio_out = v & 0xFFFF; break;
    case 0x04: gpio_out |= v & 0xFFFF; break;
    case 0x08: gpio_out &= ~v; break;
    case 0x0C: gpio_en = v & 0xFFFF; pins_dirty = 1; break;
    case 0x10: gpio_en |= v & 0xFFFF; pins_dirty = 1; break;
    case 0x14: gpio_en &= ~v; pins_dirty = 1; break;
    case 0x1C: gpio_status = v & 0xFFFF; break;
    case 0x20: gpio_status |= v & 0xFFFF; break;
    case 0x24: gpio_status &= ~v; break;
    default:
        if (off >= 0x28 && off < 0x68) { gpio_pin[(off - 0x28) / 4] = v; break; }
        peri[(0x300 + off) / 4] = v;
        if (off == 0x68) { sd_ref = E.tick; pins_dirty = 1; break; }
        return;
    }
    gpio_eval();
}

// ---------------------------------------------------------------- FRC1 / FRC2 timers
typedef struct { uint32_t load, ctrl, count_at; uint64_t ref, expire; int running; } frc1_t;
typedef struct { uint32_t ctrl, count_at, alarm; uint64_t ref, alarm_tick; } frc2_t;
static frc1_t frc1;
static frc2_t frc2;

static uint32_t frc_period(uint32_t ctrl)
{
    uint32_t ps = (ctrl >> 2) & 3;
    return 2u * (ps == 0 ? 1 : ps == 1 ? 16 : 256);
}

static uint32_t frc1_count(void)
{
    if (!frc1.running) return frc1.count_at;
    uint64_t el = (E.tick - frc1.ref) / frc_period(frc1.ctrl);
    return el >= frc1.count_at ? 0 : frc1.count_at - (uint32_t)el;
}

static void frc1_start(void)
{
    frc1.ref = E.tick;
    frc1.running = (frc1.ctrl & 0x80) && frc1.count_at;
    if (frc1.running) frc1.expire = E.tick + (uint64_t)frc1.count_at * frc_period(frc1.ctrl);
}

static uint32_t frc2_count(void)
{
    if (!(frc2.ctrl & 0x80)) return frc2.count_at;
    return frc2.count_at + (uint32_t)((E.tick - frc2.ref) / frc_period(frc2.ctrl));
}

static void frc2_rebase(void)
{
    frc2.count_at = frc2_count();
    frc2.ref = E.tick;
}

static void frc2_sched(void)
{
    if (!(frc2.ctrl & 0x80)) { frc2.alarm_tick = UINT64_MAX; return; }
    uint32_t now = frc2_count();
    uint32_t d = frc2.alarm - now;
    uint64_t per = frc_period(frc2.ctrl);
    // ticks already elapsed in the current FRC2 period are kept so the alarm lands on the count edge
    uint64_t base = frc2.ref + (uint64_t)(now - frc2.count_at) * per;
    frc2.alarm_tick = base + (uint64_t)d * per;
    if (frc2.alarm_tick < E.tick) frc2.alarm_tick = E.tick;
}

static uint32_t timer_read(uint32_t off)
{
    switch (off) {
    case 0x00: return frc1.load;
    case 0x04: return frc1_count();
    case 0x08: return frc1.ctrl;
    case 0x20: return frc2.count_at;
    case 0x24: return frc2_count();
    case 0x28: return frc2.ctrl;
    case 0x30: return frc2.alarm;
    default:   return peri[(0x600 + off) / 4];
    }
}

static void timer_write(uint32_t off, uint32_t v)
{
    switch (off) {
    case 0x00: frc1.load = v & 0x7FFFFF; frc1.count_at = frc1.load; frc1_start(); break;
    case 0x08: frc1.count_at = frc1_count(); frc1.ctrl = v; frc1_start(); break;
    case 0x0C: break;                                       // FRC1 int clear
    case 0x20: frc2.count_at = v; frc2.ref = E.tick; frc2_sched(); break;
    case 0x28: frc2_rebase(); frc2.ctrl = v; frc2_sched(); break;
    case 0x2C: break;                                       // FRC2 int clear
    case 0x30: frc2.alarm = v; frc2_sched(); break;
    default:   peri[(0x600 + off) / 4] = v; return;
    }
    soc_schedule();
}

// ---------------------------------------------------------------- hardware watchdog
// Register semantics: Cesanta's measured esp_hw_wdt_register.h (a231435), checked
// against this SDK's wdt_init. Bit 2 disables stage 1; reload n = 2^(16+n)
// 80 MHz APB clocks, independent of the CPU's 80/160 MHz selection.
static struct {
    uint32_t ctrl, reload[2], stage, count;
    uint64_t due;
} wdt;

static uint32_t wdt_count(void)
{
    if (!(wdt.ctrl & 1) || wdt.due == UINT64_MAX) return wdt.count;
    return E.tick >= wdt.due ? 0 : (uint32_t)((wdt.due - E.tick + 1) / 2);
}

static uint32_t wdt_reload(unsigned stage)
{
    return 1u << (16 + (wdt.reload[stage] & 15));
}

static void wdt_feed(void)
{
    wdt.stage = 0;
    wdt.count = wdt_reload(0);
    wdt.due = (wdt.ctrl & 1) && !(dport[0x18 / 4] & 8)
              ? E.tick + 2ull * wdt.count : UINT64_MAX;
}

static uint32_t wdt_read(uint32_t off)
{
    switch (off) {
    case 0: return wdt.ctrl;
    case 4: return wdt.reload[0];
    case 8: return wdt.reload[1];
    case 12: return wdt_count();
    case 16: return wdt.stage;
    default: return 0;
    }
}

static void wdt_write(uint32_t off, uint32_t v)
{
    switch (off) {
    case 0: {
        uint32_t old = wdt.ctrl;
        wdt.count = wdt_count();
        wdt.ctrl = v;
        if (!(v & 1)) wdt.due = UINT64_MAX;
        else if (!(old & 1)) wdt_feed();
        break;
    }
    case 4: wdt.reload[0] = v & 15; break;
    case 8: wdt.reload[1] = v & 15; break;
    case 20: if ((v & 0xff) == 0x73) wdt_feed(); break;
    case 24: if ((v & 0xff) == 0x73) wdt.stage = 0; break;
    }
    soc_schedule();
}

static void wdt_event(void)
{
    while (E.tick >= wdt.due) {
        if ((wdt.ctrl & 4) || (wdt.stage && !(wdt.ctrl & 2))) emu_watchdog_reset();
        if (!wdt.stage) {
            wdt.stage = 1;
            if (dport[1] & 1) irq_raise_edge(INUM_WDT);
        }
        wdt.count = wdt_reload((wdt.ctrl & 2) ? 0 : 1);
        wdt.due += 2ull * wdt.count;
    }
}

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

#define SPI0 (0x200 / 4)
#define SPI0_CTRL_REG  (SPI0 + 2)
#define SPI0_USER_REG  (SPI0 + 7)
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

// ---- HSPI (SPI1 @ 0x60000100) + External SPI TFT Component (src/components/tft_spi.c) ----
#define SPI1 (0x100 / 4)

static uint64_t hspi_tx_bytes = 0;

void soc_hspi_stats(uint64_t *tx_bytes, uint64_t *pixels)
{
    if (tx_bytes) *tx_bytes = hspi_tx_bytes;
    if (pixels) *pixels = tft_spi_pixel_count();
}

static void soc_i2c_feed(int sda, int scl);
static int  soc_fdual_ssd_map(void);
static void hspi_done(void);
// ---- HSPI master engine ----
// Register map and bit meanings follow pvvx/esp8266web include/hw/spi_register.h. A USR transaction runs
// COMMAND -> ADDR -> DUMMY -> (MOSI then MISO, or MOSI+MISO together with DOUTDIN). Command and address go out
// MSB first (ADDR is left aligned in SPI_ADDR); data comes from / goes to W0..W15 (W8.. with *_HIGHPART) using
// WR/RD_BIT_ORDER (CTRL bits 26/25) and WR/RD_BYTE_ORDER (USER bits 11/10). Widths: DUAL/DIO = 2, QUAD/QIO = 4
// (USER bits 12..15 for writes, CTRL bits 14/20/23/24 for reads). The transfer takes
// beats * 2 * (CLKDIV_PRE+1)(CLKCNT_N+1) ticks (160 ticks/us, APB 80 MHz), or 2 ticks/beat with CLK_EQU_SYSCLK
// (SPI_CLOCK bit 31 or GPIO_MUX_CFG bit 9); SPI_USR stays set in SPI_CMD until then.
#define H_CMD    0
#define H_ADDR   1
#define H_CTRL   2
#define H_CTRL2  5
#define H_CLOCK  6
#define H_USER   7
#define H_USER1  8
#define H_USER2  9
#define H_SLAVE  12
#define H_W0     16
#define HSPI_MAXBITS 640

static soc_hspi_slave_fn hspi_slave_fn;
static void *hspi_slave_ctx;
static uint64_t hspi_busy_until;

void soc_hspi_set_slave(soc_hspi_slave_fn fn, void *ctx) { hspi_slave_fn = fn; hspi_slave_ctx = ctx; }

static uint32_t hspi_beat_in(int phase, uint32_t out, int width)
{
    if (hspi_slave_fn) return hspi_slave_fn(hspi_slave_ctx, phase, out, width) & ((1u << width) - 1);
    return pin_level(12) ? (1u << width) - 1 : 0;      // no slave: MISO (GPIO12) as the pin reads
}

static uint64_t hspi_clk_ticks(void)
{
    uint32_t clk = peri[SPI1 + H_CLOCK];
    if ((clk & (1u << 31)) || (peri[0x800 / 4] & (1u << 9))) return 2;
    uint64_t pre = ((clk >> 18) & 0x1FFF) + 1, n = ((clk >> 12) & 0x3F) + 1;
    return 2 * pre * n;
}

static inline int hspi_get_bit(int k, bool byte_be, bool lsb, int base_words)
{
    int i = k >> 3, w = i >> 2, sh = byte_be ? (3 - (i & 3)) * 8 : (i & 3) * 8;
    if (base_words + w >= 16) return 0;
    uint8_t b = (uint8_t)(peri[SPI1 + H_W0 + base_words + w] >> sh);
    return (b >> (lsb ? (k & 7) : 7 - (k & 7))) & 1;
}

static inline void hspi_put_bit(int k, int v, bool byte_be, bool lsb, int base_words)
{
    int i = k >> 3, w = i >> 2, sh = byte_be ? (3 - (i & 3)) * 8 : (i & 3) * 8;
    if (base_words + w >= 16) return;
    uint32_t *r = &peri[SPI1 + H_W0 + base_words + w];
    uint32_t m = 1u << (sh + (lsb ? (k & 7) : 7 - (k & 7)));
    *r = v ? (*r | m) : (*r & ~m);
}

// Drive nb bits (one per array entry, MSB first) at the given width; returns received bits in rx[] if non-NULL.
// Width-1 phases are also decoded to bytes for the attached TFT / OLED.
static uint64_t hspi_phase(int phase, const uint8_t *tx, uint8_t *rx, int nb, int width, bool feed, bool fdual,
                           int fdual_ssd, int st_active, int st_dc, int ssd_active, int ssd_dc)
{
    uint64_t beats = 0;
    uint32_t acc = 0; int nacc = 0;
    for (int k = 0; k < nb; k += width, beats++) {
        uint32_t out = 0;
        for (int j = 0; j < width; j++) out = (out << 1) | ((k + j < nb && tx) ? tx[k + j] : 0);
        uint32_t in = hspi_beat_in(phase, out, width);
        if (rx) for (int j = 0; j < width && k + j < nb; j++) rx[k + j] = (in >> (width - 1 - j)) & 1;
        if (!feed) continue;
        if (width == 1) {
            acc = (acc << 1) | out; nacc++;
            if (nacc == 8) {
                hspi_tx_bytes++;
                if (st_active) tft_spi_feed_byte((uint8_t)acc, st_dc);
                if (ssd_active) ssd1306_spi_byte((uint8_t)acc, ssd_dc);
                acc = 0; nacc = 0;
            }
        } else if (width == 2 && fdual) {           // 2 bits/clock: high bit -> GPIO12 (MISO), low -> GPIO13 (MOSI)
            int miso_lv = (out >> 1) & 1, mosi_lv = out & 1;
            if (fdual_ssd == 1)      soc_i2c_feed(mosi_lv, miso_lv);   // SDA=13, SCL=12
            else if (fdual_ssd == 2) soc_i2c_feed(miso_lv, mosi_lv);   // SDA=12, SCL=13 (swapped)
            if ((k & 7) == 6) hspi_tx_bytes++;
        }
    }
    if (feed && width == 1 && nacc) {              // partial byte: pad with zeros
        acc <<= 8 - nacc;
        hspi_tx_bytes++;
        if (st_active) tft_spi_feed_byte((uint8_t)acc, st_dc);
        if (ssd_active) ssd1306_spi_byte((uint8_t)acc, ssd_dc);
    }
    return beats;
}

void soc_hspi_command(uint32_t cmd)
{
    if (!(cmd & (1u << 18))) return; // SPIUSR / SPIBUSY
    uint32_t ctrl  = peri[SPI1 + H_CTRL];
    uint32_t user  = peri[SPI1 + H_USER];
    uint32_t user1 = peri[SPI1 + H_USER1];
    uint32_t user2 = peri[SPI1 + H_USER2];
    int st_dc = 1;
    bool st_active = tft_spi_hspi_active(gpio_out, &st_dc);
    extern bool ssd_hspi_active_check(int *dc_out);
    int ssd_dc_val = 1;
    bool ssd_active = ssd_hspi_active_check(&ssd_dc_val);
    bool fdual = (user & (1u << 12)) != 0;                 // SPI_FWRITE_DUAL
    int  fdual_ssd = fdual ? soc_fdual_ssd_map() : 0;
#define PH(ph, tx, rx, nb, w, feed) hspi_phase(ph, tx, rx, nb, w, feed, fdual && (ph) == HSPI_PH_DATA, fdual_ssd, st_active, st_dc, ssd_active, ssd_dc_val)

    static uint8_t tx[HSPI_MAXBITS], rx[HSPI_MAXBITS];
    uint64_t beats = 0;
    if (user & (1u << 5)) beats += (peri[SPI1 + H_CTRL2] & 0xF) + 1;          // CS_SETUP: setup_time + 1
    if (user & (1u << 31)) {                                                  // USR_COMMAND, 1 bit/clock
        int n = (int)((user2 >> 28) & 0xFu) + 1;
        for (int i = 0; i < n; i++) tx[i] = (user2 >> (n - 1 - i)) & 1;
        beats += PH(HSPI_PH_CMD, tx, NULL, n, 1, true);
    }
    if (user & (1u << 30)) {                                                  // USR_ADDR (left aligned in SPI_ADDR)
        int n = (int)((user1 >> 26) & 0x3Fu) + 1;
        if (n > 32) n = 32;
        uint32_t a = peri[SPI1 + H_ADDR];
        for (int i = 0; i < n; i++) tx[i] = (a >> (31 - i)) & 1;
        int w = (user & (1u << 15)) ? 4 : (user & (1u << 14)) ? 2 : 1;        // FWRITE_QIO / FWRITE_DIO
        beats += PH(HSPI_PH_ADDR, tx, NULL, n, w, w == 1);
    }
    if (user & (1u << 29)) beats += ((user1 & 0xFFu) + 1);                    // USR_DUMMY: dummy cycles
    bool wr_be = (user & (1u << 11)) != 0, rd_be = (user & (1u << 10)) != 0;
    bool wr_lsb = (ctrl & (1u << 26)) != 0, rd_lsb = (ctrl & (1u << 25)) != 0;
    int  mosi_base = (user & (1u << 25)) ? 8 : 0, miso_base = (user & (1u << 24)) ? 8 : 0;
    bool duplex = (user & 1u) != 0;
    int  rw = (ctrl & (1u << 24)) ? 4 : (ctrl & (1u << 20)) ? 4 : (ctrl & (1u << 23)) ? 2 : (ctrl & (1u << 14)) ? 2 : 1;
    int  ww = (user & ((1u << 15) | (1u << 13))) ? 4 : (user & ((1u << 14) | (1u << 12))) ? 2 : 1;
    int  nm = 0, nr = 0;
    if (user & (1u << 27)) {                                                  // USR_MOSI
        nm = (int)((user1 >> 17) & 0x1FFu) + 1;
        if (nm > HSPI_MAXBITS) nm = HSPI_MAXBITS;
        for (int i = 0; i < nm; i++) tx[i] = (uint8_t)hspi_get_bit(i, wr_be, wr_lsb, mosi_base);
    }
    if (user & (1u << 28)) {
        nr = (int)((user1 >> 8) & 0x1FFu) + 1;
        if (nr > HSPI_MAXBITS) nr = HSPI_MAXBITS;
    }
    if (nm && duplex) {                          // DOUTDIN: MISO is sampled during the MOSI phase and overwrites the buffer
        beats += PH(HSPI_PH_DATA, tx, rx, nm, ww, ww == 1 || fdual);
        for (int i = 0; i < nm; i++) hspi_put_bit(i, rx[i], rd_be, rd_lsb, miso_base);
    } else {
        if (nm) beats += PH(HSPI_PH_DATA, tx, NULL, nm, ww, ww == 1 || fdual);
        if (nr) {
            memset(tx, 0, (size_t)nr);
            beats += PH(HSPI_PH_READ, tx, rx, nr, rw, false);
            for (int i = 0; i < nr; i++) hspi_put_bit(i, rx[i], rd_be, rd_lsb, miso_base);
        }
    }
#undef PH
    if (user & (1u << 4)) beats += ((peri[SPI1 + H_CTRL2] >> 4) & 0xF) + 1;   // CS_HOLD: hold_time + 1
    uint64_t start = E.tick > hspi_busy_until ? E.tick : hspi_busy_until;
    hspi_busy_until = start + beats * hspi_clk_ticks();
    if (hspi_busy_until <= E.tick) { hspi_done(); return; }
    peri[SPI1 + H_CMD] |= (1u << 18);              // SPI_USR stays set until the clocks have run
    soc_schedule();
}

// Called from the scheduler once the transfer's clocks have elapsed.
static void hspi_done(void)
{
    hspi_busy_until = 0;
    peri[SPI1 + H_CMD] &= ~(1u << 18);
    peri[SPI1 + H_SLAVE] |= 1u << 4;               // SPI_TRANS_DONE
    if (peri[SPI1 + H_SLAVE] & (1u << 9)) irq_raise_edge(INUM_SPI);   // SPI_TRANS_DONE_EN
}

// ---- Bit-banged I2C + Virtual SSD1306 (Rev 1.5) 128x64 OLED Display ----
#define SSD1306_MAX_W 128
#define SSD1306_MAX_H 64
#define SSD1306_PAGES (SSD1306_MAX_H / 8)
#define SSD1306_PLANE_HIST 8
#define SSD1306_GREY_WINDOW_US 300000ULL

enum { I2C_IDLE = 0, I2C_ADDR = 1, I2C_ACK_ADDR = 2, I2C_DATA = 3, I2C_ACK_DATA = 4, I2C_IGNORE = 5 };

typedef struct {
    uint64_t ts_us;
    uint8_t contrast;
    bool valid;
    uint8_t bits[SSD1306_MAX_H * SSD1306_MAX_W];
} SsdPlaneSnap;

static bool ssd_enabled = false;
static int ssd_bus_mode = SSD_BUS_I2C;
static int ssd_sda_pin = 2, ssd_scl_pin = 12, ssd_w = 128, ssd_h = 64;
static int ssd_mosi_pin = 13, ssd_sck_pin = 14, ssd_dc_pin = 5, ssd_cs_pin = 15;
static int ssd_color_mode = SSD_COLOR_YELLOW_BLUE, ssd_rot = 0;
static int ssd_bb_prev_sck = 0, ssd_bb_bits = 0;
static uint8_t ssd_bb_shift = 0;
static uint8_t ssd_addr = 0x3C;
static int i2c_prev_sda = 1, i2c_prev_scl = 1;
static int i2c_state = I2C_IDLE, i2c_bits = 0;
static uint8_t i2c_shift = 0;
static bool ssd_ctrl_next = true, ssd_co = false, ssd_dc = false;
static uint8_t ssd_mem_mode = 2; // 0=horiz, 1=vert, 2=page (Rev 1.5 reset = page)
static uint8_t ssd_col = 0, ssd_page = 0;
static uint8_t ssd_col_start = 0, ssd_col_end = 127;
static uint8_t ssd_page_start = 0, ssd_page_end = 7;
static uint8_t ssd_cmd_pending = 0, ssd_cmd_args_left = 0, ssd_cmd_arg_idx = 0;
static uint8_t ssd_cmd_args[8];
// SSD1306 Rev 1.5 display control registers (reset defaults per Section 8.5 / Table 9-1)
static uint8_t ssd_start_line = 0;     // 40h..7Fh (0..63)
static uint8_t ssd_disp_offset = 0;    // D3h (0..63)
static uint8_t ssd_mux_ratio = 64;     // A8h (N+1, reset = 64)
static uint8_t ssd_contrast = 0x7Fu;   // 81h (0..255, reset = 7Fh)
static bool ssd_seg_remap = false;     // A0h/A1h
static bool ssd_com_flip = false;      // C0h/C8h
static bool ssd_invert = false;        // A6h/A7h
static bool ssd_entire_on = false;     // A4h/A5h
static bool ssd_display_on = false;    // AEh/AFh
static bool ssd_zoom = false;          // D6h bit 0
static uint8_t ssd_gddram[SSD1306_PAGES * SSD1306_MAX_W];
static uint64_t ssd_i2c_bytes = 0, ssd_data_bytes = 0;
static SsdPlaneSnap ssd_hist[SSD1306_PLANE_HIST];
static int ssd_hist_head = 0;
static bool ssd_dirty_since_cap = false;

static int soc_fdual_ssd_map(void)
{
    if (!ssd_enabled || ssd_bus_mode != SSD_BUS_I2C) return 0;
    if (ssd_sda_pin == 13 && ssd_scl_pin == 12) return 1; // Normal: MOSI(13)=SDA, MISO(12)=SCL
    if (ssd_sda_pin == 12 && ssd_scl_pin == 13) return 2; // Swapped: MISO(12)=SDA, MOSI(13)=SCL
    return 0;
}

bool ssd_hspi_active_check(int *dc_out)
{
    if (!ssd_enabled || ssd_bus_mode != SSD_BUS_HSPI) return false;
    if (ssd_cs_pin >= 0 && ((gpio_out >> ssd_cs_pin) & 1u)) return false;
    if (dc_out) *dc_out = (ssd_dc_pin >= 0) ? (int)((gpio_out >> ssd_dc_pin) & 1u) : 1;
    return true;
}

void soc_ssd1306_clear(void)
{
    memset(ssd_gddram, 0, sizeof(ssd_gddram));
    memset(ssd_hist, 0, sizeof(ssd_hist));
    ssd_hist_head = 0;
    ssd_dirty_since_cap = false;
    ssd_bb_bits = 0; ssd_bb_shift = 0;
}

void soc_ssd1306_config_ex(const ssd1306_cfg_t *cfg)
{
    if (!cfg) return;
    ssd_enabled = cfg->enabled;
    ssd_bus_mode = (cfg->bus_mode >= 0 && cfg->bus_mode <= SSD_BUS_BITBANG_SPI) ? cfg->bus_mode : SSD_BUS_I2C;
    ssd_sda_pin = cfg->sda_pin;
    ssd_scl_pin = cfg->scl_pin;
    ssd_addr = cfg->addr & 0x7Fu;
    ssd_mosi_pin = cfg->mosi_pin;
    ssd_sck_pin = cfg->sck_pin;
    ssd_dc_pin = cfg->dc_pin;
    ssd_cs_pin = cfg->cs_pin;
    if (cfg->w > 0 && cfg->w <= SSD1306_MAX_W) ssd_w = cfg->w;
    if (cfg->h > 0 && cfg->h <= SSD1306_MAX_H) ssd_h = cfg->h;
    ssd_color_mode = (cfg->color_mode >= 0 && cfg->color_mode <= SSD_COLOR_YELLOW) ? cfg->color_mode : SSD_COLOR_YELLOW_BLUE;
    ssd_rot = cfg->rotation & 3;
    ssd_col_end = (uint8_t)(ssd_w - 1);
    ssd_page_end = (uint8_t)((ssd_h / 8) - 1);
    memset(ssd_hist, 0, sizeof(ssd_hist));
    ssd_hist_head = 0;
    ssd_dirty_since_cap = false;
    ssd_bb_bits = 0; ssd_bb_shift = 0;
}

void soc_ssd1306_get_config(ssd1306_cfg_t *out)
{
    if (!out) return;
    out->enabled = ssd_enabled;
    out->bus_mode = ssd_bus_mode;
    out->sda_pin = ssd_sda_pin;
    out->scl_pin = ssd_scl_pin;
    out->addr = ssd_addr;
    out->mosi_pin = ssd_mosi_pin;
    out->sck_pin = ssd_sck_pin;
    out->dc_pin = ssd_dc_pin;
    out->cs_pin = ssd_cs_pin;
    out->w = ssd_w;
    out->h = ssd_h;
    out->color_mode = ssd_color_mode;
    out->rotation = ssd_rot;
}

void soc_ssd1306_config(bool enabled, int sda_pin, int scl_pin, uint8_t addr, int w, int h)
{
    ssd_enabled = enabled;
    ssd_sda_pin = sda_pin;
    ssd_scl_pin = scl_pin;
    ssd_addr = addr & 0x7Fu;
    if (w > 0 && w <= SSD1306_MAX_W) ssd_w = w;
    if (h > 0 && h <= SSD1306_MAX_H) ssd_h = h;
    ssd_col_end = (uint8_t)(ssd_w - 1);
    ssd_page_end = (uint8_t)((ssd_h / 8) - 1);
    memset(ssd_hist, 0, sizeof(ssd_hist));
    ssd_hist_head = 0;
    ssd_dirty_since_cap = false;
}

void soc_ssd1306_stats(uint64_t *i2c_bytes, uint64_t *data_bytes)
{
    if (i2c_bytes) *i2c_bytes = ssd_i2c_bytes;
    if (data_bytes) *data_bytes = ssd_data_bytes;
}

// SSD1306 Rev 1.5 Table 10-1 (C0h) & Table 10-2 (C8h) COM/Offset/StartLine/Mux mapping.
// On a standard rotated-180 128x64 OLED module (matching LovyanGFX setRotation(2)),
// COM63 is at top (y=0), COM0 is at bottom (y=63), SEG127 is at left (x=0), SEG0 at right (x=127).
static inline bool ssd1306_eval_pixel(int x, int y)
{
    if (!ssd_display_on) return false;
    int c = (ssd_h - 1) - y;
    int j = ssd_com_flip ? ((c - (int)ssd_disp_offset) & 63)
                         : ((c + (int)ssd_disp_offset) & 63);
    if (j >= (int)ssd_mux_ratio) return false;
    int row = ssd_com_flip ? (((int)ssd_mux_ratio - 1) - j) : j;
    if (ssd_zoom) row >>= 1;
    int gy = (row + (int)ssd_start_line) & 63;
    int col_off = (ssd_w == 64 && ssd_col_start >= 32) ? 32 : 0;
    int gx = col_off + (ssd_seg_remap ? x : (ssd_w - 1 - x));
    bool on = ssd_entire_on ? true
                            : (((ssd_gddram[(gy >> 3) * SSD1306_MAX_W + gx] >> (gy & 7)) & 1u) != 0);
    if (ssd_invert) on = !on;
    return on;
}

static void ssd1306_capture_plane(void)
{
    if (!ssd_display_on || ssd_mux_ratio < 32) return;
    SsdPlaneSnap *sp = &ssd_hist[ssd_hist_head];
    sp->ts_us = now_us();
    sp->contrast = ssd_contrast;
    sp->valid = true;
    for (int y = 0; y < ssd_h; y++) {
        uint8_t *dst = &sp->bits[y * SSD1306_MAX_W];
        for (int x = 0; x < ssd_w; x++) {
            dst[x] = ssd1306_eval_pixel(x, y) ? 1u : 0u;
        }
    }
    ssd_hist_head = (ssd_hist_head + 1) % SSD1306_PLANE_HIST;
    ssd_dirty_since_cap = false;
}

static void ssd1306_exec_cmd(uint8_t b)
{
    if (ssd_cmd_args_left > 0) {
        if (ssd_cmd_arg_idx < sizeof(ssd_cmd_args)) ssd_cmd_args[ssd_cmd_arg_idx++] = b;
        ssd_cmd_args_left--;
        if (ssd_cmd_args_left == 0) {
            if (ssd_cmd_pending == 0x20) {
                ssd_mem_mode = ssd_cmd_args[0] & 3u;
            } else if (ssd_cmd_pending == 0x21) {
                ssd_col_start = ssd_cmd_args[0] & 0x7Fu;
                ssd_col_end = ssd_cmd_args[1] & 0x7Fu;
                ssd_col = ssd_col_start;
            } else if (ssd_cmd_pending == 0x22) {
                ssd_page_start = ssd_cmd_args[0] & 7u;
                ssd_page_end = ssd_cmd_args[1] & 7u;
                ssd_page = ssd_page_start;
            } else if (ssd_cmd_pending == 0x81) {
                uint8_t nc = ssd_cmd_args[0];
                if (nc != ssd_contrast && ssd_mux_ratio >= 32 && ssd_dirty_since_cap) {
                    ssd1306_capture_plane();
                }
                ssd_contrast = nc;
            } else if (ssd_cmd_pending == 0xA8) {
                uint8_t nm = (uint8_t)((ssd_cmd_args[0] & 0x3Fu) + 1u);
                if (ssd_mux_ratio >= 32 && nm < 32 && ssd_dirty_since_cap) {
                    ssd1306_capture_plane();
                }
                ssd_mux_ratio = nm;
            } else if (ssd_cmd_pending == 0xD3) {
                ssd_disp_offset = ssd_cmd_args[0] & 0x3Fu;
            } else if (ssd_cmd_pending == 0xD6) {
                ssd_zoom = (ssd_cmd_args[0] & 1u) != 0;
            }
        }
        return;
    }
    if (b <= 0x0Fu) {
        ssd_col = (uint8_t)((ssd_col & 0xF0u) | (b & 0x0Fu));
    } else if (b >= 0x10u && b <= 0x1Fu) {
        ssd_col = (uint8_t)((ssd_col & 0x0Fu) | ((b & 0x0Fu) << 4));
    } else if (b >= 0x40u && b <= 0x7Fu) {
        ssd_start_line = b & 0x3Fu;
    } else if (b >= 0xB0u && b <= 0xB7u) {
        ssd_page = b & 7u;
    } else if (b == 0xA0u || b == 0xA1u) {
        ssd_seg_remap = (b == 0xA1u);
    } else if (b == 0xC0u || b == 0xC8u) {
        ssd_com_flip = (b == 0xC8u);
    } else if (b == 0xA4u || b == 0xA5u) {
        ssd_entire_on = (b == 0xA5u);
    } else if (b == 0xA6u || b == 0xA7u) {
        ssd_invert = (b == 0xA7u);
    } else if (b == 0xAEu || b == 0xAFu) {
        ssd_display_on = (b == 0xAFu);
    } else if (b == 0x20u || b == 0x23u || b == 0x81u || b == 0x8Du || b == 0xA8u ||
               b == 0xD3u || b == 0xD5u || b == 0xD6u || b == 0xD9u || b == 0xDAu || b == 0xDBu) {
        ssd_cmd_pending = b;
        ssd_cmd_args_left = 1;
        ssd_cmd_arg_idx = 0;
    } else if (b == 0x21u || b == 0x22u || b == 0xA3u) {
        ssd_cmd_pending = b;
        ssd_cmd_args_left = 2;
        ssd_cmd_arg_idx = 0;
    } else if (b == 0x29u || b == 0x2Au) {
        ssd_cmd_pending = b;
        ssd_cmd_args_left = 5;
        ssd_cmd_arg_idx = 0;
    } else if (b == 0x26u || b == 0x27u) {
        ssd_cmd_pending = b;
        ssd_cmd_args_left = 6;
        ssd_cmd_arg_idx = 0;
    }
}

static void ssd1306_write_data(uint8_t b)
{
    if (ssd_page < SSD1306_PAGES && ssd_col < SSD1306_MAX_W) {
        ssd_gddram[ssd_page * SSD1306_MAX_W + ssd_col] = b;
        ssd_dirty_since_cap = true;
    }
    ssd_data_bytes++;
    if (ssd_mem_mode == 0) { // Horizontal
        if (ssd_col >= ssd_col_end) {
            ssd_col = ssd_col_start;
            ssd_page = (ssd_page >= ssd_page_end) ? ssd_page_start : (uint8_t)(ssd_page + 1);
        } else {
            ssd_col++;
        }
    } else if (ssd_mem_mode == 1) { // Vertical
        if (ssd_page >= ssd_page_end) {
            ssd_page = ssd_page_start;
            ssd_col = (ssd_col >= ssd_col_end) ? ssd_col_start : (uint8_t)(ssd_col + 1);
        } else {
            ssd_page++;
        }
    } else { // Page addressing
        ssd_col = (uint8_t)((ssd_col + 1) & 0x7Fu);
    }
}

static void ssd1306_i2c_byte(uint8_t b)
{
    if (ssd_ctrl_next) {
        ssd_co = (b & 0x80u) != 0;
        ssd_dc = (b & 0x40u) != 0;
        ssd_ctrl_next = false;
        return;
    }
    if (ssd_dc) ssd1306_write_data(b);
    else ssd1306_exec_cmd(b);
    if (ssd_co) ssd_ctrl_next = true;
}

static int i2c_master_level(int pin)
{
    if (pin < 0 || pin > 15) return 1;
    if (pin_func(pin) == gpio_func_of(pin) && ((gpio_en >> pin) & 1u)) {
        if (!((gpio_out >> pin) & 1u)) return 0;
    }
    return 1;
}

static void ssd_set_ack(int low)
{
    if (ssd_sda_pin < 0 || ssd_sda_pin > 15) return;
    ext_level[ssd_sda_pin] = low ? 0 : -1;
    if (low) level_now &= ~(1u << ssd_sda_pin);
    else if (pin_level(ssd_sda_pin)) level_now |= (1u << ssd_sda_pin);
    else level_now &= ~(1u << ssd_sda_pin);
}

static void ssd1306_spi_byte(uint8_t b, int dc)
{
    ssd_i2c_bytes++;
    if (dc) ssd1306_write_data(b);
    else ssd1306_exec_cmd(b);
}

static void soc_bitbang_spi_step(void)
{
    tft_spi_bitbang_step(pin_level, &hspi_tx_bytes);
    if (ssd_enabled && ssd_bus_mode == SSD_BUS_BITBANG_SPI && ssd_mosi_pin >= 0 && ssd_sck_pin >= 0) {
        bool cs_active = (ssd_cs_pin < 0) || (pin_level(ssd_cs_pin) == 0);
        int sck = pin_level(ssd_sck_pin);
        if (!cs_active) {
            ssd_bb_bits = 0;
            ssd_bb_shift = 0;
        } else if (ssd_bb_prev_sck == 0 && sck == 1) {
            ssd_bb_shift = (uint8_t)((ssd_bb_shift << 1) | (uint8_t)(pin_level(ssd_mosi_pin) & 1));
            ssd_bb_bits++;
            if (ssd_bb_bits == 8) {
                int dc = (ssd_dc_pin >= 0) ? (pin_level(ssd_dc_pin) & 1) : 1;
                ssd1306_spi_byte(ssd_bb_shift, dc);
                ssd_bb_bits = 0;
                ssd_bb_shift = 0;
            }
        }
        ssd_bb_prev_sck = sck;
    }
}

static void soc_i2c_feed(int sda, int scl)
{
    if (!ssd_enabled || ssd_bus_mode != SSD_BUS_I2C) return;
    if (sda == i2c_prev_sda && scl == i2c_prev_scl) return;

    if (scl == 1 && i2c_prev_scl == 1 && i2c_prev_sda == 1 && sda == 0) {
        // START / Repeated START
        i2c_state = I2C_ADDR;
        i2c_bits = 0;
        i2c_shift = 0;
        ssd_ctrl_next = true;
        ssd_co = false;
        ssd_dc = false;
        ssd_set_ack(0);
    } else if (scl == 1 && i2c_prev_scl == 1 && i2c_prev_sda == 0 && sda == 1) {
        // STOP
        i2c_state = I2C_IDLE;
        i2c_bits = 0;
        ssd_set_ack(0);
    } else if (i2c_prev_scl == 0 && scl == 1) {
        // SCL rising: sample bit
        if (i2c_state == I2C_ADDR || i2c_state == I2C_DATA) {
            i2c_shift = (uint8_t)((i2c_shift << 1) | (uint8_t)sda);
            i2c_bits++;
        }
    } else if (i2c_prev_scl == 1 && scl == 0) {
        // SCL falling: drive or release ACK
        if ((i2c_state == I2C_ADDR || i2c_state == I2C_DATA) && i2c_bits == 8) {
            if (i2c_state == I2C_ADDR) {
                if (((i2c_shift >> 1) == ssd_addr) && ((i2c_shift & 1u) == 0)) {
                    ssd_set_ack(1);
                    i2c_state = I2C_ACK_ADDR;
                } else {
                    ssd_set_ack(0);
                    i2c_state = I2C_IGNORE;
                }
            } else {
                ssd_i2c_bytes++;
                ssd1306_i2c_byte(i2c_shift);
                ssd_set_ack(1);
                i2c_state = I2C_ACK_DATA;
            }
            i2c_bits = 0;
            i2c_shift = 0;
        } else if (i2c_state == I2C_ACK_ADDR || i2c_state == I2C_ACK_DATA) {
            ssd_set_ack(0);
            i2c_state = I2C_DATA;
        }
    }
    i2c_prev_sda = sda;
    i2c_prev_scl = scl;
}

static void soc_i2c_step(void)
{
    if (!ssd_enabled || ssd_bus_mode != SSD_BUS_I2C || ssd_sda_pin < 0 || ssd_scl_pin < 0) return;
    soc_i2c_feed(i2c_master_level(ssd_sda_pin), i2c_master_level(ssd_scl_pin));
}

static inline float ssd_srgb_to_linear(float c)
{
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

static inline float ssd_linear_to_srgb(float l)
{
    if (l <= 0.0f) return 0.0f;
    if (l >= 1.0f) return 1.0f;
    return l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
}

static inline void ssd_lit_rgb(uint32_t base_rgb, float level, uint8_t out[3])
{
    if (level <= 0.0f) {
        out[0] = 0; out[1] = 0; out[2] = 0;
        return;
    }
    if (level >= 1.0f) {
        out[0] = (uint8_t)((base_rgb >> 16) & 0xFFu);
        out[1] = (uint8_t)((base_rgb >> 8) & 0xFFu);
        out[2] = (uint8_t)(base_rgb & 0xFFu);
        return;
    }
    for (int ch = 0; ch < 3; ch++) {
        int sh = 16 - 8 * ch;
        float lin = ssd_srgb_to_linear((float)((base_rgb >> sh) & 0xFFu) / 255.0f) * level;
        float srgb = ssd_linear_to_srgb(lin);
        int v = (int)(srgb * 255.0f + 0.5f);
        out[ch] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
}

bool soc_ssd1306_is_enabled(void)
{
    return ssd_enabled;
}

void soc_ssd1306_render_argb(uint32_t *dst, int *out_w, int *out_h)
{
    int ow = (ssd_rot & 1) ? ssd_h : ssd_w;
    int oh = (ssd_rot & 1) ? ssd_w : ssd_h;
    if (out_w) *out_w = ow;
    if (out_h) *out_h = oh;
    if (!dst) return;
    if (ssd_display_on && ssd_mux_ratio >= 32 && ssd_dirty_since_cap) {
        ssd1306_capture_plane();
    }
    // Collect most recent snapshot per distinct contrast within the recent window (matches desktop/device_host.h)
    uint64_t tnow = now_us();
    const SsdPlaneSnap *planes[4];
    int n_planes = 0;
    for (int step = 0; step < SSD1306_PLANE_HIST && n_planes < 4; step++) {
        int idx = (ssd_hist_head - 1 - step + SSD1306_PLANE_HIST) % SSD1306_PLANE_HIST;
        const SsdPlaneSnap *sp = &ssd_hist[idx];
        if (!sp->valid) continue;
        if (tnow >= sp->ts_us && (tnow - sp->ts_us) > SSD1306_GREY_WINDOW_US) continue;
        bool dup = false;
        for (int k = 0; k < n_planes; k++) {
            if (planes[k]->contrast == sp->contrast) { dup = true; break; }
        }
        if (!dup) planes[n_planes++] = sp;
    }
    for (int y = 0; y < ssd_h; y++) {
        uint32_t base_rgb = 0x5AC8FFu;
        if (ssd_color_mode == SSD_COLOR_YELLOW_BLUE) base_rgb = (y < 16) ? 0xFFD23Cu : 0x5AC8FFu;
        else if (ssd_color_mode == SSD_COLOR_WHITE)  base_rgb = 0xF2F6FFu;
        else if (ssd_color_mode == SSD_COLOR_BLUE)   base_rgb = 0x4CC3FFu;
        else                                         base_rgb = 0xFFD23Cu;
        for (int x = 0; x < ssd_w; x++) {
            float level = 0.0f;
            if (n_planes >= 2) {
                float sum = 0.0f;
                for (int k = 0; k < n_planes; k++) {
                    if (planes[k]->bits[y * SSD1306_MAX_W + x]) {
                        sum += (float)planes[k]->contrast / 255.0f;
                    }
                }
                level = sum / (float)n_planes;
            } else {
                level = ssd1306_eval_pixel(x, y) ? ((float)ssd_contrast / 255.0f) : 0.0f;
            }
            uint8_t rgb[3];
            ssd_lit_rgb(base_rgb, level, rgb);
            int dx = x, dy = y;
            if (ssd_rot == 1)      { dx = ssd_h - 1 - y; dy = x; }
            else if (ssd_rot == 2) { dx = ssd_w - 1 - x; dy = ssd_h - 1 - y; }
            else if (ssd_rot == 3) { dx = y;             dy = ssd_w - 1 - x; }
            dst[dy * ow + dx] = 0xFF000000u | ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | (uint32_t)rgb[2];
        }
    }
}


// ---- Zero-dependency RGB24 PNG writer (uncompressed zlib stored DEFLATE blocks) ----
static uint32_t png_crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    return crc;
}

static void png_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v);
}

static void png_write_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len)
{
    uint8_t hdr[8];
    png_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    fwrite(hdr, 1, 8, f);
    if (len > 0) fwrite(data, 1, len, f);
    uint32_t crc = 0xFFFFFFFFu;
    crc = png_crc32_update(crc, (const uint8_t *)type, 4);
    if (len > 0) crc = png_crc32_update(crc, data, len);
    uint8_t cbuf[4];
    png_be32(cbuf, crc ^ 0xFFFFFFFFu);
    fwrite(cbuf, 1, 4, f);
}

bool soc_save_argb_as_png(const char *path, const uint32_t *argb, int w, int h)
{
    if (!path || !*path || !argb || w <= 0 || h <= 0) return false;
    size_t row_bytes = 1u + (size_t)w * 3u;
    size_t raw_len = row_bytes * (size_t)h;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) return false;

    uint32_t a = 1u, b = 0u;
    for (int y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * row_bytes;
        row[0] = 0; // PNG filter type 0 (None)
        for (int x = 0; x < w; x++) {
            uint32_t px = argb[y * w + x];
            row[1 + x * 3 + 0] = (uint8_t)((px >> 16) & 0xFFu);
            row[1 + x * 3 + 1] = (uint8_t)((px >> 8)  & 0xFFu);
            row[1 + x * 3 + 2] = (uint8_t)(px & 0xFFu);
        }
        for (size_t i = 0; i < row_bytes; i++) {
            a = (a + row[i]) % 65521u;
            b = (b + a) % 65521u;
        }
    }

    size_t max_blk = 65535u;
    size_t nblks = (raw_len + max_blk - 1u) / max_blk;
    size_t zlen = 2u + raw_len + nblks * 5u + 4u;
    uint8_t *zbuf = (uint8_t *)malloc(zlen);
    if (!zbuf) { free(raw); return false; }

    size_t zpos = 0;
    zbuf[zpos++] = 0x78u; // CMF: deflate, 32K window
    zbuf[zpos++] = 0x01u; // FLG: no dict, check bits valid (0x7801 % 31 == 0)
    size_t rem = raw_len, off = 0;
    while (rem > 0) {
        size_t chunk = (rem > max_blk) ? max_blk : rem;
        uint8_t bfinal = (rem <= max_blk) ? 1u : 0u;
        zbuf[zpos++] = bfinal; // BTYPE = 00 (stored)
        zbuf[zpos++] = (uint8_t)(chunk & 0xFFu);
        zbuf[zpos++] = (uint8_t)((chunk >> 8) & 0xFFu);
        uint16_t nlen = (uint16_t)(~chunk);
        zbuf[zpos++] = (uint8_t)(nlen & 0xFFu);
        zbuf[zpos++] = (uint8_t)((nlen >> 8) & 0xFFu);
        memcpy(zbuf + zpos, raw + off, chunk);
        zpos += chunk;
        off += chunk;
        rem -= chunk;
    }
    png_be32(zbuf + zpos, (b << 16) | a);
    zpos += 4;
    free(raw);

    FILE *f = fopen(path, "wb");
    if (!f) { free(zbuf); return false; }
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13];
    png_be32(ihdr + 0, (uint32_t)w);
    png_be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;  // 8-bit
    ihdr[9] = 2;  // Truecolor RGB
    ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    png_write_chunk(f, "IHDR", ihdr, 13);
    png_write_chunk(f, "IDAT", zbuf, (uint32_t)zpos);
    png_write_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(zbuf);
    return true;
}

bool soc_ssd1306_save_png(const char *path)
{
    static uint32_t argb[SSD1306_MAX_W * SSD1306_MAX_H];
    int w = 0, h = 0;
    soc_ssd1306_render_argb(argb, &w, &h);
    return soc_save_argb_as_png(path, argb, w, h);
}

bool soc_ssd1306_save_ppm(const char *path)
{
    if (!path || !*path) return false;
    static uint32_t argb[SSD1306_MAX_W * SSD1306_MAX_H];
    int w = 0, h = 0;
    soc_ssd1306_render_argb(argb, &w, &h);
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint32_t p = argb[i];
        uint8_t rgb[3] = { (uint8_t)((p >> 16) & 0xFFu), (uint8_t)((p >> 8) & 0xFFu), (uint8_t)(p & 0xFFu) };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    return true;
}

// ---------------------------------------------------------------- DPORT / eFuse / WDEV
static uint32_t efuse[4];
// SDK 2.2.2-dev wDev_EnableTransmit writes these eight queue-control registers.
// Bits 31:30 hand a descriptor to the MAC; bits 26:24 select its ACK policy.
// This focused model completes only no-ACK frames (beacons/broadcast), with
// idealized 300 us airtime. It does not implement reception or acknowledged TX.
#define MAC_INT_ENA  0x20c18u
#define MAC_INT_ST   0x20c20u
#define MAC_INT_CLR  0x20c24u
#define MAC_TX_RESULT 0x20c84u
#define MAC_TX_CTL0  0x20dc4u
#define MAC_TX_STRIDE 24u
#define MAC_TX_QUEUES 8u
#define MAC_TX_ENABLE 0xc0000000u
#define MAC_TX_ACK_POLICY 0x07000000u
#define MAC_TX_START_DONE 0x000c0000u
static uint64_t mac_tx_due[MAC_TX_QUEUES];
static uint64_t mac_timer1_due = UINT64_MAX;

static void mac_timer1_schedule(void)
{
    if (!(dport[0x210c8 / 4] & 0x80000000u)) {
        mac_timer1_due = UINT64_MAX;
        return;
    }
    uint64_t target = ((uint64_t)dport[0x210d0 / 4] << 32) | dport[0x210cc / 4];
    uint64_t current = now_us();
    mac_timer1_due = target <= current ? E.tick : E.tick - (E.tick - E.tick_epoch) % 160 + (target - current) * 160;
}


static void mac_irq(void)
{
    // Despite its name, wDev_ProcessFiq is attached by this SDK to interrupt 0.
    // Its NMI vector services timer1; routing MAC status to NMI loses completion.
    if (dport[MAC_INT_ST / 4] & dport[MAC_INT_ENA / 4]) E.irq_lines |= 1u << INUM_WDEV;
    else E.irq_lines &= ~(1u << INUM_WDEV);
    irq_update();
}

static uint32_t dport_read(uint32_t off)
{
    switch (off) {
    case 0x50: case 0x54: case 0x58: case 0x5C: return efuse[(off - 0x50) / 4];
    case 0x20C00: return (uint32_t)now_us();                 // WDEV free-running microsecond counter
    // SDK beacon scheduling reads this 64-bit TSF counter. A static zero makes
    // wDev_Get_Next_TBTT loop through a 32-bit beacon-interval wrap each call.
    case 0x21048: return (uint32_t)now_us();
    case 0x2104c: return (uint32_t)(now_us() >> 32);
    case 0x20E44:                                            // WDEV random number register
        rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5;
        return rng_state;
    default: return dport[off / 4];
    }
}

static void dport_write(uint32_t off, uint32_t v)
{
    uint32_t old = dport[off / 4];
    if (off == MAC_INT_CLR) {
        dport[MAC_INT_ST / 4] &= ~v;       // write-one-to-clear, before SDK dispatch
        mac_irq();
        soc_schedule();
        return;
    }
    dport[off / 4] = v;
    if (off == MAC_INT_ENA) mac_irq();
    if (off == 0x0C || off == 0x24) {               // flash cache control / IRAM blocks handed to the cache
        if (off == 0x0C && (v & 1)) icache_flush();
        icache_sync();
    }
    if (off == 0x210c8 || off == 0x210cc || off == 0x210d0) {
        mac_timer1_schedule();
        soc_schedule();
    }
    if (off == 0x18 && ((old ^ v) & 8)) {
        if (v & 8) { wdt.count = wdt_count(); wdt.due = UINT64_MAX; }
        else if (wdt.ctrl & 1) wdt.due = E.tick + 2ull * wdt.count;
        soc_schedule();
    }
    if (off <= MAC_TX_CTL0 && off >= MAC_TX_CTL0 - (MAC_TX_QUEUES - 1) * MAC_TX_STRIDE &&
        (MAC_TX_CTL0 - off) % MAC_TX_STRIDE == 0) {
        unsigned q = (MAC_TX_CTL0 - off) / MAC_TX_STRIDE;
        if ((v & MAC_TX_ENABLE) != MAC_TX_ENABLE || (v & MAC_TX_ACK_POLICY))
            mac_tx_due[q] = UINT64_MAX;
        else if ((old & MAC_TX_ENABLE) != MAC_TX_ENABLE)
            mac_tx_due[q] = E.tick + 300u * 160u;
        soc_schedule();
    }
    if (off == 0x14 && ((v & 1) ? 160u : 80u) != E.cpu_mhz) cpu_set_freq((v & 1) ? 160 : 80);
}

// ---------------------------------------------------------------- peripheral dispatch
static uint32_t peri_read(uint32_t off)
{
    uint32_t io;
    if (i2s_slc_read(off, &io)) return io;
    if (off >= 0x900 && off <= 0x918) return wdt_read(off - 0x900);
    if (off < 0x100) return uart_read(0, off);
    if (off >= 0xF00 && off < 0x1000) return uart_read(1, off - 0xF00);
    if (off >= 0x300 && off < 0x400) return gpio_read(off - 0x300);
    if (off >= 0x600 && off < 0x700) return timer_read(off - 0x600);
    switch (off) {
    case 0x100: return (peri[off / 4] & ~(1u << 18)) | ((hspi_busy_until && E.tick < hspi_busy_until) ? (1u << 18) : 0);   // SPI1 CMD: SPI_USR while clocking
    case 0x768: return gp16_out;
    case 0x774: return gp16_en;
    case 0x78C: return (level_now >> 16) & 1;
    case 0x790: return gp16_conf;
    case 0x7A0: return gp16_func;
    case 0x71C: return soc_rtc_count();                       // RTC_COUNTER
    case 0x728: return rtc_st | 1;                            // RTC_INT_ST (bit 0 reads set for pm_wait4wakeup(), which polls bits 1:0)
    }
    return peri[off / 4];
}

static void peri_write(uint32_t off, uint32_t v)
{
    if (i2s_slc_write(off, v)) { soc_schedule(); return; }
    if (off >= 0x900 && off <= 0x918) { wdt_write(off - 0x900, v); return; }
    if (off < 0x100) { uart_write(0, off, v); return; }
    if (off >= 0xF00 && off < 0x1000) { uart_write(1, off - 0xF00, v); return; }
    if (off >= 0x300 && off < 0x400) { gpio_write(off - 0x300, v); return; }
    if (off >= 0x600 && off < 0x700) { timer_write(off - 0x600, v); return; }
    peri[off / 4] = v;
    switch (off) {
    case 0x100: soc_hspi_command(v); break;                   // SPI1 (HSPI) CMD
    case 0x200: soc_flash_command(v); break;                  // SPI0 CMD
    case 0x768: gp16_out = v; gpio_eval(); break;
    case 0x774: gp16_en = v; pins_dirty = 1; gpio_eval(); break;
    case 0x704: rtc_arm(); break;                              // RTC_SLP_VAL
    case 0x708:                                                // RTC_CNTL: bit 20 = sleep now
        if (v & (1u << 20)) {
            peri[0x708 / 4] = v & ~(1u << 20);
            // system_deep_sleep_instant() sets 0x744 = 0x20 first; the SDK's modem/light sleep leaves it 0. Light sleep
            // keeps CPU and RAM and only gates the radio, so without a radio it is a no-op here.
            if (peri[0x744 / 4] & 0x20) rtc_enter_sleep();
        }
        break;
    case 0x720: rtc_irq(); break;                              // RTC_INT_ENA
    case 0x724: rtc_st &= ~v; peri[0x724 / 4] = 0; rtc_irq(); break;   // RTC_INT_CLR
    case 0x790: gp16_conf = v; break;
    case 0x7A0: gp16_func = v; gpio_eval(); break;
    default:
        if (off >= 0x800 && off < 0x844) { pins_dirty = 1; gpio_eval(); }   // IO_MUX: function/pull-up change
        break;
    }
}

// ---------------------------------------------------------------- flash instruction cache
icache_t IC = { .model = 1, .ways = 1, .last_line = ~0u };

static uint8_t *icache_way(unsigned w) { return mem_iram + (w ? ICACHE_WAY1_OFF : ICACHE_WAY0_OFF); }

void icache_flush(void)
{
    memset(IC.tag, 0, sizeof IC.tag);
    memset(IC.victim, 0, sizeof IC.victim);
    IC.last_line = ~0u;
}

// One 32-byte line read over SPI: command, address (+ mode/dummy) and 256 data bits, by the image header's flash mode
// (byte 2: QIO 0xEB, QOUT 0x6B, DIO 0xBB, DOUT 0x3B) and SPI clock (byte 3 low nibble: 40, 26.7, 20, 80 MHz).
static uint32_t icache_miss_ticks(void)
{
    static const uint32_t clocks[4] = { 8 + 6 + 2 + 4 + 64, 8 + 24 + 8 + 64, 8 + 12 + 4 + 128, 8 + 24 + 8 + 128 };
    // Mode and clock come from SPI0_CTRL, which the boot ROM set from the header and the guest may have changed.
    uint32_t ctrl = peri[SPI0_CTRL_REG];
    uint32_t mode = (ctrl & (1u << 24)) ? 0 : (ctrl & (1u << 20)) ? 1 : (ctrl & (1u << 23)) ? 2 : 3;
    if (!(ctrl & ((1u << 24) | (1u << 20) | (1u << 23) | (1u << 14)))) return ((ctrl & (1u << 13)) ? 8 + 24 + 8 + 256 : 8 + 24 + 256) * (((ctrl & 0x1000) ? 1u : (((ctrl >> 8) & 0xF) + 1)) * 2);
    uint32_t ticks_per_clk = ((ctrl & 0x1000) ? 1u : (((ctrl >> 8) & 0xF) + 1)) * 2;   // 160 MHz ticks per SPI clock
    return clocks[mode] * ticks_per_clk;
}

void icache_sync(void)
{
    uint8_t ways = (dport[0x24 / 4] & 0x10) ? 2 : 1;
    if (ways != IC.ways) icache_flush();
    IC.ways = ways;
    IC.enabled = (dport[0x0C / 4] >> 8) & 1;
    IC.last_line = ~0u;
    IC.miss_ticks = icache_miss_ticks();
}

static void icache_refused(uint32_t a)
{
    IC.fault = 1;
    if (IC.refused++ < 16)
        ev_log("flash read at %08x (pc %08x) while the flash cache is disabled: on hardware this crashes; "
               "code and data used around Cache_Read_Disable (flash writes, ISRs) must be in IRAM/DRAM", a, C.pc);
}

// The cached copy of the line holding flash address a (refilled on a miss, which stalls the CPU).
// NULL when the cache is off (IC.fault set) or the line lies past the end of flash.
static const uint8_t *icache_line(uint32_t a, int data)
{
    if (!IC.enabled) { icache_refused(a); return NULL; }
    uint32_t off = a - FLASHMAP_BASE, line = off >> 5, set = line & (ICACHE_SETS - 1), tag = line | 0x80000000u;
    for (unsigned w = 0; w < IC.ways; w++)
        if (IC.tag[w][set] == tag) { IC.victim[set] = (uint8_t)(w ^ 1); return icache_way(w) + set * ICACHE_LINE; }
    uint32_t fo = E.flash_map_off + (off & ~(ICACHE_LINE - 1));
    if (!E.flash || fo >= E.flash_size) return NULL;
    unsigned w = IC.ways > 1 ? IC.victim[set] : 0;
    uint8_t *dst = icache_way(w) + set * ICACHE_LINE;
    uint32_t n = E.flash_size - fo < ICACHE_LINE ? E.flash_size - fo : ICACHE_LINE;
    memcpy(dst, E.flash + fo, n);
    memset(dst + n, 0xFF, ICACHE_LINE - n);
    IC.tag[w][set] = tag;
    IC.victim[set] = (uint8_t)(w ^ 1);
    IC.last_line = ~0u;                 // the refill may have evicted the CPU's fast-path line
    IC.misses++;
    if (data) IC.data_misses++;
    IC.stall_ticks += IC.miss_ticks;
    E.tick += IC.miss_ticks;
    E.cycles += IC.miss_ticks / E.tpc;  // CCOUNT keeps counting while the core waits
    return dst;
}

const uint8_t *icache_fetch(uint32_t pc)
{
    static uint8_t span[4];
    IC.fault = 0;
    const uint8_t *p = icache_line(pc, 0);
    if (!p) return NULL;
    uint32_t o = pc & (ICACHE_LINE - 1);
    // Instructions are 2 or 3 bytes (narrow when op0 has bit 3 set); only one that spills over needs the next line.
    if (o <= ICACHE_LINE - 3 || (o == ICACHE_LINE - 2 && (p[o] & 8))) {
        IC.last_line = (pc - FLASHMAP_BASE) >> 5;
        IC.last_ptr = p;
        return p + o;
    }
    memcpy(span, p + o, ICACHE_LINE - o);
    const uint8_t *q = icache_line(pc + ICACHE_LINE - o, 0);
    if (!q) return NULL;
    memcpy(span + ICACHE_LINE - o, q, 4 - (ICACHE_LINE - o));
    return span;
}

static uint32_t icache_ld32(uint32_t a, int *ok)
{
    IC.fault = 0;
    const uint8_t *p = icache_line(a, 1);
    if (!p) { if (IC.fault) *ok = 0; return 0xFFFFFFFFu; }
    uint32_t o = a & (ICACHE_LINE - 1);
    if (o <= ICACHE_LINE - 4) return rd32le(p + o);
    // Unaligned word across lines (byte/halfword loads go through here too): the tail comes from the next line if it
    // is cached, without refilling it for bytes the caller will drop.
    uint8_t b[4];
    memcpy(b, p + o, ICACHE_LINE - o);
    uint32_t next = ((a - FLASHMAP_BASE) >> 5) + 1, set = next & (ICACHE_SETS - 1);
    const uint8_t *q = NULL;
    for (unsigned w = 0; w < IC.ways; w++) if (IC.tag[w][set] == (next | 0x80000000u)) q = icache_way(w) + set * ICACHE_LINE;
    if (q) memcpy(b + ICACHE_LINE - o, q, o - (ICACHE_LINE - 4));
    else memset(b + ICACHE_LINE - o, 0xFF, o - (ICACHE_LINE - 4));
    return rd32le(b);
}

static uint32_t load_fault_cause(uint32_t a)
{
    return IC.model && IC.fault && a - FLASHMAP_BASE < FLASHMAP_SIZE ? EXC_LOADSTORE_ERR : EXC_LOAD_PROHIB;
}

// ---------------------------------------------------------------- memory map
const uint8_t *fetch_ptr(uint32_t pc)
{
    if (pc - IRAM_BASE < IRAM_SIZE) return mem_iram + (pc - IRAM_BASE);
    if (pc - FLASHMAP_BASE < FLASHMAP_SIZE) {
        uint32_t fo = E.flash_map_off + (pc - FLASHMAP_BASE);
        if (fo + 4 <= E.flash_size) return E.flash + fo;
    }
    return NULL;
}

static uint32_t mmio_ld32(uint32_t a, int *ok)
{
    *ok = 1;
    if (a - DRAM_BASE < DRAM_SIZE) return rd32le(mem_dram + (a - DRAM_BASE));
    if (a - IRAM_BASE < IRAM_SIZE) return rd32le(mem_iram + (a - IRAM_BASE));
    if (a - FLASHMAP_BASE < FLASHMAP_SIZE) {
        if (IC.model) return icache_ld32(a, ok);
        uint32_t fo = E.flash_map_off + (a - FLASHMAP_BASE);
        return fo + 4 <= E.flash_size ? rd32le(E.flash + fo) : 0xFFFFFFFFu;
    }
    if (a - ROM_BASE < ROM_SIZE) return rd32le(mem_rom + (a - ROM_BASE));
    if (a - RTCMEM_BASE < RTCMEM_SIZE) return rd32le(mem_rtc + (a - RTCMEM_BASE));
    if (a - PERI_BASE < PERI_SIZE) return peri_read((a - PERI_BASE) & ~3u);
    if (a - DPORT_BASE < DPORT_SIZE) return dport_read((a - DPORT_BASE) & ~3u);
    *ok = 0;
    return 0;
}

static int mmio_st32(uint32_t a, uint32_t v)
{
    if (a - DRAM_BASE < DRAM_SIZE) { memcpy(mem_dram + (a - DRAM_BASE), &v, 4); return 1; }
    if (a - IRAM_BASE < IRAM_SIZE) { memcpy(mem_iram + (a - IRAM_BASE), &v, 4); return 1; }
    if (a - RTCMEM_BASE < RTCMEM_SIZE) { memcpy(mem_rtc + (a - RTCMEM_BASE), &v, 4); return 1; }
    if (a - PERI_BASE < PERI_SIZE) { peri_write((a - PERI_BASE) & ~3u, v); return 1; }
    if (a - DPORT_BASE < DPORT_SIZE) { dport_write((a - DPORT_BASE) & ~3u, v); return 1; }
    return 0;
}

static int is_mmio(uint32_t a) { return a - PERI_BASE < PERI_SIZE || a - DPORT_BASE < DPORT_SIZE; }

uint32_t mem_ld32(uint32_t a)
{
    int ok; uint32_t v = mmio_ld32(a, &ok);
    if (E.mtrace_hi && a >= E.mtrace_lo && a <= E.mtrace_hi) mtrace_log(0, a, v);
    if (!ok) fault(load_fault_cause(a), a);
    return v;
}

uint32_t mem_ld16(uint32_t a)
{
    int ok; uint32_t v;
    if (is_mmio(a)) { v = mmio_ld32(a & ~3u, &ok); v >>= (a & 2) * 8; }
    else { uint8_t lo = (uint8_t)mmio_ld32(a, &ok); if (!ok) fault(load_fault_cause(a), a); uint8_t hi = (uint8_t)mmio_ld32(a + 1, &ok); v = lo | (hi << 8); }
    if (!ok) fault(load_fault_cause(a), a);
    return v & 0xFFFF;
}

uint32_t mem_ld8(uint32_t a)
{
    int ok; uint32_t v;
    if (is_mmio(a)) { v = mmio_ld32(a & ~3u, &ok) >> ((a & 3) * 8); }
    else v = mmio_ld32(a, &ok);
    if (!ok) fault(load_fault_cause(a), a);
    return v & 0xFF;
}

void mem_st32(uint32_t a, uint32_t v)
{
    if (E.mtrace_hi && a >= E.mtrace_lo && a <= E.mtrace_hi) mtrace_log(1, a, v);
    if (!mmio_st32(a, v)) fault(EXC_STORE_PROHIB, a);
}

static void st_sub(uint32_t a, uint32_t v, int bytes)
{
    if (is_mmio(a)) {
        uint32_t al = a & ~3u, sh = (a & 3) * 8, mask = (bytes == 1 ? 0xFFu : 0xFFFFu) << sh;
        int ok; uint32_t old = mmio_ld32(al, &ok);
        if (al - PERI_BASE < 4 || al - (PERI_BASE + 0xF00) < 4) old = 0;   // UART FIFO: write the byte itself
        mmio_st32(al, (old & ~mask) | ((v << sh) & mask));
        return;
    }
    uint8_t *p = NULL;
    if (a - DRAM_BASE < DRAM_SIZE) p = mem_dram + (a - DRAM_BASE);
    else if (a - IRAM_BASE < IRAM_SIZE) p = mem_iram + (a - IRAM_BASE);
    else if (a - RTCMEM_BASE < RTCMEM_SIZE) p = mem_rtc + (a - RTCMEM_BASE);
    if (!p) fault(EXC_STORE_PROHIB, a);
    p[0] = (uint8_t)v;
    if (bytes == 2) p[1] = (uint8_t)(v >> 8);
}
void mem_st16(uint32_t a, uint32_t v) { st_sub(a, v, 2); }
void mem_st8(uint32_t a, uint32_t v) { st_sub(a, v, 1); }

// Non-faulting accessors for HLE code (bad pointers are logged, reads return 0).
uint8_t *guest_ptr(uint32_t a, uint32_t n)
{
    if (a - DRAM_BASE < DRAM_SIZE && n <= DRAM_SIZE - (a - DRAM_BASE)) return mem_dram + (a - DRAM_BASE);
    if (a - IRAM_BASE < IRAM_SIZE && n <= IRAM_SIZE - (a - IRAM_BASE)) return mem_iram + (a - IRAM_BASE);
    if (a - RTCMEM_BASE < RTCMEM_SIZE && n <= RTCMEM_SIZE - (a - RTCMEM_BASE)) return mem_rtc + (a - RTCMEM_BASE);
    return NULL;
}

uint8_t hle_rd8(uint32_t a)
{
    int ok; uint32_t v;
    if (is_mmio(a)) v = mmio_ld32(a & ~3u, &ok) >> ((a & 3) * 8);
    else v = mmio_ld32(a, &ok);
    if (!ok) { ev_log("HLE read from unmapped %08x (pc %08x)", a, C.pc); return 0; }
    return (uint8_t)v;
}

uint32_t hle_rd32(uint32_t a)
{
    int ok; uint32_t v = mmio_ld32(a, &ok);
    if (!ok) { ev_log("HLE read from unmapped %08x (pc %08x)", a, C.pc); return 0; }
    return v;
}

void hle_wr8(uint32_t a, uint8_t v)
{
    uint8_t *p = guest_ptr(a, 1);
    if (p) { *p = v; return; }
    if (is_mmio(a)) {
        int ok; uint32_t al = a & ~3u, sh = (a & 3) * 8, old = mmio_ld32(al, &ok);
        mmio_st32(al, (old & ~(0xFFu << sh)) | ((uint32_t)v << sh));
        return;
    }
    ev_log("HLE write to unmapped %08x (pc %08x)", a, C.pc);
}

void hle_wr32(uint32_t a, uint32_t v)
{
    if (!mmio_st32(a, v)) ev_log("HLE write to unmapped %08x (pc %08x)", a, C.pc);
}

void hle_read(uint32_t a, void *dst, uint32_t n)
{
    uint8_t *p = guest_ptr(a, n);
    if (p) { memcpy(dst, p, n); return; }
    for (uint32_t i = 0; i < n; i++) ((uint8_t *)dst)[i] = hle_rd8(a + i);
}

void hle_write(uint32_t a, const void *src, uint32_t n)
{
    uint8_t *p = guest_ptr(a, n);
    if (p) { memcpy(p, src, n); return; }
    for (uint32_t i = 0; i < n; i++) hle_wr8(a + i, ((const uint8_t *)src)[i]);
}

// ---------------------------------------------------------------- scheduling
void soc_schedule(void)
{
    uint64_t n = E.slice_end;
    if (wdt.due < n) n = wdt.due;
    if (mac_timer1_due < n) n = mac_timer1_due;
    if (rtc_due < n) n = rtc_due;
    for (int u = 0; u < 2; u++) if (uart[u].next < n) n = uart[u].next;
    if (E.ccomp_tick < n) n = E.ccomp_tick;
    if (hspi_busy_until && hspi_busy_until < n) n = hspi_busy_until;
    if (frc1.running && frc1.expire < n) n = frc1.expire;
    if (frc2.alarm_tick < n) n = frc2.alarm_tick;
    if (i2s_slc_due() < n) n = i2s_slc_due();
    // TX_RESULT holds one completion. Preserve it until the driver acknowledges
    // the status, even if another queue has already reached its completion time.
    if (!(dport[MAC_INT_ST / 4] & MAC_TX_START_DONE))
        for (unsigned q = 0; q < MAC_TX_QUEUES; q++) if (mac_tx_due[q] < n) n = mac_tx_due[q];
    E.next_event = n;
}

void soc_events(void)
{
    uint64_t now = E.tick;
    if (now >= wdt.due) wdt_event();
    if (now >= mac_timer1_due) {
        mac_timer1_due = UINT64_MAX;
        dport[0x210c8 / 4] &= ~0x80000000u;
        if (dport[0x21058 / 4] & 0x80000000u) {
            dport[MAC_INT_ST / 4] |= 1u << 26;
            mac_irq();
        }
    }
    if (!(dport[MAC_INT_ST / 4] & MAC_TX_START_DONE)) {
        for (unsigned q = 0; q < MAC_TX_QUEUES; q++) if (now >= mac_tx_due[q]) {
            mac_tx_due[q] = UINT64_MAX;
            dport[(MAC_TX_CTL0 - q * MAC_TX_STRIDE) / 4] &= ~MAC_TX_ENABLE;
            dport[MAC_TX_RESULT / 4] = q << 12;  // queue number; result bits 31:28 = success
            // The SDK handles coalesced TX-start/TX-done: it first records the
            // active frame, then runs lmacProcessTxSuccess and releases it itself.
            dport[MAC_INT_ST / 4] |= MAC_TX_START_DONE;
            mac_irq();
            break;
        }
    }
    for (int u = 0; u < 2; u++) if (now >= uart[u].next) uart_update(u);
    if (now >= i2s_slc_due()) i2s_slc_event(now);
    if (now >= rtc_due) {
        rtc_due = UINT64_MAX;
        rtc_st |= RTC_INT_MATCH;
        rtc_irq();
    }
    if (hspi_busy_until && now >= hspi_busy_until) hspi_done();
    if (now >= E.ccomp_tick) {
        C.intpend |= 1u << INUM_CCOMP;
        irq_update();
        E.ccomp_tick += 0x100000000ull * E.tpc;
    }
    if (frc1.running && now >= frc1.expire) {
        int nmi = dport[0] & 1;
        irq_raise_edge(nmi ? INUM_NMI : INUM_FRC1);
        if ((frc1.ctrl & 0x40) && frc1.load) {
            frc1.count_at = frc1.load;
            frc1.ref = frc1.expire;
            frc1.expire += (uint64_t)frc1.load * frc_period(frc1.ctrl);
        } else {
            frc1.count_at = 0;
            frc1.running = 0;
        }
    }
    if (now >= frc2.alarm_tick) {
        irq_raise_edge(INUM_FRC2);
        frc2.alarm_tick += 0x100000000ull * frc_period(frc2.ctrl);
    }
    if (now >= E.slice_end) {
        E.slice_end = now + SLICE_TICKS;
        soc_schedule();
        host_service();
    }
    soc_schedule();
}

// ---------------------------------------------------------------- reset
void soc_reset(bool keep_rtc)
{
    // The RTC domain (0x60000700..0x600007FF: counter, SLP_VAL, scratch, wake status) survives every reset but a power cycle.
    uint32_t rtc_regs[64];
    memcpy(rtc_regs, &peri[0x700 / 4], sizeof rtc_regs);
    memset(peri, 0, sizeof peri);
    if (keep_rtc) memcpy(&peri[0x700 / 4], rtc_regs, sizeof rtc_regs);
    memset(dport, 0, sizeof dport);
    flash_chip.strict_qe = E.flash_qe_strict;
    spi0_init_from_header();
    icache_flush();
    icache_sync();                         // cache off: the boot ROM loads images with SPIRead
    i2s_slc_reset();
    memset(&wdt, 0, sizeof wdt);
    wdt.due = mac_timer1_due = UINT64_MAX;
    for (unsigned q = 0; q < MAC_TX_QUEUES; q++) mac_tx_due[q] = UINT64_MAX;
    hspi_busy_until = 0;
    memset(uart, 0, sizeof uart);
    uart[0].next = uart[1].next = UINT64_MAX;
    uart[0].cts_ext = uart[0].dsr_ext = uart[1].cts_ext = uart[1].dsr_ext = 1;
    uart[0].cts_last = uart[0].dsr_last = uart[1].cts_last = uart[1].dsr_last = 1;
    gpio_out = gpio_en = gpio_status = 0;
    memset(gpio_pin, 0, sizeof gpio_pin);
    sd_ref = 0;
    gp16_out = gp16_en = gp16_conf = gp16_func = 0;
    memset(&frc1, 0, sizeof frc1);
    memset(&frc2, 0, sizeof frc2);
    frc2.alarm_tick = UINT64_MAX;
    // IO_MUX reset: GPIO1/GPIO3 are U0TXD/U0RXD (function 0), pull-ups on
    for (int p = 0; p < 16; p++) peri[(0x800 + iomux_off[p]) / 4] = (p == 1 || p == 3) ? 0x80 : (gpio_func_of(p) == 0 ? 0x80 : 0x80);
    uart[0].clkdiv = uart[1].clkdiv = 80000000 / 74880 * 26 / 40;  // ROM sets 74880 baud on a 26 MHz crystal
    uart[0].conf0 = uart[1].conf0 = 0x1C;
    if (!keep_rtc) memset(mem_rtc, 0, sizeof mem_rtc);
    memset(mem_dram, 0, sizeof mem_dram);
    memset(mem_iram, 0, sizeof mem_iram);
    E.irq_lines = 0;
    if (!keep_rtc) { rtc_off = (uint32_t)-(int32_t)rtc_count64(); rtc_st = 0; rtc_due = UINT64_MAX; }
    else rtc_arm();
    rtc_irq();
    E.flash_map_off = 0;
    cpu_fetch_invalidate();
    // eFuse as the SDK's call_user_start_local reads it (base 0x3FEFFE00 + 0x250..0x25C): word 2 bit 15 = ESP8266
    // family (else "Firmware ONLY supports ESP8266!!!"), bit 12 clear = default OUI 18:FE:34, so the MAC is
    // 18:FE:34:EE:B0:01 (NIC bytes made up). Chip identity is independent of
    // capacity: an ESP8266 can have 1 MiB external flash, and ESP8285H16 has 2 MiB.
    efuse[0] = 0x01000000u | (E.chip_profile && E.chip_profile->embedded_flash ? 0x10 : 0);
    efuse[1] = 0x0000EEB0u;
    efuse[2] = 0x00008000u;
    efuse[3] = 0;
    level_now = 0;
    memset(mode_now, 0, sizeof mode_now);
    gpio_eval();
    gpio_status = 0;
    gpio_irq_line();
    pins_dirty = 1;
}

void soc_power_on(void)
{
    for (int i = 0; i <= 16; i++) ext_level[i] = -1;
    soc_reset(false);
}

// ---- Side-effect-free memory peek & pixel-canvas access watcher ----
dbg_mem_watch_t g_mem_watch;

bool emu_peek_byte(uint32_t a, uint8_t *out)
{
    if (a - DRAM_BASE < DRAM_SIZE) { *out = mem_dram[a - DRAM_BASE]; return true; }
    if (a - IRAM_BASE < IRAM_SIZE) { *out = mem_iram[a - IRAM_BASE]; return true; }
    if (a - FLASHMAP_BASE < FLASHMAP_SIZE) {
        uint32_t fo = E.flash_map_off + (a - FLASHMAP_BASE);
        if (E.flash && fo < E.flash_size) { *out = E.flash[fo]; return true; }
        *out = 0xFF; return true;
    }
    if (a - ROM_BASE < ROM_SIZE) { *out = mem_rom[a - ROM_BASE]; return true; }
    if (a - RTCMEM_BASE < RTCMEM_SIZE) { *out = mem_rtc[a - RTCMEM_BASE]; return true; }
    if (a - PERI_BASE < PERI_SIZE) {
        uint32_t off = a - PERI_BASE;
        uint32_t w = (off / 4 < PERI_SIZE / 4) ? peri[off / 4] : 0;
        *out = (uint8_t)((w >> ((off & 3) * 8)) & 0xFFu);
        return true;
    }
    if (a - DPORT_BASE < DPORT_SIZE) {
        uint32_t off = a - DPORT_BASE;
        uint32_t w = (off / 4 < DPORT_SIZE / 4) ? dport[off / 4] : 0;
        *out = (uint8_t)((w >> ((off & 3) * 8)) & 0xFFu);
        return true;
    }
    *out = 0;
    return false;
}

bool emu_peek_u32(uint32_t a, uint32_t *out)
{
    uint8_t b0, b1, b2, b3;
    if (!emu_peek_byte(a, &b0) || !emu_peek_byte(a + 1, &b1) ||
        !emu_peek_byte(a + 2, &b2) || !emu_peek_byte(a + 3, &b3)) {
        *out = 0;
        return false;
    }
    *out = (uint32_t)b0 | ((uint32_t)b1 << 8) | ((uint32_t)b2 << 16) | ((uint32_t)b3 << 24);
    return true;
}

dbg_prof_t g_prof;

bool emu_poke_byte(uint32_t a, uint8_t v)
{
    if (a - DRAM_BASE < DRAM_SIZE) { mem_dram[a - DRAM_BASE] = v; return true; }
    if (a - IRAM_BASE < IRAM_SIZE) { mem_iram[a - IRAM_BASE] = v; return true; }
    if (a - RTCMEM_BASE < RTCMEM_SIZE) { mem_rtc[a - RTCMEM_BASE] = v; return true; }
    if (a - FLASHMAP_BASE < FLASHMAP_SIZE) {
        uint32_t fo = E.flash_map_off + (a - FLASHMAP_BASE);
        if (E.flash && fo < E.flash_size) { E.flash[fo] = v; E.flash_dirty = true; return true; }
        return false;
    }
    if (a - PERI_BASE < PERI_SIZE) {
        uint32_t off = a - PERI_BASE;
        if (off / 4 < PERI_SIZE / 4) {
            uint32_t sh = (off & 3u) * 8u;
            peri[off / 4] = (peri[off / 4] & ~(0xFFu << sh)) | ((uint32_t)v << sh);
            return true;
        }
        return false;
    }
    if (a - DPORT_BASE < DPORT_SIZE) {
        uint32_t off = a - DPORT_BASE;
        if (off / 4 < DPORT_SIZE / 4) {
            uint32_t sh = (off & 3u) * 8u;
            dport[off / 4] = (dport[off / 4] & ~(0xFFu << sh)) | ((uint32_t)v << sh);
            return true;
        }
        return false;
    }
    return false;
}

// ---- Virtual Buzzer Module (Active + Passive, up to 4 concurrent) ----
typedef struct {
    buzzer_cfg_t cfg;
    int          last_lv;
    uint64_t     last_edge_tick;
    uint64_t     hi_ticks;
    uint64_t     lo_ticks;
    double       meas_freq;
    double       meas_duty;
    double       phase;
    bool         sounding;
} buzzer_state_t;

static buzzer_state_t g_buzz[MAX_BUZZERS];
static bool g_buzz_inited = false;

static void buzz_ensure_init(void)
{
    if (g_buzz_inited) return;
    g_buzz_inited = true;
    static const int DEF_PINS[MAX_BUZZERS] = { 15, 12, 13, 14 };
    for (int i = 0; i < MAX_BUZZERS; i++) {
        g_buzz[i].cfg.enabled = false;
        g_buzz[i].cfg.type = (i == 0) ? BUZZ_ACTIVE : BUZZ_PASSIVE;
        g_buzz[i].cfg.pin = DEF_PINS[i];
        g_buzz[i].cfg.active_high = true;
        g_buzz[i].cfg.active_freq = 2300; // classic active piezo buzzer resonant freq
        g_buzz[i].meas_duty = 0.5;
    }
}

void soc_buzzer_get_config(int idx, buzzer_cfg_t *out)
{
    buzz_ensure_init();
    if (!out) return;
    if (idx < 0 || idx >= MAX_BUZZERS) idx = 0;
    *out = g_buzz[idx].cfg;
}

void soc_buzzer_set_config(int idx, const buzzer_cfg_t *cfg)
{
    buzz_ensure_init();
    if (!cfg || idx < 0 || idx >= MAX_BUZZERS) return;
    g_buzz[idx].cfg = *cfg;
    if (g_buzz[idx].cfg.pin < 0) g_buzz[idx].cfg.pin = 0;
    if (g_buzz[idx].cfg.pin > 16) g_buzz[idx].cfg.pin = 16;
    if (g_buzz[idx].cfg.active_freq < 100) g_buzz[idx].cfg.active_freq = 100;
    if (g_buzz[idx].cfg.active_freq > 16000) g_buzz[idx].cfg.active_freq = 16000;
    g_buzz[idx].last_lv = (int)((level_now >> g_buzz[idx].cfg.pin) & 1u);
    g_buzz[idx].last_edge_tick = 0;
    g_buzz[idx].hi_ticks = 0;
    g_buzz[idx].lo_ticks = 0;
    g_buzz[idx].meas_freq = 0.0;
    g_buzz[idx].sounding = false;
}

static void soc_buzzer_step(uint32_t lv)
{
    if (!g_buzz_inited) return;
    for (int i = 0; i < MAX_BUZZERS; i++) {
        buzzer_state_t *b = &g_buzz[i];
        if (!b->cfg.enabled) { b->sounding = false; continue; }
        int nl = (int)((lv >> b->cfg.pin) & 1u);
        if (b->cfg.type == BUZZ_ACTIVE) {
            b->last_lv = nl;
            b->sounding = ((nl != 0) == b->cfg.active_high);
        } else {
            if (nl != b->last_lv) {
                uint64_t now = E.tick;
                if (b->last_edge_tick > 0 && now > b->last_edge_tick) {
                    uint64_t dt = now - b->last_edge_tick;
                    if (nl == 0) b->hi_ticks = dt;
                    else         b->lo_ticks = dt;
                    uint64_t per = b->hi_ticks + b->lo_ticks;
                    if (per > 0 && b->hi_ticks > 0 && b->lo_ticks > 0) {
                        double f = 160000000.0 / (double)per;
                        double d = (double)b->hi_ticks / (double)per;
                        if (d < 0.05) d = 0.05;
                        if (d > 0.95) d = 0.95;
                        b->meas_freq = f;
                        b->meas_duty = d;
                    }
                }
                b->last_edge_tick = now;
                b->last_lv = nl;
            }
        }
    }
}

int soc_buzzer_current_hz(int idx)
{
    if (!g_buzz_inited || idx < 0 || idx >= MAX_BUZZERS || !emu_is_loaded() || emu_is_paused()) return 0;
    buzzer_state_t *b = &g_buzz[idx];
    if (!b->cfg.enabled) return 0;
    if (b->cfg.type == BUZZ_ACTIVE) {
        return ((b->last_lv != 0) == b->cfg.active_high) ? b->cfg.active_freq : 0;
    }
    uint64_t now = E.tick;
    if (b->last_edge_tick > 0 && now >= b->last_edge_tick &&
        (now - b->last_edge_tick) < 8000000ull &&
        b->meas_freq >= 20.0 && b->meas_freq <= 18000.0) {
        return (int)(b->meas_freq + 0.5);
    }
    return 0;
}

bool soc_buzzer_any_sounding(void)
{
    if (!g_buzz_inited || !emu_is_loaded() || emu_is_paused()) return false;
    uint64_t now = E.tick;
    for (int i = 0; i < MAX_BUZZERS; i++) {
        buzzer_state_t *b = &g_buzz[i];
        if (!b->cfg.enabled) continue;
        if (b->cfg.type == BUZZ_ACTIVE) {
            if (((b->last_lv != 0) == b->cfg.active_high)) return true;
        } else {
            if (b->last_edge_tick > 0 && now >= b->last_edge_tick &&
                (now - b->last_edge_tick) < 8000000ull &&
                b->meas_freq >= 20.0 && b->meas_freq <= 18000.0)
                return true;
        }
    }
    return false;
}

void soc_buzzer_mix_audio(int16_t *dst, int samples, int sample_rate)
{
    if (!dst || samples <= 0 || sample_rate <= 0) return;
    memset(dst, 0, (size_t)samples * sizeof(int16_t));
    if (!g_buzz_inited || !emu_is_loaded() || emu_is_paused()) return;

    uint64_t now = E.tick;
    double freqs[MAX_BUZZERS] = { 0 };
    double dutys[MAX_BUZZERS] = { 0.5, 0.5, 0.5, 0.5 };
    int active_n = 0;

    for (int i = 0; i < MAX_BUZZERS; i++) {
        buzzer_state_t *b = &g_buzz[i];
        if (!b->cfg.enabled) continue;
        if (b->cfg.type == BUZZ_ACTIVE) {
            if ((b->last_lv != 0) == b->cfg.active_high) {
                freqs[i] = (double)b->cfg.active_freq;
                dutys[i] = 0.5;
                active_n++;
            }
        } else {
            if (b->last_edge_tick > 0 && now >= b->last_edge_tick &&
                (now - b->last_edge_tick) < 8000000ull &&
                b->meas_freq >= 20.0 && b->meas_freq <= 18000.0) {
                freqs[i] = b->meas_freq;
                dutys[i] = b->meas_duty;
                active_n++;
            }
        }
    }
    if (active_n == 0) return;

    double inv_sr = 1.0 / (double)sample_rate;
    for (int s = 0; s < samples; s++) {
        int32_t acc = 0;
        for (int i = 0; i < MAX_BUZZERS; i++) {
            if (freqs[i] <= 0.0) continue;
            buzzer_state_t *b = &g_buzz[i];
            b->phase += freqs[i] * inv_sr;
            if (b->phase >= 1.0) b->phase -= floor(b->phase);
            acc += (b->phase < dutys[i]) ? 4200 : -4200;
        }
        if (acc > 32767) acc = 32767;
        if (acc < -32768) acc = -32768;
        dst[s] = (int16_t)acc;
    }
}

// ---------------------------------------------------------------- 8-Channel Logic Analyzer
static struct {
    bool        enabled;
    uint32_t    div;         // 80 MHz / div (1 = 80 MHz, 2 = 40 MHz, ..., 8192 = 9.77 kHz)
    int         trig_mode;   // LA_TRIG_FREE .. LA_TRIG_ANY
    int         trig_pin;    // 0..16
    bool        armed;
    bool        triggered;
    uint64_t    trig_tick;
    int         post_rem;
    uint32_t    last_mask;
    uint64_t    last_sample_tick;
    int         max_edges;   // <= LA_RING_SIZE (0 => LA_RING_SIZE)
    uint64_t    max_dur_us;  // rolling duration cap in us (0 => unlimited)
    int         head;        // next write index
    int         count;       // valid entries (<= LA_RING_SIZE)
    la_sample_t ring[LA_RING_SIZE];
} g_la = { .div = 1, .trig_mode = LA_TRIG_FREE, .trig_pin = 14, .max_edges = LA_RING_SIZE, .max_dur_us = 0 };

static void la_evict(uint64_t now_tick)
{
    int cap = (g_la.max_edges > 0 && g_la.max_edges <= LA_RING_SIZE) ? g_la.max_edges : LA_RING_SIZE;
    if (g_la.count > cap) g_la.count = cap;
    if (g_la.max_dur_us > 0 && g_la.count > 0) {
        uint64_t max_ticks = g_la.max_dur_us * 160ull;
        uint64_t cutoff = (now_tick > max_ticks) ? (now_tick - max_ticks) : 0;
        while (g_la.count > 1) {
            int oldest = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
            int next   = (oldest + 1) % LA_RING_SIZE;
            if (g_la.ring[next].tick <= cutoff) {
                g_la.count--;
            } else {
                break;
            }
        }
        int oldest = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
        if (g_la.ring[oldest].tick < cutoff) {
            g_la.ring[oldest].tick = cutoff;
        }
    }
}

static void la_push_raw(uint64_t tick, uint32_t mask)
{
    uint64_t step = (uint64_t)(g_la.div ? g_la.div : 1u) * 2ull; // 160 MHz ticks per sample
    uint64_t qtick = (tick / step) * step;
    if (g_la.count > 0) {
        int prev_i = (g_la.head - 1 + LA_RING_SIZE) % LA_RING_SIZE;
        if (g_la.ring[prev_i].tick == qtick) {
            // Same sample bucket at current capture rate: overwrite with latest sampled state
            g_la.ring[prev_i].gpio_mask = mask;
            g_la.last_mask = mask;
            g_la.last_sample_tick = qtick;
            la_evict(qtick);
            return;
        }
    }
    g_la.ring[g_la.head].tick = qtick;
    g_la.ring[g_la.head].gpio_mask = mask;
    g_la.head = (g_la.head + 1) % LA_RING_SIZE;
    if (g_la.count < LA_RING_SIZE) g_la.count++;
    g_la.last_mask = mask;
    g_la.last_sample_tick = qtick;
    la_evict(qtick);
}

static void soc_la_step(uint32_t gpio_levels, uint32_t changed)
{
    if (!g_la.enabled || !changed) return;
    if (g_la.trig_mode != LA_TRIG_FREE) {
        if (!g_la.armed && !g_la.triggered) return;
        if (g_la.armed && !g_la.triggered) {
            uint32_t bit = 1u << (g_la.trig_pin & 31);
            if (changed & bit) {
                bool lv = (gpio_levels & bit) != 0;
                bool hit = (g_la.trig_mode == LA_TRIG_ANY) ||
                           (g_la.trig_mode == LA_TRIG_RISE && lv) ||
                           (g_la.trig_mode == LA_TRIG_FALL && !lv);
                if (hit) {
                    g_la.triggered = true;
                    g_la.armed = false;
                    uint64_t step = (uint64_t)(g_la.div ? g_la.div : 1u) * 2ull;
                    g_la.trig_tick = (E.tick / step) * step;
                    int cap_e = (g_la.max_edges > 0 && g_la.max_edges <= LA_RING_SIZE) ? g_la.max_edges : LA_RING_SIZE; g_la.post_rem = cap_e / 2;
                }
            }
        }
        la_push_raw(E.tick, gpio_levels);
        if (g_la.triggered) {
            if (--g_la.post_rem <= 0) g_la.enabled = false;
        }
    } else {
        la_push_raw(E.tick, gpio_levels);
    }
}

void soc_la_set_enabled(bool en)
{
    g_la.enabled = en;
    if (en) {
        if (g_la.trig_mode != LA_TRIG_FREE && !g_la.triggered) g_la.armed = true;
        if (g_la.count == 0) la_push_raw(E.tick, level_now);
    }
}

bool soc_la_is_enabled(void) { return g_la.enabled; }

void soc_la_set_div(uint32_t div)
{
    if (div < 1u) div = 1u;
    if (div > 8192u) div = 8192u;
    g_la.div = div;
}

uint32_t soc_la_get_div(void) { return g_la.div ? g_la.div : 1u; }

void soc_la_set_cap(int max_edges, uint64_t max_dur_us)
{
    if (max_edges <= 0 || max_edges > LA_RING_SIZE) max_edges = LA_RING_SIZE;
    if (max_edges < 16) max_edges = 16;
    g_la.max_edges = max_edges;
    g_la.max_dur_us = max_dur_us;
    la_evict(E.tick);
}

void soc_la_get_cap(int *max_edges, uint64_t *max_dur_us)
{
    int cap = (g_la.max_edges > 0 && g_la.max_edges <= LA_RING_SIZE) ? g_la.max_edges : LA_RING_SIZE;
    if (max_edges) *max_edges = cap;
    if (max_dur_us) *max_dur_us = g_la.max_dur_us;
}

void soc_la_set_trigger(int mode, int pin)
{
    if (mode < LA_TRIG_FREE || mode > LA_TRIG_ANY) mode = LA_TRIG_FREE;
    if (pin < 0 || pin > 16) pin = 14;
    g_la.trig_mode = mode;
    g_la.trig_pin = pin;
    g_la.triggered = false;
    g_la.trig_tick = 0;
    g_la.armed = (mode != LA_TRIG_FREE) && g_la.enabled;
}

void soc_la_get_trigger(int *mode, int *pin, bool *triggered, bool *armed, uint64_t *trig_tick_out)
{
    if (mode) *mode = g_la.trig_mode;
    if (pin) *pin = g_la.trig_pin;
    if (triggered) *triggered = g_la.triggered;
    if (armed) *armed = g_la.armed;
    if (trig_tick_out) *trig_tick_out = g_la.trig_tick;
}

void soc_la_arm(void)
{
    g_la.head = 0;
    g_la.count = 0;
    g_la.triggered = false;
    g_la.trig_tick = 0;
    g_la.enabled = true;
    g_la.armed = (g_la.trig_mode != LA_TRIG_FREE);
    la_push_raw(E.tick, level_now);
}

void soc_la_clear(void)
{
    g_la.head = 0;
    g_la.count = 0;
    g_la.triggered = false;
    g_la.trig_tick = 0;
    g_la.armed = (g_la.trig_mode != LA_TRIG_FREE) && g_la.enabled;
    if (g_la.enabled) la_push_raw(E.tick, level_now);
}

int soc_la_snapshot(la_sample_t *out, int max_n, uint64_t *now_tick_out)
{
    if (g_la.enabled && g_la.max_dur_us > 0) la_evict(E.tick);
    if (now_tick_out) *now_tick_out = E.tick;
    if (!out || max_n <= 0 || g_la.count <= 0) return 0;
    int n = g_la.count;
    if (n > max_n) n = max_n;
    int start = (g_la.head - n + LA_RING_SIZE) % LA_RING_SIZE;
    for (int i = 0; i < n; i++) {
        out[i] = g_la.ring[(start + i) % LA_RING_SIZE];
    }
    return n;
}

uint32_t soc_la_live_mask(void) { return level_now; }

bool soc_la_save_vcd(const char *path, const int ch_pins[LA_CHANNELS], const char *const ch_names[LA_CHANNELS])
{
    if (!path || !ch_pins || g_la.count <= 0) return false;
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "$version esp8266emu Logic Analyzer (80MHz/%u) $end\n", (unsigned)soc_la_get_div());
    fprintf(f, "$timescale 1ns $end\n");
    fprintf(f, "$scope module esp8266 $end\n");
    for (int c = 0; c < LA_CHANNELS; c++) {
        char id = (char)('!' + c);
        const char *nm = (ch_names && ch_names[c]) ? ch_names[c] : "CH";
        fprintf(f, "$var wire 1 %c %s_GPIO%d $end\n", id, nm, ch_pins[c]);
    }
    fprintf(f, "$upscope $end\n");
    fprintf(f, "$enddefinitions $end\n");

    int start = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
    uint64_t t0 = g_la.ring[start].tick;
    uint32_t prev = 0xFFFFFFFFu;
    for (int i = 0; i < g_la.count; i++) {
        la_sample_t s = g_la.ring[(start + i) % LA_RING_SIZE];
        uint64_t ns = (s.tick >= t0) ? ((s.tick - t0) * 1000ull / 160ull) : 0ull;
        if (i == 0) {
            fprintf(f, "#0\n$dumpvars\n");
            for (int c = 0; c < LA_CHANNELS; c++) {
                int lv = (s.gpio_mask >> (ch_pins[c] & 31)) & 1;
                fprintf(f, "%d%c\n", lv, (char)('!' + c));
            }
            fprintf(f, "$end\n");
            prev = s.gpio_mask;
        } else {
            bool any = false;
            for (int c = 0; c < LA_CHANNELS; c++) {
                int b = ch_pins[c] & 31;
                if (((s.gpio_mask ^ prev) >> b) & 1u) { any = true; break; }
            }
            if (!any) continue;
            fprintf(f, "#%llu\n", (unsigned long long)ns);
            for (int c = 0; c < LA_CHANNELS; c++) {
                int b = ch_pins[c] & 31;
                if (((s.gpio_mask ^ prev) >> b) & 1u) {
                    int lv = (s.gpio_mask >> b) & 1;
                    fprintf(f, "%d%c\n", lv, (char)('!' + c));
                }
            }
            prev = s.gpio_mask;
        }
    }
    fclose(f);
    return true;
}

bool soc_la_save_csv(const char *path, const int ch_pins[LA_CHANNELS], const char *const ch_names[LA_CHANNELS], bool with_timestamp)
{
    if (!path || !ch_pins || g_la.count <= 0) return false;
    FILE *f = fopen(path, "w");
    if (!f) return false;

    if (with_timestamp) fprintf(f, "time_us,");
    for (int c = 0; c < LA_CHANNELS; c++) {
        const char *nm = (ch_names && ch_names[c]) ? ch_names[c] : "CH";
        fprintf(f, "%s_GPIO%d%s", nm, ch_pins[c], (c + 1 < LA_CHANNELS) ? "," : "\n");
    }

    int start = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
    uint64_t t0 = g_la.ring[start].tick;
    if (with_timestamp) {
        // Edge-based CSV with exact microsecond timestamps
        for (int i = 0; i < g_la.count; i++) {
            la_sample_t s = g_la.ring[(start + i) % LA_RING_SIZE];
            double us = (s.tick >= t0) ? ((double)(s.tick - t0) / 160.0) : 0.0;
            fprintf(f, "%.3f,", us);
            for (int c = 0; c < LA_CHANNELS; c++) {
                int lv = (int)((s.gpio_mask >> (ch_pins[c] & 31)) & 1u);
                fprintf(f, "%d%s", lv, (c + 1 < LA_CHANNELS) ? "," : "\n");
            }
        }
    } else {
        // Uniform-rate CSV at 80 MHz / div (capped at 1,000,000 rows)
        uint64_t step = (uint64_t)soc_la_get_div() * 2ull;
        uint64_t t_end = g_la.ring[(start + g_la.count - 1) % LA_RING_SIZE].tick;
        uint64_t t_begin = t0;
        const uint64_t MAX_ROWS = 1000000ull;
        if (t_end > t_begin && (t_end - t_begin) / step > MAX_ROWS) {
            t_begin = t_end - MAX_ROWS * step;
        }
        int idx = 0;
        uint32_t cur = g_la.ring[start].gpio_mask;
        for (uint64_t t = t_begin; t <= t_end; t += step) {
            while (idx < g_la.count && g_la.ring[(start + idx) % LA_RING_SIZE].tick <= t) {
                cur = g_la.ring[(start + idx) % LA_RING_SIZE].gpio_mask;
                idx++;
            }
            for (int c = 0; c < LA_CHANNELS; c++) {
                int lv = (int)((cur >> (ch_pins[c] & 31)) & 1u);
                fprintf(f, "%d%s", lv, (c + 1 < LA_CHANNELS) ? "," : "\n");
            }
        }
    }
    fclose(f);
    return true;
}

bool soc_la_save_raw(const char *path, const int ch_pins[LA_CHANNELS])
{
    if (!path || !ch_pins || g_la.count <= 0) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;

    int start = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
    uint64_t step = (uint64_t)soc_la_get_div() * 2ull;
    uint64_t t0 = g_la.ring[start].tick;
    uint64_t t_end = g_la.ring[(start + g_la.count - 1) % LA_RING_SIZE].tick;
    uint64_t t_begin = t0;
    const uint64_t MAX_BYTES = 1000000ull;
    if (t_end > t_begin && (t_end - t_begin) / step > MAX_BYTES) {
        t_begin = t_end - MAX_BYTES * step;
    }

    uint8_t chunk[4096];
    size_t clen = 0;
    int idx = 0;
    uint32_t cur = g_la.ring[start].gpio_mask;
    for (uint64_t t = t_begin; t <= t_end; t += step) {
        while (idx < g_la.count && g_la.ring[(start + idx) % LA_RING_SIZE].tick <= t) {
            cur = g_la.ring[(start + idx) % LA_RING_SIZE].gpio_mask;
            idx++;
        }
        uint8_t byte = 0;
        for (int c = 0; c < LA_CHANNELS; c++) {
            if ((cur >> (ch_pins[c] & 31)) & 1u) byte |= (uint8_t)(1u << c);
        }
        chunk[clen++] = byte;
        if (clen == sizeof chunk) { fwrite(chunk, 1, clen, f); clen = 0; }
    }
    if (clen > 0) fwrite(chunk, 1, clen, f);
    fclose(f);
    return true;
}
