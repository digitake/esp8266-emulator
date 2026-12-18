// Streaming GPIO / logic-analyzer file exporter (IEEE 1364 VCD, CSV, and bit-packed raw binary samples)
// with pin filtering, optional fixed sample-rate resampling, and virtual GPIO expander channels (74HC595 + PCF8574).
// Zero overhead when inactive (single inline flag check).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define GPIO_EXPORT_ALL_PINS 0x1FFFFu  // GPIO0..GPIO16 (17 pins)

extern bool     g_gpio_export_active;
extern uint32_t g_gpio_pin_mask;
extern bool     g_gpio_used_only;   // --gpio-pins used: raw/VKZ drop channels that never changed

static inline bool gpio_export_active(void)
{
    return __builtin_expect(g_gpio_export_active, 0);
}

// Parse a comma-separated list of pins / ranges ("2,4,5", "12-15", "0,2,12-15", "all")
// into a 17-bit mask (bits 0..16). Returns true on valid syntax (at least one pin).
bool gpio_parse_pin_mask(const char *spec, uint32_t *out_mask);

// Parse a sample rate string ("1000000", "250k", "1M", "10MHz", "0" for edge-triggered)
// into Hz (0..160000000). Returns true on valid syntax.
bool gpio_parse_rate(const char *spec, uint64_t *out_hz);

// Optional: also write the raw capture as a VKZ1 file at close (call before gpio_export_open). NULL = off.
void gpio_export_set_vkz(const char *path, size_t chunk_frames);   // chunk_frames 0 = encode the whole capture at exit

// Optional: configure virtual GPIO expander channels to include in VCD / CSV / raw exports.
// Call before gpio_export_open(). hc595_bits: 0 (disabled) or 8/16/24/32.
void gpio_export_set_ext(int hc595_bits, uint32_t hc595_init, bool hc595_oe,
                         bool pcf8574_en, uint8_t pcf8574_init);

// Open optional VCD, CSV, and/or raw binary sample export files for pin_mask (GPIO0..16) + any configured expanders.
// rate_hz == 0: edge-triggered for VCD/CSV (if raw_path is set, defaults raw rate to 1 MHz).
// rate_hz >  0: uniform sampling at rate_hz for raw, and quantized/downsampled for VCD/CSV.
// Raw format: 1 byte per 8 samples per active channel (LSB-first, zero wasted bits), interleaved per 8-sample block.
// init_levels holds initial bit levels for GPIO0..16.
// Returns true on success (or if all paths are NULL).
bool gpio_export_open(const char *vcd_path, const char *csv_path, const char *raw_path,
                      uint32_t pin_mask, uint64_t rate_hz, uint32_t init_levels);

// Stream a single native pin edge (tick at 160 MHz, pin 0..16, level 0|1, mode char).
void gpio_export_edge(uint64_t tick, int pin, int level, char mode);

// Stream virtual GPIO expander state updates (tick at 160 MHz).
void gpio_export_hc595(uint64_t tick, uint32_t outputs, bool oe_active);
void gpio_export_pcf8574(uint64_t tick, uint8_t pins);

// Finalize VCD end timestamp / remaining raw samples, flush, and close any open export files.
void gpio_export_close(uint64_t end_tick);
