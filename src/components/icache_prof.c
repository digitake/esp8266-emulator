// Optional call-stack flash cache (icache) hit/miss profiler.
// Propagates hit/miss sums from peak call stack down to the root stack frame.
// Zero hot-path overhead when disabled (guarded by g_ic_prof_active).

#include "components/icache_prof.h"
#include "emu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IC_PROF_HIST_STEP 16384u

typedef struct {
    uint32_t addr;
    uint32_t ret_addr;
} ic_frame_t;

typedef struct {
    uint32_t addr;
    uint64_t self_hits;
    uint64_t self_misses;
    uint64_t incl_hits;
    uint64_t incl_misses;
    uint32_t hist_hits[IC_PROF_HIST];
    uint32_t hist_misses[IC_PROF_HIST];
    uint8_t  used;
} ic_slot_t;

bool g_ic_prof_active = false;

static ic_frame_t g_stack[IC_PROF_STACK_MAX];
static int        g_sp = 0;

static ic_slot_t  g_slots[IC_PROF_SLOTS];
static uint64_t   g_total_hits = 0;
static uint64_t   g_total_misses = 0;
static uint64_t   g_total_data_misses = 0;
static uint64_t   g_hist_events = 0;
static int        g_hist_head = 0;
static uint32_t   g_global_hist_hits[IC_PROF_HIST];
static uint32_t   g_global_hist_misses[IC_PROF_HIST];

static ic_slot_t *slot_get(uint32_t addr)
{
    uint32_t key = addr & ~3u;
    uint32_t h = (key * 2654435761u) & (IC_PROF_SLOTS - 1u);
    for (uint32_t k = 0; k < 16; k++) {
        uint32_t idx = (h + k) & (IC_PROF_SLOTS - 1u);
        if (g_slots[idx].used && g_slots[idx].addr == key) return &g_slots[idx];
        if (!g_slots[idx].used) {
            g_slots[idx].used = 1;
            g_slots[idx].addr = key;
            return &g_slots[idx];
        }
    }
    return NULL;
}

static void hist_tick(void)
{
    if (++g_hist_events >= IC_PROF_HIST_STEP) {
        g_hist_events = 0;
        g_hist_head = (g_hist_head + 1) % IC_PROF_HIST;
        g_global_hist_hits[g_hist_head] = 0;
        g_global_hist_misses[g_hist_head] = 0;
        for (int i = 0; i < IC_PROF_SLOTS; i++) {
            if (g_slots[i].used) {
                g_slots[i].hist_hits[g_hist_head] = 0;
                g_slots[i].hist_misses[g_hist_head] = 0;
            }
        }
    }
}

void ic_prof_set_active(bool on)
{
    g_ic_prof_active = on;
}

bool ic_prof_is_active(void)
{
    return g_ic_prof_active;
}

void ic_prof_reset(void)
{
    memset(g_stack, 0, sizeof g_stack);
    g_sp = 0;
    memset(g_slots, 0, sizeof g_slots);
    g_total_hits = 0;
    g_total_misses = 0;
    g_total_data_misses = 0;
    g_hist_events = 0;
    g_hist_head = 0;
    memset(g_global_hist_hits, 0, sizeof g_global_hist_hits);
    memset(g_global_hist_misses, 0, sizeof g_global_hist_misses);
}

void ic_prof_call_slow(uint32_t target, uint32_t ret_addr)
{
    if (g_sp < IC_PROF_STACK_MAX) {
        g_stack[g_sp].addr = target;
        g_stack[g_sp].ret_addr = ret_addr;
        g_sp++;
    } else {
        // Keep stack bounded while preserving root frame
        g_stack[IC_PROF_STACK_MAX - 1].addr = target;
        g_stack[IC_PROF_STACK_MAX - 1].ret_addr = ret_addr;
    }
}

void ic_prof_ret_slow(uint32_t ret_pc)
{
    if (g_sp <= 0) return;
    // Match return address if possible (resilient to longjmp/exceptions)
    for (int i = g_sp - 1; i >= 0; i--) {
        if (g_stack[i].ret_addr == ret_pc) {
            g_sp = i;
            return;
        }
    }
    g_sp--;
}

