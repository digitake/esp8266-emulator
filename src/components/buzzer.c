#include "soc_internal.h"
#include <math.h>
#include "components/gpio.h"
#include "components/buzzer.h"

// ---- Virtual Buzzer Module (Active + Passive, up to 4 concurrent) ----
typedef struct {
    buzzer_cfg_t cfg;
    int          last_lv;
    uint64_t     last_edge_tick;
    uint64_t     hi_ticks;
    uint64_t     lo_ticks;
    double       meas_freq;
    double       meas_duty;
    double       phase;
    bool         sounding;
} buzzer_state_t;

static buzzer_state_t g_buzz[MAX_BUZZERS];
static bool g_buzz_inited = false;

static void buzz_ensure_init(void)
{
    if (g_buzz_inited) return;
    g_buzz_inited = true;
    static const int DEF_PINS[MAX_BUZZERS] = { 15, 12, 13, 14 };
    for (int i = 0; i < MAX_BUZZERS; i++) {
        g_buzz[i].cfg.enabled = false;
        g_buzz[i].cfg.type = (i == 0) ? BUZZ_ACTIVE : BUZZ_PASSIVE;
        g_buzz[i].cfg.pin = DEF_PINS[i];
        g_buzz[i].cfg.active_high = true;
        g_buzz[i].cfg.active_freq = 2300; // classic active piezo buzzer resonant freq
        g_buzz[i].meas_duty = 0.5;
    }
}

void soc_buzzer_get_config(int idx, buzzer_cfg_t *out)
{
    buzz_ensure_init();
    if (!out) return;
    if (idx < 0 || idx >= MAX_BUZZERS) idx = 0;
    *out = g_buzz[idx].cfg;
}

void soc_buzzer_set_config(int idx, const buzzer_cfg_t *cfg)
{
    buzz_ensure_init();
    if (!cfg || idx < 0 || idx >= MAX_BUZZERS) return;
    g_buzz[idx].cfg = *cfg;
    if (g_buzz[idx].cfg.pin < 0) g_buzz[idx].cfg.pin = 0;
    if (g_buzz[idx].cfg.pin > 16) g_buzz[idx].cfg.pin = 16;
    if (g_buzz[idx].cfg.active_freq < 100) g_buzz[idx].cfg.active_freq = 100;
    if (g_buzz[idx].cfg.active_freq > 16000) g_buzz[idx].cfg.active_freq = 16000;
    g_buzz[idx].last_lv = (int)((level_now >> g_buzz[idx].cfg.pin) & 1u);
    g_buzz[idx].last_edge_tick = 0;
    g_buzz[idx].hi_ticks = 0;
    g_buzz[idx].lo_ticks = 0;
    g_buzz[idx].meas_freq = 0.0;
    g_buzz[idx].sounding = false;
}

void soc_buzzer_step(uint32_t lv)
{
    if (!g_buzz_inited) return;
    for (int i = 0; i < MAX_BUZZERS; i++) {
        buzzer_state_t *b = &g_buzz[i];
        if (!b->cfg.enabled) { b->sounding = false; continue; }
        int nl = (int)((lv >> b->cfg.pin) & 1u);
        if (b->cfg.type == BUZZ_ACTIVE) {
            b->last_lv = nl;
            b->sounding = ((nl != 0) == b->cfg.active_high);
        } else {
            if (nl != b->last_lv) {
                uint64_t now = E.tick;
                if (b->last_edge_tick > 0 && now > b->last_edge_tick) {
                    uint64_t dt = now - b->last_edge_tick;
                    if (nl == 0) b->hi_ticks = dt;
                    else         b->lo_ticks = dt;
                    uint64_t per = b->hi_ticks + b->lo_ticks;
                    if (per > 0 && b->hi_ticks > 0 && b->lo_ticks > 0) {
                        double f = 160000000.0 / (double)per;
                        double d = (double)b->hi_ticks / (double)per;
                        if (d < 0.05) d = 0.05;
                        if (d > 0.95) d = 0.95;
                        b->meas_freq = f;
                        b->meas_duty = d;
                    }
                }
                b->last_edge_tick = now;
                b->last_lv = nl;
            }
        }
    }
}

