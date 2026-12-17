# AGENTS.md — ESP8266 Emulator (Extended Suite)

This guide helps future coding agents work safely and productively on this fork of [`digitake/esp8266-emulator`](https://github.com/digitake/esp8266-emulator) (pinned upstream base commit: `c4c840d59b6081c01cab56c6079fc089243c294d`).

## 1. Repository & File Map

| Path | Responsibility |
| --- | --- |
| `src/emu.h` | Shared structs (`cpu_t`, `emu_t`, `st7735_cfg_t`, `ssd1306_cfg_t`, `buzzer_cfg_t`, `la_sample_t`) and public C APIs across CPU, SoC, displays, buzzers, logic analyzer, console, and debugger. |
| `src/cpu.c` | Xtensa LX106 interpreter, disassembler (`emu_disasm_one`), hardware breakpoints (`emu_dbg_bp_*`), and PC profiler (`emu_prof_*`). |
| `src/soc.c` | Core of the SoC model only: memory map and MMIO loads/stores, the peripheral dispatch (`peri_read`/`peri_write`: which register window belongs to which component), the scheduler (`soc_schedule`/`soc_events`: event order), `soc_reset`/`soc_power_on`, memory peek/poke and the pixel-canvas watcher. Backing arrays and helpers shared with components are declared in `src/soc_internal.h`. |
| `src/components/*.c` | One file per peripheral, each with a small header of what other files may call: `uart` (UART0/1), `gpio` (GPIO, GPIO16, IO_MUX, sigma-delta, pin levels, `soc_pin_state`, `soc_set_input`), `rtc` (RTC timer, deep sleep), `timers` (FRC1/FRC2), `watchdog`, `spi0_flash` (SPI0 controller, `spi_flash_*`), `hspi` (SPI1 master engine, `SPI_FWRITE_DUAL`), `ssd1306` (I2C/SPI/bit-bang OLED), `tft_spi` (ST7735/ST7789/ILI9341), `png_writer`, `dport_mac` (DPORT, eFuse, WDEV, MAC TX completion), `icache` (flash cache), `buzzer` (4-slot mixer), `logic_analyzer` (`soc_la_*`), `i2s_slc`, `spi_flash_chip`. A component owns its state (`static`); it exposes `*_reset()`, `*_read/_write()`, and for timed blocks `*_due()`/`*_event()`, which `soc.c` calls. Add a peripheral by adding a file here, listing it in `COMPONENTS_SRC` (Makefile) and hooking it into the dispatch/schedule/reset in `soc.c`. |
| `src/components/i2s_slc.c` | I2S (`0x60000E00`) and SLC DMA (`0x60000B00`): 128-word FIFOs, word timing from I2SCONF dividers, descriptor chains both ways, shared INUM_SLC interrupt. Taps: `i2s_tx_sink`, `i2s_rx_source`, `--i2s-out/--i2s-in FILE`. Hooked from `peri_read/peri_write/soc_events` in `soc.c`. Pins not routed. |
| `src/main.c` | CLI runner, Win32/POSIX stdin command loop (`handle_command`), JSON event protocol (`emit_pins`, `emit_displays`, `emit_buzzers`, `emit_la_snapshot`), UART0 console ring buffer (`emu_console_*`), and SDL2 host loop (`host_service`). |
| `src/gui_sdl.c` | Native SDL2 desktop GUI (`make gui`): dual ST7735/SSD1306 viewport, audio callback, menubar, multi-buzzer/pushbutton controls, Serial KB & Mouse Capture (`$K/$L/$A/$B`), and 9-tab side panel (`Dis`, `Stk`, `Mem`, `Reg`, `Map`, `Prf`, `LA`, `Board`, `Ser`). |
| `gui/server.py` | Local Python stdlib HTTP/SSE server (`http://127.0.0.1:8266/`), spawning `build/esp8266emu` and bridging `/api/cmd` ↔ stdin and stdout JSON ↔ `/events` SSE. |
| `gui/index.html` | Single-page Local Web UI with ESP-12F board, live ST7735/SSD1306 canvases, Web Audio buzzers, pushbuttons, Serial KB & Pointer-Lock Mouse Capture, 8-Channel Logic Analyzer (with VCD/CSV/RAW browser export), and Serial Console. |
| `Makefile` | Linux/macOS/MSYS2 build (`make`, `make gui`, `make check`). |
| `build-win.bat` | One-click Windows MSYS2 MinGW64 build script (`esp8266emu.exe` + `esp8266emu-gui.exe`). |

## 2. Critical Invariants & Pitfalls

1. **Timebase (`E.tick`)**: `E.tick` runs at 160 MHz (`160 ticks = 1 µs`, `6.25 ns/tick`).
   - Logic Analyzer divider (`soc_la_set_div(div)`, `div ∈ {1, 2, 4, ..., 8192}`) quantizes ticks to `step = 2 * div` ticks → `80 MHz / div` (`80 MHz` down to `9.77 kHz`).
   - Rolling duration eviction (`soc_la_set_cap(max_edges, max_dur_us)`) keeps at least one anchor sample at/before the cutoff so the left edge of the waveform window never drops to an undefined level.
2. **HSPI Dual-Mode (`SPI_FWRITE_DUAL`)**: `src/components/hspi.c` supports 2-bit-per-clock HSPI dual-write (`SPI_FWRITE_DUAL` bit in `SPI_CTRL`) so dual-SPI TFT probes and fast ST7735 writes work identically to hardware.
   - HSPI is a full master (`soc_hspi_command`): command/addr/dummy phases, MOSI/MISO, `DOUTDIN` duplex (received bits overwrite W0, like real hardware), DUAL/DIO/QUAD/QIO widths, bit/byte order bits, `*_HIGHPART`, `SPI_TRANS_DONE`, and clock-divider timing (`SPI_USR` stays set for `beats*2*div` ticks). Attach a MISO device with `soc_hspi_set_slave()`; without one MISO reads GPIO12. Register reference: pvvx/esp8266web `include/hw/spi_register.h`.
3. **SDL2 GUI Array Limits (`src/gui_sdl.c`)**:
   - `g_dbg_sub_btns[16]` / `g_dbg_sub_ids[16]` — keep `ADD_SUB_BTN` count `<= 16` per tab.
   - `g_dbg_tab_rects[9]` — 9 tabs (`0..8`: Dis, Stk, Mem, Reg, Map, Prf, LA, Board, Ser).
   - `g_bp_hex[64]` — shared inline modal input buffer for `g_hex_mode` (`1=BP`, `2=Disasm`, `3=Mem`, `4=MemMap`, `5=ByteEdit`, `6=MIPS`, `7=LA Label`, `8=UART0 Send`).
   - Channel labels in `g_hex_mode == 7` are restricted to VCD-safe characters (`[A-Za-z0-9_.-/]`, no spaces).
4. **Minespclone Serial Remote Protocol**:
   - Keyboard bitmask: `$K:<mask>\n` (sent on edge + 400 ms keepalive while held).
   - Look delta: `$L:<dx>,<dy>\n` with `dy` inverted (`dx * sens, -dy * sens`) to match `Minespclone/web/remote.html`.
   - Actions: `$A:M\n` (mine / left-click), `$A:P\n` (place / right-click), `$B:1..5\n` (hotbar slot / wheel), `$T\n` (toggle).
5. **Local Web UI JSON Protocol (`src/main.c` ↔ `gui/server.py` ↔ `gui/index.html`)**:
   - `src/main.c` only emits periodic `disp` (50 ms, FNV-1a hash-deduped), `buzz` (25 ms, on Hz change), and `la` (100 ms, when enabled) events when `!quiet && !gui_enable`.
   - Never add external Python or npm dependencies to `gui/server.py` or `gui/index.html` — both must stay 100% stdlib / zero-build.
6. **Flash instruction cache (`IC` in `src/components/icache.c`, fast path in `fetch()` in `src/cpu.c`)**:
   - Cache state follows DPORT `0x0C` (bit 8 read enable, bit 0 flush) and `0x24` (bits 3/4: IRAM blocks for the cache); the ROM HLE `Cache_Read_Enable/Disable` write those registers like the real ROM (pvvx/esp8266web `info/libs/bios/SpiFlash.c`).
   - Cached lines are stored in `mem_iram` at `0xC000`/`0x8000`; any refill must clear `IC.last_line` (the fetch fast path points into the store).
   - A miss adds `IC.miss_ticks` to `E.tick` and `miss_ticks / E.tpc` to `E.cycles`. Tests that write `E.flash` and expect to see it immediately need a flush or `IC.model = 0`.
7. **RTC and deep sleep (`rtc_*` in `src/components/rtc.c`, `deep_sleep()` in `src/main.c`)**:
   - The RTC register window 0x60000700..7FF is saved/restored by `soc_reset(true)`; only `soc_power_on()` clears it. The counter is derived from absolute `E.tick` (not `tick_epoch`), so it keeps counting across resets.
   - Deep sleep = bit 20 of 0x708 while 0x744 bit 5 is set (`system_deep_sleep_instant`); without 0x744 it is the SDK's modem sleep and must stay a no-op (Minespclone's SDK does that every ~8 ms).
   - Register names: 0x720 INT_ENA, 0x724 INT_CLR, 0x728 INT_ST (read with bit 0 forced for `pm_wait4wakeup`).
