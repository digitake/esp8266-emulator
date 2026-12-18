# VKZ waveform compression (VKZ2 container; VKZ1 files still decode)

Lossless compressor for the emulator's bit-packed `--gpio-raw` captures (N bytes per 8-sample block). The codec is
`src/components/vkz.{c,h}`; VKZ <-> VCD conversion is `src/components/vkz_vcd.{c,h}`.

    cc -O2 -Isrc -o vkz tools/vkz/vkz.c src/components/vkz.c src/components/vkz_vcd.c -lm
    vkz enc -n 6 -r 10000000 -i 6,7,8,9,10,11 capture.bin capture.vkz
    vkz dec capture.vkz restored.bin              # cmp capture.bin restored.bin
    vkz tovcd capture.vkz capture.vcd             # VKZ -> VCD
    vkz fromvcd [-r HZ] capture.vcd capture.vkz   # VCD -> VKZ (rate from timestamps if omitted)

Options (`enc`, `fromvcd`): `--layout interleave|8|16|32|64|128|256` (default 8), `--chunk N` frames per independent
chunk (default 65536, 0 = one chunk). Encoder tuning (`enc`): `--win N` fallback decision window in frames (default 256,
0 = never use packed blocks), `--rep N` / `--lz N` minimum length for slot reuse / explicit LZ, `--gap N` prefer reuse
unless explicit LZ is more than N longer. Slot count: `-DREPS=n` at compile time (default 32).

The emulator writes it with `--gpio-vkz FILE` (`--gpio-vkz-chunk`, `--gpio-vkz-layout`); channel ID = export channel
number (GPIO0-16, 17-48 HC595 Q0-31, 49 HC595 OE, 50-57 PCF8574 P0-7). `--gpio-pins used` drops channels that never
changed. Browser build: `make wasm` writes `build/site/vkz.js` + `vkz_api.js` (API in `gui/vkz_api.js`).

## Container (VKZ2)

    0-3    "VKZ2"
    4-7    sample rate, u32 LE
    8      channel count (0 = 256)
    9      layout: 0 = interleaved frames; n >= 1 = per-channel, symbol = 8 << (n-1) samples of ONE channel (1 = 8 ... 6 = 256)
    10     chunk size hint: 2^k frames (0 = whole capture in one chunk); informational
    11     flags: bit 0 = chunks reset (1: every chunk starts with fresh LRU, slots and LZ window; 0: all of that carries over
           from the previous chunk, so chunks must be decoded in order)
           bit 1 = every chunk is followed by a CRC32 (IEEE, u32 LE, not counted in the payload length) of its decoded raw bytes
                   (nblocks*N bytes in the --gpio-raw layout); a mismatch makes the decoder fail
           bit 2 = initial levels present: ceil(N/8) bytes after the channel IDs, bit c = level of channel c before sample 0
           bit 3 = extension block present: varint length, then TLVs (type u8, varint length, data); type 1 = UTF-8 note;
                   decoders skip unknown types
           bits 4-7 reserved, 0 (decoders reject them)
    12..   one byte channel ID per channel, then (flag-selected) initial levels, then extension block
    then chunks: varint(frames) varint(payload bytes) payload        (varint = LEB128, 7 bits per byte, LSB first)

With flag bit 0 set (the default) every chunk is coded independently (fresh LRU, slots and window): a decoder can start at any chunk and a damaged chunk
does not affect the others. With it clear the state carries over (`--no-reset`, `--gpio-vkz-noreset`): slightly smaller, but decode must run from the start. `VKZ1` files (9-byte header, one interleaved payload to end of file) are still read.

Symbols: interleaved = one frame (all channels at one tick, LSB-first in ceil(N/8) bytes). Per-channel = W consecutive
samples of one channel (W/8 bytes in `--gpio-raw` byte order), channel 0's whole chunk first, then channel 1, and so on.
The last symbol of a channel is zero-padded; the chunk's frame count says how many frames are real.

## Payload (the stream inside a chunk)

Bytes are laid end to end; the top bits of each record's first byte pick its type.

- `10xxxxxx`: xxxxxx+1 literal symbols (1..63; xxxxxx = 63 is the packed-block opcode below), inserted at the LRU front.
- `10111111` + (B-1) + B*S bytes (S = symbol bits): bit-packed fallback, B (1..256) blocks of 8 symbols in the
  `--gpio-raw` layout; doesn't touch the LRU/slots. The encoder picks it per 256-symbol window when it is smaller
  than LRU/LZ/RAW (random data costs ~0.1% over raw instead of up to 2.3x).
- `11xxxxxx`: xxxxxx+1 packed LRU bytes follow (1..64), each yielding 1..6 symbols. LRU = one move-to-front list of 16
  symbols (initial 0..15); byte layouts `0000AAAA` 1x16, `0001ABCD` 4x2, `001ABCDE` 5x2, `01ABCDEF` 6x2,
  `10AABBCC` 3x4, `11AAABBB` 2x8. RAW and LRU symbols move to the front; LZ-copied symbols don't.
- `01LLLLLL DDDDDDDD`: copy L+2 symbols (2..65) from D+1 (1..256) symbols back, overlap allowed.
- Slot LRU: last 32 distinct (length, distance) pairs used by any LZ / reuse op; slot 0 = most recent; a used slot
  moves to the front.
- `0000xxxx`: repeat the slot 0 match xxxx+1 times (1..16).
- `0001xxxx` + VLQ: repeat the slot 0 match 17 + (v<<4 | xxxx) times, v = LEB128 from the following bytes.
- `001xxxxx`: reuse slot x (0..31) once.

## Measured (Minespclone `--icache-spi`, GPIO6-11, 0.3 s at 10 MHz, 2,252,850 B raw)

Default settings: 71,125 B. One chunk: 69,935 B. gzip -9 of the raw file: 81,379 B; xz -9: 52,312 B.
