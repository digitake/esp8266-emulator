# Benchmarks & Performance Notes

Measured performance for the WebAssembly build (`esp8266emu.wasm`), the optional
experimental Xtensa LX106 → WebAssembly dynamic basic-block & superblock JIT (`gui/wasm_jit.js`),
and lean-when-off telemetry gating.

## Environment

- **Build**: `make wasm` — Emscripten `3.1.6` (`clang-14`, `lld-14`, `binaryen 108`), `-O3 -flto -DNDEBUG` (`esp8266emu.wasm` = 198 KiB, `esp8266emu.js` = 66 KiB, `wasm_jit.js` = 57 KiB, `-sALLOW_TABLE_GROWTH=1`).
- **Runtime**: Node.js `v18.20.4` (V8), unthrottled (`speed 0`), telemetry gated off (`watch all 0`).
- **Firmware**: `examples/minespclone/minespclone_nonos.bin` (Minespclone V64p, 160 MHz ESP8266, iCache enabled `IC.model = 1`).

---

## 1. Real Firmware: Minespclone V64p in `esp8266emu.wasm`

4,800 unthrottled slices (`300 × _wasm_step(16)`) after a 30-slice warmup:

| Mode | Wall Time | Avg MIPS | Peak MIPS (RT Ratio) | Total Insns | Notes |
| --- | ---: | ---: | ---: | ---: | --- |
| **Mode 0: JIT OFF** (C interpreter in WASM) | **2,771.4 ms** | **241.93** | **481.7 MIPS** (3.01×) | 726.5M | Baseline `cpu_block()` — zero JS crossings |
| **Mode 1: JIT Safe** (no C pre-filter, earlier rev) | 9,644.3 ms | 70.29 | 291.7 MIPS (1.82×) | 689.9M | Crossed WASM→JS on every FlashMap block |
| **Mode 1: JIT Safe** (respects iCache, C pre-filter) | **2,942.0 ms** | **214.07** | **365.5 MIPS** (2.29×) | 642.6M | 9 IRAM blocks (3.1 ms), 9,756 execs, 11,894 insns, 3,047 side-exits |
| **Mode 2: JIT Fast Flash** (ignore iCache, immutable ROM) | 30,693.4 ms | 24.87 | 37.4 MIPS (0.23×) | 788.3M | **722 blocks** (708 Flash + 14 IRAM, 87 ms compile), **166.5M block execs**, **633.6M JIT insns (80.4% coverage)**, 15.8M side-exits |
| **Mode 3: Superblock (In-WASM `call_indirect`)** | **3,333.0 ms** | **197.08–216.35** | **355.2 MIPS** (2.22×) | 656.9M–762.0M | **418 superblocks** (`55–110 ms` compile), **118.5M `call_indirect` calls**, **601.2M JIT insns (79–94% coverage)**, **9,737 JS calls** (17,100× fewer than Mode 2), avg **5.07 insns/call** |
| **Mode 3 + Leaf `CALL0` Inlining** | **3,431.0 ms** | **181.85–216.35** | **357.5 MIPS** (2.23×) | 623.9M | **408 superblocks** (`40` leaf callees inlined, `125.7 ms` compile), **106.8M `call_indirect` calls (-11.8M)**, **601.2M JIT insns (96.4% coverage)**, **9,513 JS calls**, avg **5.63 insns/call (+11%)** |

### Key Takeaways

