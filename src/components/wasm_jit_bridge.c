// Optional bridge for the browser WebAssembly Dynamic JIT (gui/wasm_jit.js).
// Mode 3 dispatches compiled superblocks purely inside WASM via call_indirect (zero JS crossings on hit).
#include "components/wasm_jit_bridge.h"
#include "emu.h"
#include <string.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
EM_JS(void, wasm_jit_export_runtime, (void), {
    if (typeof wasmMemory !== 'undefined') Module['wasmMemory'] = wasmMemory;
    if (typeof wasmTable  !== 'undefined') Module['wasmTable']  = wasmTable;
});
#endif

typedef int (*wasm_jit_sb_fn_t)(uint32_t *regs, uint32_t *pc, uint32_t *sar, uint8_t *dram, int budget);

int g_wasm_jit_mode = 0;
static uint32_t g_wasm_jit_epoch = 1;
static uint32_t g_wasm_jit_info[WJIT_INFO_LEN];

// Direct-mapped in-WASM dispatch cache for Mode 3 (superblocks via call_indirect).
// tag[i] == pc && fn[i] != NULL -> hot superblock hit (pure WASM call_indirect, zero JS).
// tag[i] == pc && fn[i] == NULL -> blacklisted PC (instant bailout in C, zero JS).
static uint32_t         g_jit_tag[WJIT_CACHE_SIZE];
static wasm_jit_sb_fn_t g_jit_fn[WJIT_CACHE_SIZE];

void wasm_jit_invalidate_all(void)
{
    g_wasm_jit_epoch++;
    g_wasm_jit_info[WJIT_EPOCH] = g_wasm_jit_epoch;
    memset(g_jit_tag, 0, sizeof(g_jit_tag));
    memset(g_jit_fn,  0, sizeof(g_jit_fn));
    g_wasm_jit_info[WJIT_SB_CALLS] = 0;
    g_wasm_jit_info[WJIT_SB_INSNS] = 0;
}

void wasm_jit_invalidate(void)
{
    g_wasm_jit_epoch++;
    g_wasm_jit_info[WJIT_EPOCH] = g_wasm_jit_epoch;
    if (g_wasm_jit_mode >= 2) {
        // Immutable Flash/ROM guarantee: only clear IRAM entries, keep FlashMap superblocks hot!
        for (uint32_t i = 0; i < WJIT_CACHE_SIZE; i++) {
            uint32_t t = g_jit_tag[i];
            if (t && (t - IRAM_BASE < IRAM_SIZE)) {
                g_jit_tag[i] = 0;
                g_jit_fn[i]  = NULL;
            }
        }
    } else {
        memset(g_jit_tag, 0, sizeof(g_jit_tag));
        memset(g_jit_fn,  0, sizeof(g_jit_fn));
    }
}

void wasm_jit_set_enabled(int mode)
{
    int next = (mode >= 0 && mode <= 3) ? mode : 0;
    if (next != g_wasm_jit_mode) {
        g_wasm_jit_mode = next;
        g_wasm_jit_info[WJIT_ENABLED] = (uint32_t)g_wasm_jit_mode;
        wasm_jit_invalidate_all();
    }
}

uint32_t *wasm_jit_get_info(void)
{
#ifdef __EMSCRIPTEN__
    wasm_jit_export_runtime();
#endif
    g_wasm_jit_info[WJIT_REGS_PTR]      = (uint32_t)(uintptr_t)C.a;
    g_wasm_jit_info[WJIT_PC_PTR]        = (uint32_t)(uintptr_t)&C.pc;
    g_wasm_jit_info[WJIT_SAR_PTR]       = (uint32_t)(uintptr_t)&C.sar;
    g_wasm_jit_info[WJIT_DRAM_PTR]      = (uint32_t)(uintptr_t)mem_dram;
    g_wasm_jit_info[WJIT_IRAM_PTR]      = (uint32_t)(uintptr_t)mem_iram;
    g_wasm_jit_info[WJIT_ROM_PTR]       = (uint32_t)(uintptr_t)mem_rom;
    g_wasm_jit_info[WJIT_FLASH_PTR]     = (uint32_t)(uintptr_t)E.flash;
    g_wasm_jit_info[WJIT_FLASH_SIZE]    = E.flash_size;
    g_wasm_jit_info[WJIT_FLASH_MAP_OFF] = E.flash_map_off;
    g_wasm_jit_info[WJIT_EPOCH]         = g_wasm_jit_epoch;
    g_wasm_jit_info[WJIT_ICACHE_MODEL]  = IC.model ? 1u : 0u;
    g_wasm_jit_info[WJIT_ENABLED]       = (uint32_t)g_wasm_jit_mode;
    g_wasm_jit_info[WJIT_TAG_PTR]       = (uint32_t)(uintptr_t)g_jit_tag;
    g_wasm_jit_info[WJIT_FN_PTR]        = (uint32_t)(uintptr_t)g_jit_fn;
    g_wasm_jit_info[WJIT_CACHE_MASK]    = WJIT_CACHE_SIZE - 1u;
    return g_wasm_jit_info;
}

