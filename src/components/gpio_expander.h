// Virtual GPIO expanders:
//   - 74HC595: 8..32-bit daisy-chained SPI / bit-bang serial-in, parallel-out shift register
//   - PCF8574 / PCF8574A: I2C 8-bit quasi-bidirectional GPIO expander (write + read)
// Zero overhead when both are disabled.
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum {
    HC595_BUS_SPI  = 0,  // Bit-bang GPIO (DATA/CLK/LATCH)
    HC595_BUS_HSPI = 1,  // Hardware HSPI MOSI/SCK + GPIO LATCH
};

typedef struct {
    bool enabled;
    int  bus_mode;   // HC595_BUS_SPI or HC595_BUS_HSPI
    int  data_pin;   // DS / SER (default 13)
    int  clk_pin;    // SHCP / SRCLK (default 14)
    int  latch_pin;  // STCP / RCLK (default 15)
    int  oe_pin;     // Active-low OE (-1 = tied low / always enabled)
    int  count;      // 1..4 daisy-chained chips (8..32 outputs)
} hc595_cfg_t;

typedef struct {
    bool    enabled;
    int     sda_pin; // default 4
    int     scl_pin; // default 5
    uint8_t addr;    // 7-bit I2C address (default 0x20; PCF8574: 0x20..0x27, PCF8574A: 0x38..0x3F)
} pcf8574_cfg_t;

void soc_gpio_expander_reset(void);
void soc_gpio_expander_step(void);            // Called from gpio_eval()
void soc_hc595_hspi_byte(uint8_t b);          // Called from hspi.c on HSPI TX byte

void soc_hc595_config(const hc595_cfg_t *cfg);
void soc_pcf8574_config(const pcf8574_cfg_t *cfg);
void soc_pcf8574_set_input(int pin, int level); // pin 0..7, level 0|1|-1 (release)
int  soc_pcf8574_get_input(int pin);
void soc_hc595_get_config(hc595_cfg_t *out);
void soc_pcf8574_get_config(pcf8574_cfg_t *out);

bool     soc_hc595_is_enabled(void);
uint32_t soc_hc595_outputs(int *out_bits, bool *out_oe_active);

bool     soc_pcf8574_is_enabled(void);
uint8_t  soc_pcf8574_state(uint8_t *out_latch, uint8_t *out_ext_in, uint8_t *out_addr);

// Returns true once whenever either expander's visible output/input state changed.
bool     soc_gpio_expander_take_dirty(void);
