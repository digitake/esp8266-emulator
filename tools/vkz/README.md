# VKZ1 prototype (waveform compression)

Prototype encoder/decoder for the user-designed VKZ1 format. Not wired into the
emulator. Input is the bit-packed `--gpio-raw` file (N bytes per 8-sample block).

    cc -O2 -Isrc -o vkz tools/vkz/vkz.c src/components/vkz.c src/components/vkz_vcd.c -lm
    vkz enc -n 6 -r 10000000 -i 6,7,8,9,10,11 capture.bin capture.vkz
    vkz dec capture.vkz restored.bin      # cmp capture.bin restored.bin
    vkz tovcd capture.vkz capture.vcd     # VKZ1 -> VCD
    vkz fromvcd [-r HZ] capture.vcd capture.vkz   # VCD -> VKZ1 (rate from timestamps if omitted)

`--chunk N` (enc/fromvcd) encodes N frames at a time; `--indep` (enc only, experiment) resets state per chunk.
Browser build: `make wasm` writes `build/site/vkz.js` + `vkz_api.js` (see gui/vkz_api.js for the API).

Encoder tuning: `--win N` = fallback decision window in frames (default 256, 0 = never pack), `--rep N` / `--lz N` = minimum length for slot reuse / explicit LZ,
`--gap N` = prefer reuse unless explicit LZ is more than N longer.
Slot count: `-DREPS=n` at compile time (default 32).

## Interpretation (guesses where the spec was open)

- Header: `VKZ1`, u32 LE sample rate, byte 8 = channel count (0 = 256), then one
  1-byte ID per channel.
- Symbol = one absolute frame (all channels at one tick), LSB-first in ceil(N/8) bytes.
  (An XOR-delta variant was tried: only ~1% smaller, dropped.)
- LRU = one move-to-front list of 16 symbols; "LRU k" = indices 0..k-1. Initial
  list: symbols 0..15. RAW and LRU symbols move to front; LZ-copied symbols don't.
- `10xxxxxx`: xxxxxx+1 literal symbols (1..63), inserted at the LRU front.
- `10111111` + (B-1) + B*N bytes: bit-packed fallback, B (1..256) blocks of 8 frames in the
  `--gpio-raw` layout (one byte per channel per 8 frames, LSB first); doesn't touch the LRU/slots.
  The encoder picks it per 256-frame window when it is smaller than LRU/LZ/RAW (random data:
  ~0.1% over raw instead of up to 2.3x).
- `11xxxxxx`: xxxxxx+1 packed LRU bytes follow (1..64), each yielding 1..6 symbols.
- `01LLLLLL DDDDDDDD`: copy L+2 symbols (2..65) from D+1 (1..256) symbols back,
  overlap allowed.
- Slot LRU: last 32 distinct (length, distance) pairs used by any LZ / reuse op;
  slot 0 = most recent. Used slot moves to front.
- `0000xxxx`: repeat the slot 0 match xxxx+1 times (1..16).
- `0001xxxx` + VLQ: repeat slot 0 match 17 + (v<<4 | xxxx) times, v = LEB128 (7 bits
  per byte, LSB first, high bit = more) read from the following bytes.
- `001xxxxx`: reuse slot x (0..31) once; it moves to front.
- Stream ends at end of file; the decoder emits whole frames, the raw writer pads
  the final 8-sample block with zeros.

The codec lives in `src/components/vkz.{c,h}`; the emulator writes it with
`--gpio-vkz FILE` (channel ID = export channel number: GPIO0-16, 17-48 74HC595 Q0-31,
49 HC595 OE, 50-57 PCF8574 P0-7). `--gpio-pins used` drops channels that never changed.
