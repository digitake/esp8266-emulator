#ifndef ICACHE_PROF_H
#define ICACHE_PROF_H

#include <stdbool.h>
#include <stdint.h>

#define IC_PROF_STACK_MAX 64
#define IC_PROF_SLOTS     1024
#define IC_PROF_HIST      24

typedef struct {
    uint32_t addr;
    uint64_t self_hits;
    uint64_t self_misses;
    uint64_t incl_hits;
    uint64_t incl_misses;
    uint32_t hist_hits[IC_PROF_HIST];
    uint32_t hist_misses[IC_PROF_HIST];
    char     name[48];
} ic_prof_entry_t;

typedef struct {
    uint64_t total_hits;
    uint64_t total_misses;
    uint64_t total_data_misses;
    int      stack_depth;
    int      hist_head;
    uint32_t global_hist_hits[IC_PROF_HIST];
    uint32_t global_hist_misses[IC_PROF_HIST];
} ic_prof_summary_t;

// Fast-path flag checked inline with __builtin_expect(..., 0)
extern bool g_ic_prof_active;

void ic_prof_set_active(bool on);
bool ic_prof_is_active(void);
void ic_prof_reset(void);

// Hot-path recording hooks (only called when g_ic_prof_active is true)
void ic_prof_call_slow(uint32_t target, uint32_t ret_addr);
void ic_prof_ret_slow(uint32_t ret_pc);
void ic_prof_hit_slow(int data);
void ic_prof_miss_slow(int data);

static inline void ic_prof_call(uint32_t target, uint32_t ret_addr)
{
    if (__builtin_expect(g_ic_prof_active, 0)) ic_prof_call_slow(target, ret_addr);
}
static inline void ic_prof_ret(uint32_t ret_pc)
{
    if (__builtin_expect(g_ic_prof_active, 0)) ic_prof_ret_slow(ret_pc);
}
static inline void ic_prof_hit(int data)
{
    if (__builtin_expect(g_ic_prof_active, 0)) ic_prof_hit_slow(data);
}
static inline void ic_prof_miss(int data)
{
    if (__builtin_expect(g_ic_prof_active, 0)) ic_prof_miss_slow(data);
}

int ic_prof_top(ic_prof_entry_t *out, int max_out, ic_prof_summary_t *sum_out);

#endif // ICACHE_PROF_H
