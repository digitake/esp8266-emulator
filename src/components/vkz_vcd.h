// VKZ1 <-> VCD conversion (same code runs in the CLI tool and, built to WASM, in the web UI).
// Channel IDs follow gpio_export: 0-16 GPIO, 17-48 HC595_Q0-31, 49 HC595_OE, 50-57 PCF_P0-7;
// VCD signals with other names get IDs from 64 up.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Returns malloc'd VCD text (1 ns timescale, value changes only), or NULL.
char *vkz_to_vcd(const uint8_t *vkz, size_t len, size_t *out_len);

// Parse a VCD (1-bit signals only; x/z read as 0) and encode it. rate_hz == 0: derive from the GCD of the
// timestamps. Returns malloc'd VKZ1 bytes, or NULL with a message in err.
uint8_t *vcd_to_vkz(const char *vcd, size_t len, uint32_t rate_hz, size_t *out_len, char *err, size_t err_len);

const char *vkz_channel_name(int id, char buf[24]);
