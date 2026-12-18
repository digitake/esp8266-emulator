// Unit tests for 74HC595 (bit-bang + HSPI, 1..4 daisy-chained, OE) and PCF8574/PCF8574A (I2C write + read + ACK).
#include "soc_internal.h"
#include "components/gpio.h"
#include "components/gpio_expander.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// Minimal GPIO state stubs matching src/components/gpio.c
uint32_t gpio_out = 0;
uint32_t gpio_en  = 0;
uint32_t level_now = 0xFFFFu;
int      ext_level[17];

int gpio_func_of(int pin) { (void)pin; return 0; }
int pin_func(int pin)     { (void)pin; return 0; }
int pin_level(int pin)
{
    if (pin < 0 || pin > 16) return 1;
    if (ext_level[pin] >= 0) return ext_level[pin];
    if ((gpio_en >> pin) & 1u) return (int)((gpio_out >> pin) & 1u);
    return 1; // pulled up
}

static void reset_pins(void)
{
    gpio_out = 0;
    gpio_en = 0;
    level_now = 0xFFFFu;
    for (int i = 0; i < 17; i++) ext_level[i] = -1;
}

static void set_pp(int pin, int val)
{
    gpio_en |= (1u << pin);
    if (val) gpio_out |= (1u << pin);
    else     gpio_out &= ~(1u << pin);
    if (pin_level(pin)) level_now |= (1u << pin);
    else                level_now &= ~(1u << pin);
    soc_gpio_expander_step();
}

// Open-drain drive (0 = pull low, 1 = release to pull-up)
static void set_od(int pin, int val)
{
    if (val) {
        gpio_en &= ~(1u << pin);
        gpio_out |= (1u << pin);
    } else {
        gpio_en |= (1u << pin);
        gpio_out &= ~(1u << pin);
    }
    if (pin_level(pin)) level_now |= (1u << pin);
    else                level_now &= ~(1u << pin);
    soc_gpio_expander_step();
}

static void hc595_shift_bits(int data_pin, int clk_pin, uint32_t val, int nbits)
{
    for (int i = nbits - 1; i >= 0; i--) {
        set_pp(data_pin, (int)((val >> i) & 1u));
        set_pp(clk_pin, 1);
        set_pp(clk_pin, 0);
    }
}

static void test_hc595_bitbang_and_oe(void)
{
    reset_pins();
    hc595_cfg_t cfg = {
        .enabled = true, .bus_mode = HC595_BUS_SPI,
        .data_pin = 13, .clk_pin = 14, .latch_pin = 15, .oe_pin = 12, .count = 1
    };
    soc_hc595_config(&cfg);
    soc_gpio_expander_reset();
    (void)soc_gpio_expander_take_dirty();

    // OE active low = 0
    set_pp(12, 0);
    set_pp(14, 0);
    set_pp(15, 0);

    hc595_shift_bits(13, 14, 0xA5u, 8);
    int bits = 0; bool oe = false;
    // Before latch rising edge, outputs are still 0
    assert(soc_hc595_outputs(&bits, &oe) == 0x00u);
    assert(bits == 8 && oe == true);

    // Latch rising edge
    set_pp(15, 1);
    set_pp(15, 0);
    assert(soc_hc595_outputs(&bits, &oe) == 0xA5u);
    assert(soc_gpio_expander_take_dirty() == true);
    assert(soc_gpio_expander_take_dirty() == false);

    // OE high disables outputs (reads 0, oe=false)
    set_pp(12, 1);
    assert(soc_hc595_outputs(&bits, &oe) == 0x00u);
    assert(oe == false);
    assert(soc_gpio_expander_take_dirty() == true);

    // OE low re-enables latched 0xA5
    set_pp(12, 0);
    assert(soc_hc595_outputs(&bits, &oe) == 0xA5u);
    assert(oe == true);
}

