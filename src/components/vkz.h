// VKZ1 waveform compression (see tools/vkz/README.md). Not thread-safe.
#pragma once
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

extern size_t vkz_chunk_frames; extern int vkz_chunk_indep;   // chunking experiment (0 = off)
extern int vkz_tune_win;   // frames per bit-packed-fallback window (0 = off)
extern int vkz_tune_rep, vkz_tune_lz, vkz_tune_gap;   // encoder heuristics

// raw = bit-packed --gpio-raw layout (nch bytes per 8-sample block). ids: one byte per channel or NULL (0..N-1).
// Returns malloc'd VKZ1 file bytes, or NULL.
uint8_t *vkz_encode_raw(const uint8_t *raw, size_t raw_len, int nch, uint32_t rate_hz,
                        const uint8_t *ids, size_t *out_len);
// Returns malloc'd bit-packed raw bytes (frames padded to a multiple of 8), or NULL on corrupt input.
uint8_t *vkz_decode_raw(const uint8_t *vkz, size_t len, size_t *out_len, int *nch, uint32_t *rate_hz);

// Streaming encoder: frames are encoded in chunks (default 65536 frames); the LRU, slots and
// 256-frame window carry across chunks, so the output is one ordinary VKZ1 stream.
// Only one stream (or vkz_encode_raw call) may be active at a time.
typedef struct vkz_stream vkz_stream_t;
vkz_stream_t *vkz_stream_open(FILE *fp, int nch, uint32_t rate_hz, const uint8_t *ids, size_t chunk_frames);
int vkz_stream_push(vkz_stream_t *z, const uint8_t *raw_blocks, size_t nblocks);   // nblocks * nch bytes
int vkz_stream_close(vkz_stream_t *z, size_t *bytes_written);                      // flush + free; 0 ok
