// ST7789 panel model for the GeekMagic devices.
//
// The real panel is wired to HSPI (MOSI/SCLK), with CS tied low and a single
// DC line (GPIO0 on the SmallTV / HelloCubic). This model consumes the byte
// stream produced by the HSPI controller (soc.c) and keeps a 240x320 RGB565
// frame memory, so a firmware screenshot can be saved without hardware.
#pragma once
#include <stdint.h>
#include <stddef.h>

#define ST7789_GLASS_W 240
#define ST7789_GLASS_H 240
#define ST7789_RAM_W   240
#define ST7789_RAM_H   320

// Reset the controller model (power-on state).
void st7789_reset(void);

// One HSPI transaction: `bytes` were shifted out while DC was `dc` (0 = command, 1 = data).
void st7789_spi(const uint8_t *bytes, size_t n, int dc);

// Save the visible 240x240 area as P6 PPM. Returns 0 on success.
int st7789_save_ppm(const char *path);

// Overwrite `path` at most once per `period_ms` of emulated time (0 = 100 ms).
void st7789_set_output(const char *path, uint32_t period_ms);

// Called by the SoC model after every transaction with the emulated clock.
void st7789_tick(uint64_t now_us);
typedef void (*st7789_frame_callback_t)(uint64_t now_us, uint32_t frames);
void st7789_set_frame_callback(st7789_frame_callback_t callback);

int st7789_dirty(void);
void st7789_clear_dirty(void);
uint32_t st7789_frames(void);

// Raw frame memory access for tests: physical RGB565, top-left origin, 240x320.
uint16_t st7789_ram(int x, int y);

// Panel behaviour switches (all default to the GeekMagic hardware).
void st7789_set_ips(int ips);        // IPS glass inverts unless INVON was sent (default: 1)
// Backlight pin (active low), called on every change of the BL GPIO. The model
// ignores the instantaneous level for screenshots and treats a pulse within
// 20 ms as "lit", because the stock firmwares PWM this pin.
void st7789_backlight_pin(int low, uint64_t now_us);
void st7789_set_backlight(int on);   // manual override for tests (default: pin-based)
// Glass bonding of the module: mirror the stored image on the way out
// (default: x, as on the GeekMagic panels; the firmware then uses rotation 4).
void st7789_set_mirror(int x, int y);

// Copy the visible 240x240 RGB565 image (after mirroring, inversion, backlight).
int st7789_visible(uint16_t *out);
