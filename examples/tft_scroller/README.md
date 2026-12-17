# TFT multi-layer scroller (`nosdk8266`, ILI9341 320x240)

Prebuilt image of [tft_multi_layer_scroller](https://github.com/Kouzerumatsukite/tft_multi_layer_scroller) (4-layer parallax tile renderer, Arduino sketch for TFT_eSPI + ILI9341). The sketch is unmodified. Instead of the Arduino core it is built on the bare-metal [Minespclone `nosdk8266`](https://github.com/Kouzerumatsukite/Minespclone/tree/main/nosdk8266) toolchain with `TFT_eSPI.h` here, a minimal ILI9341 replacement (not the real library) on HSPI. About 300 KB, 160 MHz.

## Wiring
`SCK=GPIO14`, `MOSI=GPIO13`, `DC=GPIO5`, `CS=GPIO15`, ILI9341 320x240 (`setRotation(1)`).

## Run
```bash
./build/esp8266emu-gui --flash examples/tft_scroller/tft_scroller_nosdk.bin --flash-size 4194304 \
  --tft-controller ili9341 --st7735-size 320x240 --st7735-dc 5 --st7735-cs 15 --gui --gui-mode tft --speed 1 --quiet
```
Headless screenshot: replace `--gui ...` with `--speed 0 --max-seconds 10 --quiet --st7735-out out.ppm` (keep stdin open, e.g. `(sleep 60) | ...`). Serial debug commands (see the sketch README, e.g. `0001\n`) go through the UART console.

## Known emulator limitations
- The TFT model ignores MADCTL MV/MX/MY, so a real 240x320 panel with rotation 1 does not rotate. Configure `--st7735-size 320x240` as above instead.
- Boot logs one harmless unimplemented ROM entry (`0x400072d8`).

## Rebuild
```bash
sudo apt-get install gcc-xtensa-lx106 picolibc-xtensa-lx106-elf binutils-xtensa-lx106; pip install esptool
MINESPCLONE=/path/to/Minespclone SCROLLER=/path/to/tft_multi_layer_scroller bash examples/tft_scroller/build.sh
```
`build.sh` writes the joined 4 MB `flash.bin` to `$OUT` (default `/tmp/tft_scroller_build`); the prebuilt file is that image with trailing 0xFF trimmed.
