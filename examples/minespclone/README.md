# Minespclone Example Firmware (`nonos8266`)

Prebuilt [Minespclone](https://github.com/Kouzerumatsukite/Minespclone) V64p firmware (Minespclone commit 799902e) (`nonos8266` SDK target) ready to boot in `esp8266-emulator` with zero extra setup.

## Default Wiring & Controls
- **ST7735 128×128 TFT**: HSPI (`DC=GPIO5`, `CS=GPIO4`, `MOSI=GPIO13`, `SCK=GPIO14`)
- **SSD1306 128×64 OLED**: I2C (`SDA=GPIO2`, `SCL=GPIO12`, `0x3C`)
- **Serial Remote**: Minespclone `$K` / `$L` / `$A` / `$B` keyboard & pointer-lock mouse protocol

## Launch
- **Local Web UI**: Click **Load Example: Minespclone** in the header or Board drop area (`python3 gui/server.py`).
- **Native SDL2 GUI**:
  ```bash
  ./build/esp8266emu-gui --lax-non32 --flash examples/minespclone/minespclone_nonos.bin --flash-size 4194304 --st7735-size 128x128 --st7735-dc 5 --st7735-cs 4 --ssd1306-sda 2 --ssd1306-scl 12 --gui --speed 1 --quiet
  ```


> **Needs `--lax-non32`.** This V64p `nonos8266` build byte-reads flash (no LoadStoreError handler), which real silicon faults on (`Fatal exception (3)`). The emulator now faults too by default; `--lax-non32` (or `python3 gui/server.py --lax-non32`) skips that. The WASM page does not have the option yet.