1. **The C interpreter in WASM is already ~3× real-time:** With monitors gated off (`watch all 0`), `esp8266emu.wasm` runs Minespclone V64p at **242 avg MIPS** and peaks at **481.7 MIPS (3.01× real-time** vs. a 160 MHz ESP8266).
2. **Why Mode 2 (Fast Flash) is ~10× slower despite 80.4% JIT coverage:** Real GCC-compiled Xtensa code in Minespclone averages only **3.80 instructions per basic block** (`633.6M insns / 166.5M block execs`). Dispatching **166.5 million** separate `WebAssembly.Instance` calls through JS (`blk.fn(...)`) costs ~180 ns per call (~30 s total), completely dwarfing the ALU work inside each 4-instruction block.
3. **Why Mode 1 (Safe) is near parity with OFF:** Pre-filtering `pc` in C (`src/cpu.c`) eliminated 6.8 s of wasted WASM→JS crossings, leaving only 9 IRAM blocks (mostly SPI/GPIO MMIO drivers).
4. **Mode 3 (In-WASM Superblocks via `WebAssembly.Table` + `call_indirect`) delivers a ~9× speedup over Mode 2:**
   - Compiles reachable CFG superblocks (up to 32 blocks in `[-128, +512]`) into a single WASM `loop` + `br_table` with a shared epilogue, caches used guest registers `a0..a15` in WASM `i32` locals (native CPU registers), supports inline DRAM + FlashMap read-only loads (`MUL16U`/`MUL16S`/`SEXT` included), and installs compiled functions into Emscripten's `WebAssembly.Table` (`table.grow`/`table.set`) indexed by a 4,096-entry direct-mapped C cache (`g_jit_tag[]`/`g_jit_fn[]`).
   - On **Minespclone V64p**, Mode 3 cuts JS crossings from **166.5M → 9,737** (17,100× reduction) and wall time from **30,693 ms → 3,333 ms** (**9.2× faster than Mode 2**, ~90–104% of Mode 0's speed depending on slice phase, peaking at **355.2 MIPS / 2.22× RT**).
   - **Leaf `CALL0` inlining:** Splicing small `a0`-preserving leaf callees (up to 8 blocks / 64 insns) directly into the caller's `br_table` with a fast `L_RET_BLK` return cut `call_indirect` calls by **11.8M** (`118.5M → 106.8M`), raised average run length from **5.07 → 5.63 insns/call (+11%)**, and lifted JIT coverage to **96.4%** (peaking at **357.5 MIPS / 2.23× RT**).
   - **Remaining ceiling on real firmware:** Non-leaf `CALL0` chains, GCC `L32R + JX` long-call veneers, and SPI/GPIO MMIO polling loops still produce **106.8M** cross-instance `call_indirect` transitions, keeping real-world throughput near parity with the `-O3 -flto` C interpreter. On pure compute loops without MMIO/call exits, Mode 3 hits **2,277.6 MIPS (14.2× RT)** (see §2 below).

---

## 2. Synthetic Xtensa LX106 Basic-Block Microbenchmark (`gui/wasm_jit.js`)

Tight IRAM ALU + DRAM load/store + `J` loop (`ADD.N`, `MULL`, `XOR`, `S32I.N`, `L32I.N`, `ADDI.N`, `J`) executed directly in Node.js V8 against a matching JS Xtensa interpreter baseline:

| Workload | Compile Time / Size | Interpreter Baseline | `jit.exec()` (before caching) | Direct Compiled WASM `fn()` |
| --- | --- | ---: | ---: | ---: |
| Short block (7 insns, 14.0M total) | 1.18 ms / 237 B | 238.4 MIPS | 129.6 MIPS (0.54×) | **550.9 MIPS (2.31×)** |
| Medium block (25 insns, 25.0M total) | 0.44 ms / 750 B | 235.2 MIPS | 290.4 MIPS (1.23×) | **382.8 MIPS (1.63×)** |
| Unrolled block (49 insns, 49.0M total) | 0.50 ms / 1,434 B | 318.6 MIPS | 387.0 MIPS (1.21×) | **536.9 MIPS (1.69×)** |
| **Mode 3 Superblock loop** (`MUL16S+ADD.N+ADDI.N+BNEZ`, 40.0M insns) | 0.85 ms / ~260 B | — | — | **2,277.6 MIPS (14.2× RT)** (17.56 ms, register-cached in-WASM `loop`) |

### Takeaways

- **Compile latency is tiny:** ~0.4–1.2 ms to emit and instantiate a raw WebAssembly binary module (237 B – 1.4 KiB) sharing `WebAssembly.Memory`.
- **When WASM JIT helps most:** Pure compute/crypto/DSP loops in IRAM (or FlashMap with `--icache off`) with medium-to-long basic blocks and minimal MMIO access, where cached views + multi-block chaining keep execution inside compiled WASM across the full 256-instruction slice budget.

---

## 3. Lean-When-Off Telemetry Overhead Reductions

- **Web UI (`gui/index.html`):** `watch pins|serial|buzz|net 0|1` automatically tracks section show/hide and collapse state (`Board`/`Signals` → `pins`, `Serial Console` → `serial`, `Buzzers & Btns` → `buzz`, `Network` → `net`). Hidden/collapsed panels skip `emit_pins()`, `pin_edge()`/`flush_edges()`, `flush_uart()`, `emit_buzzers()`, and `emit_net()`.
- **SDL2 GUI (`--gui`):** All `watch_*` flags default to `false` and periodic `fflush(stdout)` / `emit_stat()` JSON emission is skipped.
- **Profilers (`CPU Hotspots`, `iCache Call-Stack`):** Guarded by `__builtin_expect(..., 0)` and default off.

---

## Reproducing

```bash
# 1. Unit test the standalone WASM JIT compiler (Node.js >= 18)
node tests/wasm_jit_test.mjs

# 2. Build the WASM emulator (requires emsdk / emcc)
make wasm

# 3. Native build & tests
make -j4 && make check
```