int soc_buzzer_current_hz(int idx)
{
    if (!g_buzz_inited || idx < 0 || idx >= MAX_BUZZERS || !emu_is_loaded() || emu_is_paused()) return 0;
    buzzer_state_t *b = &g_buzz[idx];
    if (!b->cfg.enabled) return 0;
    if (b->cfg.type == BUZZ_ACTIVE) {
        return ((b->last_lv != 0) == b->cfg.active_high) ? b->cfg.active_freq : 0;
    }
    uint64_t now = E.tick;
    if (b->last_edge_tick > 0 && now >= b->last_edge_tick &&
        (now - b->last_edge_tick) < 8000000ull &&
        b->meas_freq >= 20.0 && b->meas_freq <= 18000.0) {
        return (int)(b->meas_freq + 0.5);
    }
    return 0;
}

bool soc_buzzer_any_sounding(void)
{
    if (!g_buzz_inited || !emu_is_loaded() || emu_is_paused()) return false;
    uint64_t now = E.tick;
    for (int i = 0; i < MAX_BUZZERS; i++) {
        buzzer_state_t *b = &g_buzz[i];
        if (!b->cfg.enabled) continue;
        if (b->cfg.type == BUZZ_ACTIVE) {
            if (((b->last_lv != 0) == b->cfg.active_high)) return true;
        } else {
            if (b->last_edge_tick > 0 && now >= b->last_edge_tick &&
                (now - b->last_edge_tick) < 8000000ull &&
                b->meas_freq >= 20.0 && b->meas_freq <= 18000.0)
                return true;
        }
    }
    return false;
}

void soc_buzzer_mix_audio(int16_t *dst, int samples, int sample_rate)
{
    if (!dst || samples <= 0 || sample_rate <= 0) return;
    memset(dst, 0, (size_t)samples * sizeof(int16_t));
    if (!g_buzz_inited || !emu_is_loaded() || emu_is_paused()) return;

    uint64_t now = E.tick;
    double freqs[MAX_BUZZERS] = { 0 };
    double dutys[MAX_BUZZERS] = { 0.5, 0.5, 0.5, 0.5 };
    int active_n = 0;

    for (int i = 0; i < MAX_BUZZERS; i++) {
        buzzer_state_t *b = &g_buzz[i];
        if (!b->cfg.enabled) continue;
        if (b->cfg.type == BUZZ_ACTIVE) {
            if ((b->last_lv != 0) == b->cfg.active_high) {
                freqs[i] = (double)b->cfg.active_freq;
                dutys[i] = 0.5;
                active_n++;
            }
        } else {
            if (b->last_edge_tick > 0 && now >= b->last_edge_tick &&
                (now - b->last_edge_tick) < 8000000ull &&
                b->meas_freq >= 20.0 && b->meas_freq <= 18000.0) {
                freqs[i] = b->meas_freq;
                dutys[i] = b->meas_duty;
                active_n++;
            }
        }
    }
    if (active_n == 0) return;

    double inv_sr = 1.0 / (double)sample_rate;
    for (int s = 0; s < samples; s++) {
        int32_t acc = 0;
        for (int i = 0; i < MAX_BUZZERS; i++) {
            if (freqs[i] <= 0.0) continue;
            buzzer_state_t *b = &g_buzz[i];
            b->phase += freqs[i] * inv_sr;
            if (b->phase >= 1.0) b->phase -= floor(b->phase);
            acc += (b->phase < dutys[i]) ? 4200 : -4200;
        }
        if (acc > 32767) acc = 32767;
        if (acc < -32768) acc = -32768;
        dst[s] = (int16_t)acc;
    }
}

