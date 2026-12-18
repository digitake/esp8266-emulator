// Virtual GPIO expanders:
//   - 74HC595: 1..4 daisy-chained 8-bit shift registers (8..32 outputs) over bit-bang GPIO or HSPI
//   - PCF8574 / PCF8574A: I2C 8-bit quasi-bidirectional GPIO expander (full write + read + ACK)
#include "soc_internal.h"
#include "components/gpio.h"
#include "components/gpio_expander.h"
#include "components/gpio_export.h"
#include <string.h>

// ---- 74HC595 state ----
static hc595_cfg_t hc_cfg = {
    .enabled   = false,
    .bus_mode  = HC595_BUS_SPI,
    .data_pin  = 13,
    .clk_pin   = 14,
    .latch_pin = 15,
    .oe_pin    = -1,
    .count     = 1,
};
static uint32_t hc_shift      = 0;
static uint32_t hc_latch      = 0;
static int      hc_prev_clk   = 0;
static int      hc_prev_latch = 0;
static bool     hc_oe_active  = true;

// ---- PCF8574 state ----
enum {
    PCF_IDLE = 0,
    PCF_ADDR,
    PCF_ACK_ADDR_W,
    PCF_ACK_ADDR_R,
    PCF_WRITE_DATA,
    PCF_ACK_WRITE,
    PCF_READ_DATA,
    PCF_READ_ACK,
    PCF_IGNORE,
};