#ifdef __EMSCRIPTEN__
EM_JS(int, wasm_jit_js_exec, (uint32_t pc, uint32_t budget), {
    var fn = globalThis.__xtensaWasmJitExec;
    return fn ? (fn(pc >>> 0, budget >>> 0) | 0) : 0;
});

int wasm_jit_try_exec(uint32_t pc, unsigned budget)
{
    int mode = __builtin_expect(g_wasm_jit_mode, 0);
    if (!mode) return 0;

    if (mode == 3) {
        // ---- Mode 3: Pure in-WASM call_indirect superblock dispatch (zero JS crossings on hit!) ----
        static uint32_t last_map_off = 0;
        if (__builtin_expect(E.flash_map_off != last_map_off, 0)) {
            last_map_off = E.flash_map_off;
            wasm_jit_invalidate_all();
        }
        int total = 0;
        uint32_t sb_calls = 0;
        unsigned rem = budget;
        while (rem >= 2) {
            if (!((pc - FLASHMAP_BASE < FLASHMAP_SIZE) || (pc - IRAM_BASE < IRAM_SIZE))) break;
            uint32_t idx = (pc >> 1) & (WJIT_CACHE_SIZE - 1u);
            if (__builtin_expect(g_jit_tag[idx] == pc, 1)) {
                wasm_jit_sb_fn_t fn = g_jit_fn[idx];
                if (__builtin_expect(fn != NULL, 1)) {
                    int ran = fn(C.a, &C.pc, &C.sar, mem_dram, (int)rem);
                    sb_calls++;
                    if (ran <= 0) break;
                    total += ran;
                    if ((unsigned)ran >= rem) break;
                    rem -= (unsigned)ran;
                    pc = C.pc;
                    continue;
                }
                // Explicitly blacklisted PC: return to C interpreter without crossing to JS
                break;
            }
            // Cache miss: cross to JS once to count/compile superblock & populate g_jit_tag/g_jit_fn
            g_wasm_jit_info[WJIT_FLASH_PTR]     = (uint32_t)(uintptr_t)E.flash;
            g_wasm_jit_info[WJIT_FLASH_SIZE]    = E.flash_size;
            g_wasm_jit_info[WJIT_FLASH_MAP_OFF] = E.flash_map_off;
            int ran = wasm_jit_js_exec(pc, rem);
            if (ran > 0) {
                total += ran;
                if ((unsigned)ran >= rem) break;
                rem -= (unsigned)ran;
                pc = C.pc;
                continue;
            }
            break;
        }
        if (sb_calls) g_wasm_jit_info[WJIT_SB_CALLS] += sb_calls;
        if (total > 0) {
            g_wasm_jit_info[WJIT_SB_INSNS] += (uint32_t)total;
            E.cycles += (uint64_t)total;
            E.tick   += (uint64_t)total * (uint64_t)E.tpc;
        }
        return total;
    }

    // ---- Modes 1 & 2: JS-dispatched basic blocks ----
    g_wasm_jit_info[WJIT_FLASH_PTR]     = (uint32_t)(uintptr_t)E.flash;
    g_wasm_jit_info[WJIT_FLASH_SIZE]    = E.flash_size;
    g_wasm_jit_info[WJIT_FLASH_MAP_OFF] = E.flash_map_off;
    g_wasm_jit_info[WJIT_ICACHE_MODEL]  = IC.model ? 1u : 0u;
    int ran = wasm_jit_js_exec(pc, (uint32_t)budget);
    if (ran > 0) {
        E.cycles += (uint64_t)ran;
        E.tick   += (uint64_t)ran * (uint64_t)E.tpc;
    }
    return ran;
}
#else
int wasm_jit_try_exec(uint32_t pc, unsigned budget)
{
    (void)pc; (void)budget;
    return 0;
}
#endif