static void record_event(int is_miss, int is_data)
{
    if (is_miss) {
        g_total_misses++;
        if (is_data) g_total_data_misses++;
        g_global_hist_misses[g_hist_head]++;
    } else {
        g_total_hits++;
        g_global_hist_hits[g_hist_head]++;
    }

    if (g_sp > 0) {
        // Propagate from peak call stack down to the root frame (dedupe recursive entries)
        uint32_t seen[IC_PROF_STACK_MAX];
        int nseen = 0;
        for (int i = g_sp - 1; i >= 0; i--) {
            uint32_t addr = g_stack[i].addr & ~3u;
            bool dup = false;
            for (int j = 0; j < nseen; j++) {
                if (seen[j] == addr) { dup = true; break; }
            }
            if (dup) continue;
            seen[nseen++] = addr;

            ic_slot_t *sl = slot_get(addr);
            if (!sl) continue;
            if (is_miss) {
                if (i == g_sp - 1) sl->self_misses++;
                sl->incl_misses++;
                sl->hist_misses[g_hist_head]++;
            } else {
                if (i == g_sp - 1) sl->self_hits++;
                sl->incl_hits++;
                sl->hist_hits[g_hist_head]++;
            }
        }
    }
    hist_tick();
}

void ic_prof_hit_slow(int data)
{
    record_event(0, data);
}

void ic_prof_miss_slow(int data)
{
    record_event(1, data);
}

static int cmp_slot(const void *a, const void *b)
{
    const ic_slot_t *sa = *(const ic_slot_t *const *)a;
    const ic_slot_t *sb = *(const ic_slot_t *const *)b;
    if (sb->incl_misses != sa->incl_misses)
        return (sb->incl_misses > sa->incl_misses) ? 1 : -1;
    uint64_t ta = sa->incl_hits + sa->incl_misses;
    uint64_t tb = sb->incl_hits + sb->incl_misses;
    if (tb != ta) return (tb > ta) ? 1 : -1;
    return 0;
}

int ic_prof_top(ic_prof_entry_t *out, int max_out, ic_prof_summary_t *sum_out)
{
    if (sum_out) {
        sum_out->total_hits = g_total_hits;
        sum_out->total_misses = g_total_misses;
        sum_out->total_data_misses = g_total_data_misses;
        sum_out->stack_depth = g_sp;
        sum_out->hist_head = g_hist_head;
        for (int b = 0; b < IC_PROF_HIST; b++) {
            int idx = (g_hist_head + 1 + b) % IC_PROF_HIST;
            sum_out->global_hist_hits[b] = g_global_hist_hits[idx];
            sum_out->global_hist_misses[b] = g_global_hist_misses[idx];
        }
    }
    if (!out || max_out <= 0) return 0;

    const ic_slot_t *ptrs[IC_PROF_SLOTS];
    int n = 0;
    for (int i = 0; i < IC_PROF_SLOTS; i++) {
        if (g_slots[i].used && (g_slots[i].incl_hits || g_slots[i].incl_misses))
            ptrs[n++] = &g_slots[i];
    }
    if (n > 1) qsort(ptrs, (size_t)n, sizeof(ptrs[0]), cmp_slot);
    if (n > max_out) n = max_out;

    for (int i = 0; i < n; i++) {
        const ic_slot_t *s = ptrs[i];
        out[i].addr = s->addr;
        out[i].self_hits = s->self_hits;
        out[i].self_misses = s->self_misses;
        out[i].incl_hits = s->incl_hits;
        out[i].incl_misses = s->incl_misses;
        for (int b = 0; b < IC_PROF_HIST; b++) {
            int idx = (g_hist_head + 1 + b) % IC_PROF_HIST;
            out[i].hist_hits[b] = s->hist_hits[idx];
            out[i].hist_misses[b] = s->hist_misses[idx];
        }
        uint32_t base = 0;
        const char *sym = emu_sym_lookup(s->addr, &base);
        if (sym && sym[0]) {
            if (s->addr > base) snprintf(out[i].name, sizeof out[i].name, "%s+0x%x", sym, s->addr - base);
            else snprintf(out[i].name, sizeof out[i].name, "%s", sym);
        } else {
            snprintf(out[i].name, sizeof out[i].name, "0x%08x", s->addr);
        }
    }
    return n;
}
