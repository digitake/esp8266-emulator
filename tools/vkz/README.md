# VKZ1 prototype (waveform compression)

Prototype encoder/decoder for the user-designed VKZ1 format. Not wired into the
emulator. Input is the bit-packed `--gpio-raw` file (N bytes per 8-sample block).

    cc -O2 -o vkz vkz.c
    vkz enc -n 6 -r 10000000 -i 6,7,8,9,10,11 capture.bin capture.vkz
    vkz dec capture.vkz restored.bin      # cmp capture.bin restored.bin

Encoder tuning: `--rep N` / `--lz N` = minimum length for slot reuse / explicit LZ,
`--gap N` = prefer reuse unless explicit LZ is more than N longer,
`--s N` = minimum length for a short-match-stream entry, `--g2 N` = prefer explicit LZ if longer by more than N.

## Interpretation (guesses where the spec was open)

- Header: `VKZ1`, u32 LE sample rate, byte 8 = channel count (0 = 256), then one
  1-byte ID per channel.
- Symbol = XOR of one frame with the previous frame (first frame vs zeros), i.e. which
  channels changed at that tick, LSB-first in ceil(N/8) bytes. Decoder prefix-XORs back.
- LRU = one move-to-front list of 16 symbols; "LRU k" = indices 0..k-1. Initial
  list: symbols 0..15. RAW and LRU symbols move to front; LZ-copied symbols don't.
- `10xxxxxx`: xxxxxx+1 literal symbols (1..64), inserted at the LRU front.
- `11xxxxxx`: xxxxxx+1 packed LRU bytes follow (1..64), each yielding 1..6 symbols.
- `01LLLLLL DDDDDDDD`: copy L+2 symbols (2..65) from D+1 (1..256) symbols back,
  overlap allowed.
- `0000XXXX`: reuse slot X of an LRU of the last 16 distinct (length, distance) pairs
  used by any LZ op; copies that whole earlier match. Used slot moves to front.
- `0010nnnn`: LZ match stream, 2*(n+1) one-byte matches follow, each `LLLLDDDD` =
  copy L+2 (2..17) symbols from D+1 (1..16) back. Pairs enter the slot LRU.
  An odd leftover match is written as a normal `01` LZ op.
- (`0001xxxx`, `0011xxxx` unused.) The previous 64-slot `00XXXXXX` variant is in git
  history (commit "00XXXXXX reuses one of last 64").
- Stream ends at end of file; the decoder emits whole frames, the raw writer pads
  the final 8-sample block with zeros.
