# Changelog

All changes made in this repository (`kouzerumatsukite/esp-emu-gui`) compared with the
original project, [`digitake/esp8266-emulator`](https://github.com/digitake/esp8266-emulator).

- **Baseline:** upstream commit `c4c840d` ("Docs: plan for ten devices at once with a 3D view",
  2026-10-23T23:21:20Z). Everything below is on top of that commit.
- **Timestamps** are UTC, taken from git commit dates and GitHub PR merge times. Git stores some
  of the early commits in UTC+8; they are converted here.
- Newest first within each section. PRs are in `kouzerumatsukite/esp-emu-gui`.

## Summary

| # | Change | Merged (UTC) |
|---|--------|--------------|
| – | Direct commits: SDL2 GUI, debugger, extended web UI, Windows startup | 2026-12-17 03:03 to 04:42 |
| 1 | WASM build, Pages deploy, Minespclone example, INITIAL_MEMORY fix | 2026-12-17 12:33 |
| 2 | ESP32 (esp-emu), virtual modules, modular SPI TFT, ST7735 BGR default | 2026-12-17 15:11 |
| 3 | Web UI: merged Live/Record Signals view | 2026-12-17 15:49 |
| 4 | ROM `_UserExceptionVector` | 2026-12-17 15:55 |
| 5 | Flash instruction cache | 2026-12-17 22:27 |
| 9 | HSPI full master | 2026-12-17 22:56 |
| 6 | SPI0 flash chip model | 2026-12-17 22:57 |
| 7 | Sigma-delta modulator | 2026-12-17 22:58 |
| 8 | I2S and SLC DMA | 2026-12-17 23:07 |
| 10 | UART timing, FIFOs, errors, flow control, autobaud | 2026-12-17 23:11 |
| 11 | RTC block, deep sleep and timer wake | 2026-12-17 23:03 |
| 17 | Split `soc.c` into per-peripheral components (refactor) | 2026-12-17 23:24 |
| 16 | Flasher: load booted ROM in WASM/Pages build | 2026-12-17 23:20 |
| 13 | Example firmware updated to Minespclone V64p | 2026-12-17 23:17 |
| 14 | AGENTS.md toolchain section, web flasher | 2026-12-17 23:18 |
| 12 | CHANGELOG.md and README screenshot showcase | 2026-12-17 23:18 |

## Peripheral and emulator-core changes

### PR #11: RTC block, deep sleep and timer wake (merged 2026-12-17T23:03:34Z)
Branch `claude/project-thread-f40yh5`, opened 2026-12-17T22:44:36Z.
- Replaces the fake RTC counter and wake-status stub with an emulation of the RTC block
  (`0x60000700`): free-running ~150 kHz `RTC_COUNTER`, `RTC_CALIB_VALUE`, `SLP_VAL` match
  with `INT_ST`/`INT_ENA`/`INT_CLR` and IRQ 3.
- Deep sleep: RAM and peripherals are lost, RTC memory and registers survive; wake at `SLP_VAL`
  reboots with reset reason 2. `deepSleep(0)` or `--gpio16-rst off` sleeps until a reset.
  New `{"t":"sleep",...}` event. Modem/light sleep stays a no-op.
- New `tests/rtc.c`.

### PR #10: UART timing, FIFOs, errors, flow control, autobaud (merged 2026-12-17T23:11:05Z)
Branch `claude/project-thread-ty577d`, opened 2026-12-17T22:41:26Z.
- 128-byte TX/RX FIFOs with frame-accurate timing, threshold/timeout/overflow interrupts.
- Parity, frame, break and baud-mismatch errors; loopback (TXD-RXD, RTS-CTS, DTR-DSR);
  line inversion; `TXD_BRK`; CTS/RTS flow control; autobaud measurement.
- New stdin commands `rxe`, `uartbrk`, `uartline`, `uartcts`, `uartdsr`; API additions in `emu.h`.

### PR #8: I2S and SLC DMA (merged 2026-12-17T23:07:49Z)
Branch `claude/project-thread-fy3b6g`, opened 2026-12-17T22:37:57Z.
- New `src/components/i2s_slc.c`: I2S (`0x60000E00`) with 128-word FIFOs, timing from
  `CLKM_DIV`/`BCK_DIV`/`BITS_MOD`, FIFO interrupts; SLC DMA (`0x60000B00`) RX/TX descriptor chains
  with owner/eof write-back and error interrupts.
- `--i2s-out FILE` / `--i2s-in FILE` CLI options; `i2s_tx_sink` / `i2s_rx_source` taps.
- New `tests/i2s_slc.c`.

### PR #7: Sigma-delta modulator (merged 2026-12-17T22:58:49Z)
Commits 52af93f (22:35:40Z), merge-of-main 92179d2 (22:58:27Z).
- Emulates the ESP8266 sigma-delta modulator in `soc.c`; wired into the SDL GUI and web UI
  (`gui_sdl.c`, `gui/index.html`, `main.c`, `emu.h`); tests added in `tests/peripherals.c`.

### PR #6: SPI0 flash chip model (merged 2026-12-17T22:57:19Z)
Commit be43651 (2026-12-17T22:35:37Z).
- New `src/components/spi_flash_chip.[ch]`: command set, status/QE/WEL bits, QIO/QOUT/DIO/DOUT
  read modes, USR command path; `soc.c`/`rom.c` use it. New `tests/spiflash.c`.

### PR #9: HSPI full master (merged 2026-12-17T22:56:19Z)
Commit c58f183 (2026-12-17T22:38:03Z).
- HSPI master emulation: MISO, `DOUTDIN` duplex, address/dummy phases, dual/quad modes and
  clock timing. 72 new test lines in `tests/peripherals.c`.

### PR #5: Flash instruction cache (merged 2026-12-17T22:27:36Z)
Commit 8ce0b02 (2026-12-17T22:25:37Z).
- Emulates the flash instruction cache (`soc.c`, `cpu.c`, `rom.c`, `emu.h`, `main.c`);
  new `tests/icache.c`; docs (`ARCHITECTURE.md`, `STATUS.md`, `USER-MANUAL.md`, `README.md`, `AGENTS.md`) updated.

### PR #4: ROM `_UserExceptionVector` (merged 2026-12-17T15:55:09Z)
Commit 6444c36 (2026-12-17T15:53:24Z).
- `src/rom.c`: implements `_UserExceptionVector` (`0x40000050`) so bare-metal interrupt
  handlers work.

## Refactor

### PR #17: Split `soc.c` into per-peripheral components (merged 2026-12-17T23:24:33Z)
Commits 95ff684, f0e525c (2026-12-17T23:22:11Z).
- `src/soc.c` (about 2,770 to 360 lines) keeps the memory map, `peri_read`/`peri_write` dispatch, scheduler and reset.
  Each peripheral now lives in `src/components/`: `uart`, `gpio`, `rtc`, `timers`, `watchdog`, `spi0_flash`, `hspi`,
  `ssd1306`, `png_writer`, `dport_mac`, `icache`, `buzzer`, `logic_analyzer`. Shared arrays in `src/soc_internal.h`.
- No behaviour change: Minespclone framebuffer, `--report` and UART log are byte-identical to the previous main.

## Examples and tooling

### PR #16: Flasher loads the booted ROM in the WASM/Pages build (merged 2026-12-17T23:20:53Z)
Commit e982a5b (2026-12-17T23:19:35Z).
- In WASM mode `gui/index.html` stores the booted .bin in IndexedDB; `gui/flasher.html` offers it as "Load ROM from emulator" when no local server ROM exists.

### PR #14: AGENTS.md toolchain section and web flasher (merged 2026-12-17T23:18:15Z)
Commit f506c5b (2026-12-17T23:17:52Z).
- `AGENTS.md`: toolchain hints section.
- New `gui/flasher.html` web flasher with "Load ROM from emulator"; linked from `gui/index.html`,
  served by `gui/server.py`; Makefile adjusted.

### PR #13: Example firmware updated to Minespclone V64p (merged 2026-12-17T23:17:45Z)
Commit 91fe59d (2026-12-17T23:12:10Z).
- `examples/minespclone/minespclone_nonos.bin` replaced (Minespclone build 799902e, 678,432 to 444,708 bytes).

### PR #12: Documentation (merged 2026-12-17T23:18:33Z)
- This `CHANGELOG.md`, and a README Screenshot Showcase plus peripheral summary with images in `docs/images/showcase/`.

## Web UI and platform changes

### PR #3: Merged Live/Record Signals view (merged 2026-12-17T15:49:09Z)
Commit 116a4cf (2026-12-17T15:38:36Z).
- `gui/index.html`: the Signals and Logic Analyzer views are merged into one view with Live and
  Record modes. README updated.

### PR #2: ESP32, virtual modules, modular SPI TFT, ST7735 BGR (merged 2026-12-17T15:11:24Z)
Commits d967f37 (2026-12-17T15:03:24Z), 40c9d8c (2026-12-17T15:07:29Z).
- Adds ESP32 support through `esp-emu` (`gui/esp32_worker.js`, `scripts/fetch_esp_emu.sh`).
- Virtual modules in the web UI.
- New modular TFT code `src/components/tft_spi.[ch]`, moved out of `soc.c`.
- ST7735 now defaults to a BGR panel so firmware that sets MADCTL BGR renders correctly.
- Pages workflow and Makefile adjusted.

### PR #1: WASM build, Pages deploy, Minespclone (merged 2026-12-17T12:33:53Z)
Commits c92cdc2 (2026-12-17T12:29:45Z), 1b6c361 (2026-12-17T12:31:10Z).
- WASM build of the emulator, `gui/wasm_worker.js`, `.github/workflows/wasm-pages.yml`
  (GitHub Pages deploy), Makefile targets, `gui/server.py` changes.
- Adds `examples/minespclone/` firmware image and README.
- Fixes WASM `INITIAL_MEMORY` page alignment.

## Direct commits to `main` (before PRs)

- **946c5d2, 2026-12-17T04:42:44Z: Enable native Windows GUI startup.** SDL GUI and web
  dashboard start without a firmware image; firmware browsing and path entry in the native GUI;
  native Windows emulator detection in `gui/server.py` and `run-gui.ps1`; GUI keeps running
  when stdin closes.
- **60c5d5a, 2026-12-17T04:35:55Z: Add extended ESP8266 GUI and peripheral support.** ST7735 and
  SSD1306 displays, buzzer and pushbutton, serial keyboard and mouse input, 8-channel logic
  analyzer in the web UI; board and serial-console tabs in the SDL2 debugger; docs
  (`AGENTS.md`, README sections, screenshots in `docs/images/`).
- **9618ede, 2026-12-17T03:03:14Z: Add SDL2 GUI and ESP8266 debugging tools.** New
  `src/gui_sdl.c` (interactive TFT/OLED, firmware controls, debugger with breakpoints, memory
  inspection, profiling, logic analysis), large `main.c`/`soc.c` extensions, virtual buzzer and
  input modules, `build-win.bat`, Makefile updates.
