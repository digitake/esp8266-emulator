#!/usr/bin/env bash
# Build the hardware test images into $OUT (default ./out): hwtest<N>.bin = ready-to-flash image at 0x00000 (flash it with
# `esptool.py write_flash 0x0 hwtestN.bin`). Needs gcc-xtensa-lx106 + binutils-xtensa-lx106 + esptool.
set -euo pipefail
cd "$(dirname "$0")"
MHZ="${MHZ:-80}"
OUT="${OUT:-$PWD/out$([ "$MHZ" = 80 ] || echo "-$MHZ")}"; mkdir -p "$OUT"
CC=xtensa-lx106-elf-gcc
cat > "$OUT/rom.ld" <<'LD'
PROVIDE ( rom_i2c_writeReg = 0x400072d8 );
PROVIDE ( Cache_Read_Enable = 0x40004678 );
PROVIDE ( rom_i2c_writeReg_Mask = 0x4000730c );
PROVIDE ( software_reset = 0x4000264c );
LD
for t in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17; do
  $CC -Os -mlongcalls -mtext-section-literals -ffreestanding -fno-builtin -nostdlib -Wall -DTEST=$t -DMHZ=$MHZ \
      -Wl,--gc-sections -T "$OUT/rom.ld" -T hwtest.ld hwtest.c -o "$OUT/hwtest$t.elf"
  esptool.py --chip esp8266 elf2image --flash_mode dio --flash_freq 40m --flash_size 4MB -o "$OUT/hw$t-" "$OUT/hwtest$t.elf" >/dev/null
  # join the 0x00000 image and the 0x10000 irom image (if any) into one flash file
  python3 - "$OUT" $t <<'PY'
import sys,os
o,t=sys.argv[1],sys.argv[2]
a=open(f"{o}/hw{t}-0x00000.bin","rb").read()
p=f"{o}/hw{t}-0x10000.bin"
b=open(p,"rb").read() if os.path.exists(p) else b""
img=a+(b"\xff"*(0x10000-len(a))+b if b else b"")
open(f"{o}/hwtest{t}.bin","wb").write(img)
print(f"hwtest{t}.bin {len(img)} bytes")
PY
done
