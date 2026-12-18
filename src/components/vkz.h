// VKZ1 waveform compression (see tools/vkz/README.md). Not thread-safe.
#pragma once
#include <stddef.h>
#include <stdint.h>

extern size_t vkz_chunk_frames; extern int vkz_chunk_indep;   // chunking experiment (0 = off)
extern int vkz_tune_rep, vkz_tune_lz, vkz_tune_gap;   // encoder heuristics

// raw = bit-packed --gpio-raw layout (nch bytes per 8-sample block). ids: one byte per channel or NULL (0..N-1).
// Returns malloc'd VKZ1 file bytes, or NULL.
uint8_t *vkz_encode_raw(const uint8_t *raw, size_t raw_len, int nch, uint32_t rate_hz,
                        const uint8_t *ids, size_t *out_len);
// Returns malloc'd bit-packed raw bytes (frames padded to a multiple of 8), or NULL on corrupt input.
uint8_t *vkz_decode_raw(const uint8_t *vkz, size_t len, size_t *out_len, int *nch, uint32_t *rate_hz);