static pcf8574_cfg_t pcf_cfg = {
    .enabled = false,
    .sda_pin = 4,
    .scl_pin = 5,
    .addr    = 0x20,
};
static uint8_t pcf_out_latch = 0xFF;  // Real PCF8574 powers on with all pins HIGH (weak pull-up)
static int8_t  pcf_ext_in[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static int     pcf_i2c_state = PCF_IDLE;
static uint8_t pcf_i2c_shift = 0;
static int     pcf_i2c_bits  = 0;
static uint8_t pcf_read_byte = 0xFF;
static int     pcf_prev_sda  = 1;
static int     pcf_prev_scl  = 1;
static bool    pcf_driving_sda = false;

static bool    exp_dirty = false;

static inline uint32_t hc_mask(void)
{
    int bits = hc_cfg.count * 8;
    return (bits >= 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
}

static inline uint8_t pcf_ext_mask(void)
{
    uint8_t m = 0xFF;
    for (int i = 0; i < 8; i++) {
        if (pcf_ext_in[i] == 0) m &= (uint8_t)~(1u << i);
    }
    return m;
}

static inline uint8_t pcf_effective_pins(void)
{
    // Quasi-bidirectional open-drain: external LOW pulls pin LOW; output LOW holds pin LOW.
    return (uint8_t)(pcf_out_latch & pcf_ext_mask());
}

static int pcf_master_level(int pin)
{
    if (pin < 0 || pin > 15) return 1;
    if (pin_func(pin) == gpio_func_of(pin) && ((gpio_en >> pin) & 1u)) {
        if (!((gpio_out >> pin) & 1u)) return 0;
    }
    return 1;
}

static void pcf_drive_sda(int low)
{
    if (pcf_cfg.sda_pin < 0 || pcf_cfg.sda_pin > 15) return;
    if (!low && !pcf_driving_sda) return;
    pcf_driving_sda = (low != 0);
    ext_level[pcf_cfg.sda_pin] = low ? 0 : -1;
    if (low) level_now &= ~(1u << pcf_cfg.sda_pin);
    else if (pin_level(pcf_cfg.sda_pin)) level_now |= (1u << pcf_cfg.sda_pin);
    else level_now &= ~(1u << pcf_cfg.sda_pin);
}

void soc_gpio_expander_reset(void)
{
    hc_shift = 0;
    hc_latch = 0;
    hc_prev_clk = (hc_cfg.clk_pin >= 0 && hc_cfg.clk_pin <= 16) ? (pin_level(hc_cfg.clk_pin) & 1) : 0;
    hc_prev_latch = (hc_cfg.latch_pin >= 0 && hc_cfg.latch_pin <= 16) ? (pin_level(hc_cfg.latch_pin) & 1) : 0;
    hc_oe_active = (hc_cfg.oe_pin < 0 || hc_cfg.oe_pin > 16) ? true : !(pin_level(hc_cfg.oe_pin) & 1);

    pcf_drive_sda(0);
    pcf_out_latch = 0xFF;
    pcf_i2c_state = PCF_IDLE;
    pcf_i2c_shift = 0;
    pcf_i2c_bits = 0;
    pcf_read_byte = 0xFF;
    pcf_prev_sda = pcf_master_level(pcf_cfg.sda_pin);
    pcf_prev_scl = pcf_master_level(pcf_cfg.scl_pin);

    if (hc_cfg.enabled || pcf_cfg.enabled) exp_dirty = true;
}

void soc_hc595_config(const hc595_cfg_t *cfg)
{
    if (!cfg) return;
    hc_cfg = *cfg;
    if (hc_cfg.count < 1) hc_cfg.count = 1;
    if (hc_cfg.count > 4) hc_cfg.count = 4;
    if (hc_cfg.bus_mode != HC595_BUS_HSPI) hc_cfg.bus_mode = HC595_BUS_SPI;
    hc_prev_clk = (hc_cfg.clk_pin >= 0 && hc_cfg.clk_pin <= 16) ? (pin_level(hc_cfg.clk_pin) & 1) : 0;
    hc_prev_latch = (hc_cfg.latch_pin >= 0 && hc_cfg.latch_pin <= 16) ? (pin_level(hc_cfg.latch_pin) & 1) : 0;
    hc_oe_active = (hc_cfg.oe_pin < 0 || hc_cfg.oe_pin > 16) ? true : !(pin_level(hc_cfg.oe_pin) & 1);
    exp_dirty = true;
}

void soc_pcf8574_config(const pcf8574_cfg_t *cfg)
{
    if (!cfg) return;
    pcf_drive_sda(0);
    pcf_cfg = *cfg;
    pcf_cfg.addr &= 0x7Fu;
    pcf_i2c_state = PCF_IDLE;
    pcf_i2c_bits = 0;
    pcf_prev_sda = pcf_master_level(pcf_cfg.sda_pin);
    pcf_prev_scl = pcf_master_level(pcf_cfg.scl_pin);
    exp_dirty = true;
}

void soc_pcf8574_set_input(int pin, int level)
{
    if (pin < 0 || pin > 7) return;
    int8_t next = (level < 0) ? -1 : (level ? 1 : 0);
    if (pcf_ext_in[pin] != next) {
        pcf_ext_in[pin] = next;
        if (pcf_cfg.enabled) {
            exp_dirty = true;
            if (gpio_export_active()) gpio_export_pcf8574(E.tick, pcf_effective_pins());
        }
    }
}

void soc_hc595_hspi_byte(uint8_t b)
{
    if (__builtin_expect(!hc_cfg.enabled || hc_cfg.bus_mode != HC595_BUS_HSPI, 1)) return;
    hc_shift = ((hc_shift << 8) | (uint32_t)b) & hc_mask();
}

static void hc595_step(void)
{
    if (hc_cfg.bus_mode == HC595_BUS_SPI &&
        hc_cfg.clk_pin >= 0 && hc_cfg.clk_pin <= 16 &&
        hc_cfg.data_pin >= 0 && hc_cfg.data_pin <= 16) {
        int clk = pin_level(hc_cfg.clk_pin) & 1;
        if (hc_prev_clk == 0 && clk == 1) {
            uint32_t bit = (uint32_t)(pin_level(hc_cfg.data_pin) & 1);
            hc_shift = ((hc_shift << 1) | bit) & hc_mask();
        }
        hc_prev_clk = clk;
    }

    if (hc_cfg.latch_pin >= 0 && hc_cfg.latch_pin <= 16) {
        int latch = pin_level(hc_cfg.latch_pin) & 1;
        if (hc_prev_latch == 0 && latch == 1) {
            uint32_t next = hc_shift & hc_mask();
            if (next != hc_latch) {
                hc_latch = next;
                exp_dirty = true;
                if (gpio_export_active()) gpio_export_hc595(E.tick, hc_oe_active ? (hc_latch & hc_mask()) : 0u, hc_oe_active);
            }
        }
        hc_prev_latch = latch;
    }

    if (hc_cfg.oe_pin >= 0 && hc_cfg.oe_pin <= 16) {
        bool oe_act = !(pin_level(hc_cfg.oe_pin) & 1);
        if (oe_act != hc_oe_active) {
            hc_oe_active = oe_act;
            exp_dirty = true;
            if (gpio_export_active()) gpio_export_hc595(E.tick, hc_oe_active ? (hc_latch & hc_mask()) : 0u, hc_oe_active);
        }
    }
}

static void pcf8574_step(void)
{
    if (pcf_cfg.sda_pin < 0 || pcf_cfg.sda_pin > 15 ||
        pcf_cfg.scl_pin < 0 || pcf_cfg.scl_pin > 15) return;
    int sda = pcf_master_level(pcf_cfg.sda_pin);
    int scl = pcf_master_level(pcf_cfg.scl_pin);
    if (sda == pcf_prev_sda && scl == pcf_prev_scl) return;

    if (scl == 1 && pcf_prev_scl == 1 && pcf_prev_sda == 1 && sda == 0) {
        // START / Repeated START
        pcf_i2c_state = PCF_ADDR;
        pcf_i2c_bits = 0;
        pcf_i2c_shift = 0;
        pcf_drive_sda(0);
    } else if (scl == 1 && pcf_prev_scl == 1 && pcf_prev_sda == 0 && sda == 1) {
        // STOP
        pcf_i2c_state = PCF_IDLE;
        pcf_i2c_bits = 0;
        pcf_drive_sda(0);
    } else if (pcf_prev_scl == 0 && scl == 1) {
        // SCL rising: sample master bit (address, write data, or master ACK on read)
        if (pcf_i2c_state == PCF_ADDR || pcf_i2c_state == PCF_WRITE_DATA) {
            pcf_i2c_shift = (uint8_t)((pcf_i2c_shift << 1) | (uint8_t)sda);
            pcf_i2c_bits++;
        } else if (pcf_i2c_state == PCF_READ_DATA) {
            pcf_i2c_bits++;
        } else if (pcf_i2c_state == PCF_READ_ACK) {
            // Master ACK = SDA low (continue reading); Master NACK = SDA high (stop)
            if (sda == 0) {
                pcf_read_byte = pcf_effective_pins();
                pcf_i2c_bits = 0;
                pcf_i2c_state = PCF_READ_DATA;
            } else {
                pcf_i2c_state = PCF_IGNORE;
            }
        }
    } else if (pcf_prev_scl == 1 && scl == 0) {
        // SCL falling: drive ACK / next read bit, or release SDA
        if (pcf_i2c_state == PCF_ADDR && pcf_i2c_bits == 8) {
            if ((pcf_i2c_shift >> 1) == pcf_cfg.addr) {
                pcf_drive_sda(1); // ACK
                if (pcf_i2c_shift & 1u) {
                    pcf_read_byte = pcf_effective_pins();
                    pcf_i2c_state = PCF_ACK_ADDR_R;
                } else {
                    pcf_i2c_state = PCF_ACK_ADDR_W;
                }
            } else {
                pcf_drive_sda(0);
                pcf_i2c_state = PCF_IGNORE;
            }
            pcf_i2c_bits = 0;
            pcf_i2c_shift = 0;
        } else if (pcf_i2c_state == PCF_ACK_ADDR_W) {
            pcf_drive_sda(0);
            pcf_i2c_state = PCF_WRITE_DATA;
        } else if (pcf_i2c_state == PCF_WRITE_DATA && pcf_i2c_bits == 8) {
            if (pcf_out_latch != pcf_i2c_shift) {
                pcf_out_latch = pcf_i2c_shift;
                exp_dirty = true;
                if (gpio_export_active()) gpio_export_pcf8574(E.tick, pcf_effective_pins());
            }
            pcf_drive_sda(1); // ACK
            pcf_i2c_state = PCF_ACK_WRITE;
            pcf_i2c_bits = 0;
            pcf_i2c_shift = 0;
        } else if (pcf_i2c_state == PCF_ACK_WRITE) {
            pcf_drive_sda(0);
            pcf_i2c_state = PCF_WRITE_DATA;
        } else if (pcf_i2c_state == PCF_ACK_ADDR_R) {
            // Transition from address ACK directly to driving MSB (bit 7) of read byte
            pcf_i2c_state = PCF_READ_DATA;
            pcf_i2c_bits = 0;
            pcf_drive_sda(((pcf_read_byte >> 7) & 1u) == 0);
        } else if (pcf_i2c_state == PCF_READ_DATA) {
            if (pcf_i2c_bits < 8) {
                int bit = (pcf_read_byte >> (7 - pcf_i2c_bits)) & 1;
                pcf_drive_sda(bit == 0);
            } else {
                // Finished all 8 bits: release SDA so master can send ACK/NACK
                pcf_drive_sda(0);
                pcf_i2c_state = PCF_READ_ACK;
            }
        }
    }

    pcf_prev_sda = sda;
    pcf_prev_scl = scl;
}

void soc_gpio_expander_step(void)
{
    if (__builtin_expect(!hc_cfg.enabled && !pcf_cfg.enabled, 1)) return;
    if (hc_cfg.enabled)  hc595_step();
    if (pcf_cfg.enabled) pcf8574_step();
}

bool soc_hc595_is_enabled(void)
{
    return hc_cfg.enabled;
}

uint32_t soc_hc595_outputs(int *out_bits, bool *out_oe_active)
{
    if (out_bits)      *out_bits = hc_cfg.count * 8;
    if (out_oe_active) *out_oe_active = hc_oe_active;
    return hc_oe_active ? (hc_latch & hc_mask()) : 0u;
}

bool soc_pcf8574_is_enabled(void)
{
    return pcf_cfg.enabled;
}

uint8_t soc_pcf8574_state(uint8_t *out_latch, uint8_t *out_ext_in, uint8_t *out_addr)
{
    if (out_latch)  *out_latch  = pcf_out_latch;
    if (out_ext_in) *out_ext_in = pcf_ext_mask();
    if (out_addr)   *out_addr   = pcf_cfg.addr;
    return pcf_effective_pins();
}

int soc_pcf8574_get_input(int pin)
{
    if (pin < 0 || pin > 7) return -1;
    return pcf_ext_in[pin];
}

void soc_hc595_get_config(hc595_cfg_t *out)
{
    if (out) *out = hc_cfg;
}

void soc_pcf8574_get_config(pcf8574_cfg_t *out)
{
    if (out) *out = pcf_cfg;
}

bool soc_gpio_expander_take_dirty(void)
{
    if (!exp_dirty) return false;
    exp_dirty = false;
    return true;
}