static void test_hc595_daisychain_and_hspi(void)
{
    reset_pins();
    hc595_cfg_t cfg = {
        .enabled = true, .bus_mode = HC595_BUS_SPI,
        .data_pin = 13, .clk_pin = 14, .latch_pin = 15, .oe_pin = -1, .count = 2
    };
    soc_hc595_config(&cfg);
    soc_gpio_expander_reset();

    set_pp(14, 0);
    set_pp(15, 0);
    hc595_shift_bits(13, 14, 0xBEEFu, 16);
    set_pp(15, 1);
    set_pp(15, 0);
    int bits = 0; bool oe = false;
    assert(soc_hc595_outputs(&bits, &oe) == 0xBEEFu);
    assert(bits == 16 && oe == true);

    // Switch to HSPI mode (2 chips = 16 bits)
    cfg.bus_mode = HC595_BUS_HSPI;
    soc_hc595_config(&cfg);
    soc_gpio_expander_reset();
    set_pp(15, 0);
    soc_hc595_hspi_byte(0xCA);
    soc_hc595_hspi_byte(0xFE);
    assert(soc_hc595_outputs(&bits, &oe) == 0x0000u);
    set_pp(15, 1);
    set_pp(15, 0);
    assert(soc_hc595_outputs(&bits, &oe) == 0xCAFEu);
}

static void i2c_start(int sda, int scl)
{
    set_od(sda, 1);
    set_od(scl, 1);
    set_od(sda, 0);
    set_od(scl, 0);
}

static void i2c_stop(int sda, int scl)
{
    set_od(sda, 0);
    set_od(scl, 1);
    set_od(sda, 1);
}

static int i2c_write_byte(int sda, int scl, uint8_t b)
{
    for (int i = 7; i >= 0; i--) {
        set_od(sda, (b >> i) & 1);
        set_od(scl, 1);
        set_od(scl, 0);
    }
    // Release SDA for slave ACK
    set_od(sda, 1);
    set_od(scl, 1);
    int ack = (pin_level(sda) == 0);
    set_od(scl, 0);
    return ack;
}

static uint8_t i2c_read_byte(int sda, int scl, int send_ack)
{
    uint8_t b = 0;
    set_od(sda, 1);
    for (int i = 7; i >= 0; i--) {
        set_od(scl, 1);
        b = (uint8_t)((b << 1) | (pin_level(sda) ? 1 : 0));
        set_od(scl, 0);
    }
    set_od(sda, send_ack ? 0 : 1);
    set_od(scl, 1);
    set_od(scl, 0);
    set_od(sda, 1);
    return b;
}

static void test_pcf8574_i2c_write_and_read(void)
{
    reset_pins();
    pcf8574_cfg_t cfg = { .enabled = true, .sda_pin = 4, .scl_pin = 5, .addr = 0x20 };
    soc_pcf8574_config(&cfg);
    soc_gpio_expander_reset();
    (void)soc_gpio_expander_take_dirty();

    // Default power-on latch is 0xFF
    uint8_t latch = 0, ext_in = 0, addr = 0;
    assert(soc_pcf8574_state(&latch, &ext_in, &addr) == 0xFFu);
    assert(latch == 0xFFu && ext_in == 0xFFu && addr == 0x20u);

    // Wrong address should NACK
    i2c_start(4, 5);
    assert(i2c_write_byte(4, 5, (0x21 << 1) | 0) == 0);
    i2c_stop(4, 5);

    // Write 0xA5 to 0x20
    i2c_start(4, 5);
    assert(i2c_write_byte(4, 5, (0x20 << 1) | 0) == 1);
    assert(i2c_write_byte(4, 5, 0xA5) == 1);
    i2c_stop(4, 5);

    assert(soc_pcf8574_state(&latch, &ext_in, &addr) == 0xA5u);
    assert(latch == 0xA5u);
    assert(soc_gpio_expander_take_dirty() == true);

    // External button pulls P0 LOW -> effective value becomes 0xA4
    soc_pcf8574_set_input(0, 0);
    assert(soc_pcf8574_state(&latch, &ext_in, &addr) == 0xA4u);
    assert(latch == 0xA5u && ext_in == 0xFEu);

    // I2C read-back should return 0xA4
    i2c_start(4, 5);
    assert(i2c_write_byte(4, 5, (0x20 << 1) | 1) == 1);
    uint8_t got = i2c_read_byte(4, 5, 0);
    i2c_stop(4, 5);
    assert(got == 0xA4u);

    // Release P0 -> effective value returns to 0xA5
    soc_pcf8574_set_input(0, -1);
    assert(soc_pcf8574_state(&latch, &ext_in, &addr) == 0xA5u);
}

int main(void)
{
    test_hc595_bitbang_and_oe();
    test_hc595_daisychain_and_hspi();
    test_pcf8574_i2c_write_and_read();
    puts("test_gpio_expander: all 3 suites passed");
    return 0;
}
