#!/usr/bin/env bash
set -euo pipefail
M=${MINESPCLONE:?path to Minespclone checkout}; N=$M/nosdk8266; S=${SCROLLER:?path to tft_multi_layer_scroller}/multi_layer_scroller; H=$(cd "$(dirname "$0")" && pwd); O=${OUT:-/tmp/tft_scroller_build}; mkdir -p $O
MHZ=${MAIN_MHZ:-160}
CC=xtensa-lx106-elf-gcc; CXX=xtensa-lx106-elf-g++
PI=/usr/lib/xtensa-lx106-elf/include; PL=/usr/lib/xtensa-lx106-elf/lib
F=(-Os -mlongcalls -mtext-section-literals -ffunction-sections -fdata-sections -fno-builtin -DMAIN_MHZ=$MHZ -DMINESPCLONE_NOSDK=1 -isystem $PI)
$CC "${F[@]}" -std=gnu11 -c $N/nosdk_boot.c -o $O/nosdk_boot.o
$CC -c $N/rom_trampolines.S -o $O/rom_trampolines.o
$CXX "${F[@]}" -std=gnu++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -I$H -I$N/shim -I$S -c $H/main_scroller.cpp -o $O/main.o
$CC -nostdlib -mlongcalls -Wl,--gc-sections -Wl,-Map=$O/s.map -T $N/ld/rom_addresses.ld -T $N/ld/minespclone_nosdk.ld $O/nosdk_boot.o $O/rom_trampolines.o $O/main.o -L$PL -Wl,--start-group -lc -lm "$($CC -print-libgcc-file-name)" -Wl,--end-group -o $O/s.elf
xtensa-lx106-elf-size $O/s.elf
ESPTOOL=$(command -v esptool.py || command -v esptool)
"$ESPTOOL" --chip esp8266 elf2image --flash_mode dio --flash_size 4MB -o $O/s- $O/s.elf
python3 - <<PY
a=open("$O/s-0x00000.bin","rb").read(); b=open("$O/s-0x10000.bin","rb").read()
img=bytearray(b"\xff"*0x10000)+b; img[:len(a)]=a
img+=b"\xff"*(4*1024*1024-len(img)); open("$O/flash.bin","wb").write(img); print(len(a),len(b))
PY
