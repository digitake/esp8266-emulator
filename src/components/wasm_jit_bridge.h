// Optional bridge for the browser WebAssembly Dynamic JIT (gui/wasm_jit.js).
// Zero overhead when disabled (default off); compiles to tiny stubs on native builds.
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define WJIT_CACHE_BITS 12u
#define WJIT_CACHE_SIZE (1u << WJIT_CACHE_BITS) // 4096-entry direct-mapped in-WASM dispatch table

// Flat uint32_t descriptor shared with gui/wasm_jit.js (read via HEAPU32[ptr >> 2]).
enum {
    WJIT_REGS_PTR      = 0,
    WJIT_PC_PTR        = 1,
    WJIT_SAR_PTR       = 2,
    WJIT_DRAM_PTR      = 3,
    WJIT_IRAM_PTR      = 4,
    WJIT_ROM_PTR       = 5,
    WJIT_FLASH_PTR     = 6,
    WJIT_FLASH_SIZE    = 7,
    WJIT_FLASH_MAP_OFF = 8,
    WJIT_EPOCH         = 9,
    WJIT_ICACHE_MODEL  = 10,
    WJIT_ENABLED       = 11,
    WJIT_TAG_PTR       = 12,
    WJIT_FN_PTR        = 13,
    WJIT_CACHE_MASK    = 14,
    WJIT_SB_CALLS      = 15,
    WJIT_SB_INSNS      = 16,
    WJIT_INFO_LEN      = 17,
};

// Mode:
//   0 = off
//   1 = safe (basic blocks, respects iCache)
//   2 = fast-flash (basic blocks, ignores iCache, immutable ROM)
//   3 = superblock (loop/CFG superblocks dispatched in-WASM via WebAssembly.Table call_indirect)
extern int g_wasm_jit_mode;

static inline int wasm_jit_get_mode(void)
{
    return __builtin_expect(g_wasm_jit_mode, 0);
}

static inline bool wasm_jit_is_enabled(void)
{
    return __builtin_expect(g_wasm_jit_mode != 0, 0);
}

void      wasm_jit_set_enabled(int mode);
void      wasm_jit_invalidate(void);
void      wasm_jit_invalidate_all(void);
uint32_t *wasm_jit_get_info(void);
int       wasm_jit_try_exec(uint32_t pc, unsigned budget);
