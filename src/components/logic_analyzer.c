#include "soc_internal.h"
#include "components/logic_analyzer.h"
#include "components/gpio.h"

// ---------------------------------------------------------------- 8-Channel Logic Analyzer
static struct {
    bool        enabled;
    uint32_t    div;         // 80 MHz / div (1 = 80 MHz, 2 = 40 MHz, ..., 8192 = 9.77 kHz)
    int         trig_mode;   // LA_TRIG_FREE .. LA_TRIG_ANY
    int         trig_pin;    // 0..16
    bool        armed;
    bool        triggered;
    uint64_t    trig_tick;
    int         post_rem;
    uint32_t    last_mask;
    uint64_t    last_sample_tick;
    int         max_edges;   // <= LA_RING_SIZE (0 => LA_RING_SIZE)
    uint64_t    max_dur_us;  // rolling duration cap in us (0 => unlimited)
    int         head;        // next write index
    int         count;       // valid entries (<= LA_RING_SIZE)
    la_sample_t ring[LA_RING_SIZE];
} g_la = { .div = 1, .trig_mode = LA_TRIG_FREE, .trig_pin = 14, .max_edges = LA_RING_SIZE, .max_dur_us = 0 };

static void la_evict(uint64_t now_tick)
{
    int cap = (g_la.max_edges > 0 && g_la.max_edges <= LA_RING_SIZE) ? g_la.max_edges : LA_RING_SIZE;
    if (g_la.count > cap) g_la.count = cap;
    if (g_la.max_dur_us > 0 && g_la.count > 0) {
        uint64_t max_ticks = g_la.max_dur_us * 160ull;
        uint64_t cutoff = (now_tick > max_ticks) ? (now_tick - max_ticks) : 0;
        while (g_la.count > 1) {
            int oldest = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
            int next   = (oldest + 1) % LA_RING_SIZE;
            if (g_la.ring[next].tick <= cutoff) {
                g_la.count--;
            } else {
                break;
            }
        }
        int oldest = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
        if (g_la.ring[oldest].tick < cutoff) {
            g_la.ring[oldest].tick = cutoff;
        }
    }
}

static void la_push_raw(uint64_t tick, uint32_t mask)
{
    uint64_t step = (uint64_t)(g_la.div ? g_la.div : 1u) * 2ull; // 160 MHz ticks per sample
    uint64_t qtick = (tick / step) * step;
    if (g_la.count > 0) {
        int prev_i = (g_la.head - 1 + LA_RING_SIZE) % LA_RING_SIZE;
        if (g_la.ring[prev_i].tick == qtick) {
            // Same sample bucket at current capture rate: overwrite with latest sampled state
            g_la.ring[prev_i].gpio_mask = mask;
            g_la.last_mask = mask;
            g_la.last_sample_tick = qtick;
            la_evict(qtick);
            return;
        }
    }
    g_la.ring[g_la.head].tick = qtick;
    g_la.ring[g_la.head].gpio_mask = mask;
    g_la.head = (g_la.head + 1) % LA_RING_SIZE;
    if (g_la.count < LA_RING_SIZE) g_la.count++;
    g_la.last_mask = mask;
    g_la.last_sample_tick = qtick;
    la_evict(qtick);
}

void soc_la_step(uint32_t gpio_levels, uint32_t changed)
{
    if (!g_la.enabled || !changed) return;
    if (g_la.trig_mode != LA_TRIG_FREE) {
        if (!g_la.armed && !g_la.triggered) return;
        if (g_la.armed && !g_la.triggered) {
            uint32_t bit = 1u << (g_la.trig_pin & 31);
            if (changed & bit) {
                bool lv = (gpio_levels & bit) != 0;
                bool hit = (g_la.trig_mode == LA_TRIG_ANY) ||
                           (g_la.trig_mode == LA_TRIG_RISE && lv) ||
                           (g_la.trig_mode == LA_TRIG_FALL && !lv);
                if (hit) {
                    g_la.triggered = true;
                    g_la.armed = false;
                    uint64_t step = (uint64_t)(g_la.div ? g_la.div : 1u) * 2ull;
                    g_la.trig_tick = (E.tick / step) * step;
                    int cap_e = (g_la.max_edges > 0 && g_la.max_edges <= LA_RING_SIZE) ? g_la.max_edges : LA_RING_SIZE; g_la.post_rem = cap_e / 2;
                }
            }
        }
        la_push_raw(E.tick, gpio_levels);
        if (g_la.triggered) {
            if (--g_la.post_rem <= 0) g_la.enabled = false;
        }
    } else {
        la_push_raw(E.tick, gpio_levels);
    }
}

void soc_la_set_enabled(bool en)
{
    g_la.enabled = en;
    if (en) {
        if (g_la.trig_mode != LA_TRIG_FREE && !g_la.triggered) g_la.armed = true;
        if (g_la.count == 0) la_push_raw(E.tick, level_now);
    }
}

bool soc_la_is_enabled(void) { return g_la.enabled; }

