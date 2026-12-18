// VKZ waveform compression (VKZ2 container; VKZ1 files still decode). See tools/vkz/README.md. Not thread-safe.
#pragma once
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

extern size_t vkz_chunk_frames;   // frames per independent chunk (default 65536; 0 = whole capture as one chunk)
extern int vkz_reset;             // 1 (default) = every chunk starts with fresh LRU/slots/window (header flag bit 0); 0 = state carries across chunks
extern int vkz_crc;               // 1 (default) = CRC32 after every chunk, over the chunk's decoded raw bytes (header flag bit 1)
extern const uint8_t *vkz_init_levels;          // encoder: NULL, or ceil(N/8) bytes = channel levels before the first sample (flag bit 2)
extern const uint8_t *vkz_ext; extern size_t vkz_ext_len;   // encoder: header extension TLVs (type u8, varint len, data), flag bit 3
// decoder results of the last vkz_decode_raw call:
extern uint8_t vkz_dec_init[32]; extern int vkz_dec_has_init;
extern uint8_t *vkz_dec_ext; extern size_t vkz_dec_ext_len;   // owned by the library, valid until the next decode
extern int vkz_dec_crc_ok;        // 0 = decode failed because a chunk CRC did not match
extern int vkz_layout;            // 0 = interleaved frames; 8/16/32/64/128/256 = per-channel, symbol = that many samples of one channel (default 8)
extern int vkz_tune_win;   // frames per bit-packed-fallback window (0 = off)
extern int vkz_tune_rep, vkz_tune_lz, vkz_tune_gap;   // encoder heuristics

// raw = bit-packed --gpio-raw layout (nch bytes per 8-sample block). ids: one byte per channel or NULL (0..N-1).
// Returns malloc'd VKZ1 file bytes, or NULL.
uint8_t *vkz_encode_raw(const uint8_t *raw, size_t raw_len, int nch, uint32_t rate_hz,
                        const uint8_t *ids, size_t *out_len);
// Returns malloc'd bit-packed raw bytes (frames padded to a multiple of 8), or NULL on corrupt input.
// nch / rate_hz / ids_out (256 bytes) are optional.
uint8_t *vkz_decode_raw(const uint8_t *vkz, size_t len, size_t *out_len, int *nch, uint32_t *rate_hz, uint8_t *ids_out);

// Streaming encoder: raw blocks are collected into chunks of chunk_frames (0 = 65536), each coded independently
// (fresh LRU/slots/window) with the current vkz_layout, and written as soon as it is full.
// Only one stream (or vkz_encode_raw call) may be active at a time.
typedef struct vkz_stream vkz_stream_t;
vkz_stream_t *vkz_stream_open(FILE *fp, int nch, uint32_t rate_hz, const uint8_t *ids, size_t chunk_frames);
int vkz_stream_push(vkz_stream_t *z, const uint8_t *raw_blocks, size_t nblocks);   // nblocks * nch bytes
int vkz_stream_close(vkz_stream_t *z, size_t *bytes_written);                      // flush + free; 0 ok