8. **Standalone C Unit Testing (`src/soc.c` + `src/components/`)**:
   - `emu_halt` is variadic + `noreturn`; `emu_watchdog_reset` is `noreturn`.
   - `spi_flash_*` are defined in `src/components/spi0_flash.c` — do not duplicate them in standalone test harnesses.
   - `mem_dram`, `mem_iram`, `mem_rom`, `mem_rtc` have `+ 8` guard padding in `src/emu.h`.

7. **UART (`uart_t` in `src/components/uart.c`)**: timing is in ticks (one bit = `2*CLKDIV`). TX has a 128-byte FIFO + shifter (`uart_tx_byte()` in `main.c` fires when a frame *completes*; `TXFIFO_CNT` excludes the byte being shifted). Host bytes (`soc_uart_rx*`) arrive one frame apart; flags `UART_F_PARITY/FRAME/BREAK`, `soc_uart_host_line(baud, inverted)`, `soc_uart_set_cts/dsr`. Loopback (CONF0 bit 14) joins TXD-RXD, RTS-CTS, DTR-DSR; unequal TXD_INV/RXD_INV reads as a break. Autobaud reports pulse widths 12 clocks short so the ROM formula (`avg+12`) recovers CLKDIV (assumption, not verified on silicon). SW_RTS=1 is taken to pull RTS low. Stdin commands: `rxe`, `uartbrk`, `uartline`, `uartcts`, `uartdsr`. Tests that expect RX/TX effects must advance `E.tick` and call `soc_events()`.

## 3. Build & Verification Checklist

Run these before shipping any change:

```bash
# 1. Build both CLI and SDL2 GUI targets (must compile with 0 warnings)
make clean && make -j4 && make gui -j4

# 2. Validate Local Web UI backend & frontend syntax
python3 -m py_compile gui/server.py
python3 -c '
import re, subprocess, tempfile, os
s = re.search(r"<script>(.*)</script>", open("gui/index.html").read(), re.S).group(1)
f = tempfile.NamedTemporaryFile("w", suffix=".js", delete=False)
f.write(s); f.close()
subprocess.run(["node", "--check", f.name], check=True)
os.unlink(f.name)
'

# 3. Verify upstream patch cleanly applies against pinned commit c4c840d
git add -N build-win.bat src/gui_sdl.c AGENTS.md docs/images/*.png
git diff c4c840d59b6081c01cab56c6079fc089243c294d > /tmp/check.patch
git reset --quiet
```

When modifying `README.md`, **preserve the entire upstream README intact** and append or update only inside the extended section below the original `## License` block.