void soc_la_set_div(uint32_t div)
{
    if (div < 1u) div = 1u;
    if (div > 8192u) div = 8192u;
    g_la.div = div;
}

uint32_t soc_la_get_div(void) { return g_la.div ? g_la.div : 1u; }

void soc_la_set_cap(int max_edges, uint64_t max_dur_us)
{
    if (max_edges <= 0 || max_edges > LA_RING_SIZE) max_edges = LA_RING_SIZE;
    if (max_edges < 16) max_edges = 16;
    g_la.max_edges = max_edges;
    g_la.max_dur_us = max_dur_us;
    la_evict(E.tick);
}

void soc_la_get_cap(int *max_edges, uint64_t *max_dur_us)
{
    int cap = (g_la.max_edges > 0 && g_la.max_edges <= LA_RING_SIZE) ? g_la.max_edges : LA_RING_SIZE;
    if (max_edges) *max_edges = cap;
    if (max_dur_us) *max_dur_us = g_la.max_dur_us;
}

void soc_la_set_trigger(int mode, int pin)
{
    if (mode < LA_TRIG_FREE || mode > LA_TRIG_ANY) mode = LA_TRIG_FREE;
    if (pin < 0 || pin > 16) pin = 14;
    g_la.trig_mode = mode;
    g_la.trig_pin = pin;
    g_la.triggered = false;
    g_la.trig_tick = 0;
    g_la.armed = (mode != LA_TRIG_FREE) && g_la.enabled;
}

void soc_la_get_trigger(int *mode, int *pin, bool *triggered, bool *armed, uint64_t *trig_tick_out)
{
    if (mode) *mode = g_la.trig_mode;
    if (pin) *pin = g_la.trig_pin;
    if (triggered) *triggered = g_la.triggered;
    if (armed) *armed = g_la.armed;
    if (trig_tick_out) *trig_tick_out = g_la.trig_tick;
}

void soc_la_arm(void)
{
    g_la.head = 0;
    g_la.count = 0;
    g_la.triggered = false;
    g_la.trig_tick = 0;
    g_la.enabled = true;
    g_la.armed = (g_la.trig_mode != LA_TRIG_FREE);
    la_push_raw(E.tick, level_now);
}

void soc_la_clear(void)
{
    g_la.head = 0;
    g_la.count = 0;
    g_la.triggered = false;
    g_la.trig_tick = 0;
    g_la.armed = (g_la.trig_mode != LA_TRIG_FREE) && g_la.enabled;
    if (g_la.enabled) la_push_raw(E.tick, level_now);
}

int soc_la_snapshot(la_sample_t *out, int max_n, uint64_t *now_tick_out)
{
    if (g_la.enabled && g_la.max_dur_us > 0) la_evict(E.tick);
    if (now_tick_out) *now_tick_out = E.tick;
    if (!out || max_n <= 0 || g_la.count <= 0) return 0;
    int n = g_la.count;
    if (n > max_n) n = max_n;
    int start = (g_la.head - n + LA_RING_SIZE) % LA_RING_SIZE;
    for (int i = 0; i < n; i++) {
        out[i] = g_la.ring[(start + i) % LA_RING_SIZE];
    }
    return n;
}

uint32_t soc_la_live_mask(void) { return level_now; }

bool soc_la_save_vcd(const char *path, const int ch_pins[LA_CHANNELS], const char *const ch_names[LA_CHANNELS])
{
    if (!path || !ch_pins || g_la.count <= 0) return false;
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "$version esp8266emu Logic Analyzer (80MHz/%u) $end\n", (unsigned)soc_la_get_div());
    fprintf(f, "$timescale 1ns $end\n");
    fprintf(f, "$scope module esp8266 $end\n");
    for (int c = 0; c < LA_CHANNELS; c++) {
        char id = (char)('!' + c);
        const char *nm = (ch_names && ch_names[c]) ? ch_names[c] : "CH";
        fprintf(f, "$var wire 1 %c %s_GPIO%d $end\n", id, nm, ch_pins[c]);
    }
    fprintf(f, "$upscope $end\n");
    fprintf(f, "$enddefinitions $end\n");

    int start = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
    uint64_t t0 = g_la.ring[start].tick;
    uint32_t prev = 0xFFFFFFFFu;
    for (int i = 0; i < g_la.count; i++) {
        la_sample_t s = g_la.ring[(start + i) % LA_RING_SIZE];
        uint64_t ns = (s.tick >= t0) ? ((s.tick - t0) * 1000ull / 160ull) : 0ull;
        if (i == 0) {
            fprintf(f, "#0\n$dumpvars\n");
            for (int c = 0; c < LA_CHANNELS; c++) {
                int lv = (s.gpio_mask >> (ch_pins[c] & 31)) & 1;
                fprintf(f, "%d%c\n", lv, (char)('!' + c));
            }
            fprintf(f, "$end\n");
            prev = s.gpio_mask;
        } else {
            bool any = false;
            for (int c = 0; c < LA_CHANNELS; c++) {
                int b = ch_pins[c] & 31;
                if (((s.gpio_mask ^ prev) >> b) & 1u) { any = true; break; }
            }
            if (!any) continue;
            fprintf(f, "#%llu\n", (unsigned long long)ns);
            for (int c = 0; c < LA_CHANNELS; c++) {
                int b = ch_pins[c] & 31;
                if (((s.gpio_mask ^ prev) >> b) & 1u) {
                    int lv = (s.gpio_mask >> b) & 1;
                    fprintf(f, "%d%c\n", lv, (char)('!' + c));
                }
            }
            prev = s.gpio_mask;
        }
    }
    fclose(f);
    return true;
}

bool soc_la_save_csv(const char *path, const int ch_pins[LA_CHANNELS], const char *const ch_names[LA_CHANNELS], bool with_timestamp)
{
    if (!path || !ch_pins || g_la.count <= 0) return false;
    FILE *f = fopen(path, "w");
    if (!f) return false;

    if (with_timestamp) fprintf(f, "time_us,");
    for (int c = 0; c < LA_CHANNELS; c++) {
        const char *nm = (ch_names && ch_names[c]) ? ch_names[c] : "CH";
        fprintf(f, "%s_GPIO%d%s", nm, ch_pins[c], (c + 1 < LA_CHANNELS) ? "," : "\n");
    }

    int start = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
    uint64_t t0 = g_la.ring[start].tick;
    if (with_timestamp) {
        // Edge-based CSV with exact microsecond timestamps
        for (int i = 0; i < g_la.count; i++) {
            la_sample_t s = g_la.ring[(start + i) % LA_RING_SIZE];
            double us = (s.tick >= t0) ? ((double)(s.tick - t0) / 160.0) : 0.0;
            fprintf(f, "%.3f,", us);
            for (int c = 0; c < LA_CHANNELS; c++) {
                int lv = (int)((s.gpio_mask >> (ch_pins[c] & 31)) & 1u);
                fprintf(f, "%d%s", lv, (c + 1 < LA_CHANNELS) ? "," : "\n");
            }
        }
    } else {
        // Uniform-rate CSV at 80 MHz / div (capped at 1,000,000 rows)
        uint64_t step = (uint64_t)soc_la_get_div() * 2ull;
        uint64_t t_end = g_la.ring[(start + g_la.count - 1) % LA_RING_SIZE].tick;
        uint64_t t_begin = t0;
        const uint64_t MAX_ROWS = 1000000ull;
        if (t_end > t_begin && (t_end - t_begin) / step > MAX_ROWS) {
            t_begin = t_end - MAX_ROWS * step;
        }
        int idx = 0;
        uint32_t cur = g_la.ring[start].gpio_mask;
        for (uint64_t t = t_begin; t <= t_end; t += step) {
            while (idx < g_la.count && g_la.ring[(start + idx) % LA_RING_SIZE].tick <= t) {
                cur = g_la.ring[(start + idx) % LA_RING_SIZE].gpio_mask;
                idx++;
            }
            for (int c = 0; c < LA_CHANNELS; c++) {
                int lv = (int)((cur >> (ch_pins[c] & 31)) & 1u);
                fprintf(f, "%d%s", lv, (c + 1 < LA_CHANNELS) ? "," : "\n");
            }
        }
    }
    fclose(f);
    return true;
}

bool soc_la_save_raw(const char *path, const int ch_pins[LA_CHANNELS])
{
    if (!path || !ch_pins || g_la.count <= 0) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;

    int start = (g_la.head - g_la.count + LA_RING_SIZE) % LA_RING_SIZE;
    uint64_t step = (uint64_t)soc_la_get_div() * 2ull;
    uint64_t t0 = g_la.ring[start].tick;
    uint64_t t_end = g_la.ring[(start + g_la.count - 1) % LA_RING_SIZE].tick;
    uint64_t t_begin = t0;
    const uint64_t MAX_BYTES = 1000000ull;
    if (t_end > t_begin && (t_end - t_begin) / step > MAX_BYTES) {
        t_begin = t_end - MAX_BYTES * step;
    }

    uint8_t chunk[4096];
    size_t clen = 0;
    int idx = 0;
    uint32_t cur = g_la.ring[start].gpio_mask;
    for (uint64_t t = t_begin; t <= t_end; t += step) {
        while (idx < g_la.count && g_la.ring[(start + idx) % LA_RING_SIZE].tick <= t) {
            cur = g_la.ring[(start + idx) % LA_RING_SIZE].gpio_mask;
            idx++;
        }
        uint8_t byte = 0;
        for (int c = 0; c < LA_CHANNELS; c++) {
            if ((cur >> (ch_pins[c] & 31)) & 1u) byte |= (uint8_t)(1u << c);
        }
        chunk[clen++] = byte;
        if (clen == sizeof chunk) { fwrite(chunk, 1, clen, f); clen = 0; }
    }
    if (clen > 0) fwrite(chunk, 1, clen, f);
    fclose(f);
    return true;
}

