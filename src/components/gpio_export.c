// Streaming GPIO / logic-analyzer file exporter (IEEE 1364 VCD, CSV, and raw binary samples)
// with pin filtering and optional fixed sample-rate resampling.
#include "components/gpio_export.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define EMU_TICK_HZ 160000000ull

bool     g_gpio_export_active = false;
uint32_t g_gpio_pin_mask      = GPIO_EXPORT_ALL_PINS;

static FILE    *vcd_fp = NULL;
static FILE    *csv_fp = NULL;
static FILE    *raw_fp = NULL;
static FILE    *raw16_fp = NULL;     // companion 1-bit/sample (8 samples/byte) file for GPIO16 when all 17 pins active
static char     raw16_path[512];
static uint32_t export_mask = GPIO_EXPORT_ALL_PINS;
static uint64_t export_rate_hz = 0;  // 0 = edge-triggered for VCD/CSV; >0 = uniform sample rate

// Current live GPIO state (all 17 pins) and last emitted VCD state
static uint32_t cur_levels = 0;
static char     cur_modes[17];
static uint32_t vcd_last_levels = 0;
static uint64_t vcd_last_ns = UINT64_MAX;
static uint32_t csv_last_levels = 0;

// Uniform sample grid state: sample k occurs at tick = (k * 160,000,000) / rate_hz
static uint64_t next_sample_idx = 0;
static uint64_t raw_samples_written = 0;
static int      pin_list[17];
static int      pin_count = 0;
static int      raw_bytes_per_sample = 1; // 1 (<=8 pins), 2 (9..16 pins, or 17 pins with GPIO16 in companion .gpio16)
static bool     raw_split_gpio16 = false;

static uint8_t  raw_buf[4096];
static size_t   raw_buf_len = 0;
static uint8_t  raw16_buf[4096];
static size_t   raw16_buf_len = 0;
static uint8_t  raw16_cur_byte = 0;
static int      raw16_bit_pos = 0;   // 0..7 (LSB-first: 8 samples per byte)
static uint64_t raw16_bytes_written = 0;

static inline uint64_t tick_to_ns(uint64_t tick)
{
    return (tick * 1000ull + 80ull) / 160ull;
}

static inline uint64_t sample_idx_to_tick(uint64_t idx)
{
    // Avoid uint64_t overflow for long captures using __uint128_t
    return (uint64_t)(((__uint128_t)idx * EMU_TICK_HZ) / export_rate_hz);
}

static inline uint32_t pack_sample_bits(uint32_t levels)
{
    if (raw_split_gpio16) {
        return levels & 0xFFFFu; // GPIO0..15 in main 16-bit stream; GPIO16 goes to companion 1-bit stream
    }
    uint32_t out = 0;
    for (int i = 0; i < pin_count; i++) {
        if ((levels >> pin_list[i]) & 1u) out |= (1u << i);
    }
    return out;
}

static void raw_buf_flush(void)
{
    if (raw_fp && raw_buf_len > 0) {
        fwrite(raw_buf, 1, raw_buf_len, raw_fp);
        raw_buf_len = 0;
    }
}

static void raw16_buf_flush(void)
{
    if (raw16_fp && raw16_buf_len > 0) {
        fwrite(raw16_buf, 1, raw16_buf_len, raw16_fp);
        raw16_bytes_written += raw16_buf_len;
        raw16_buf_len = 0;
    }
}

static void raw16_emit_repeat(int bit, uint64_t count)
{
    if (!raw16_fp || count == 0) return;
    // Finish current partial byte if any
    if (raw16_bit_pos > 0) {
        int rem = 8 - raw16_bit_pos;
        uint64_t take = (count < (uint64_t)rem) ? count : (uint64_t)rem;
        if (bit) raw16_cur_byte |= (uint8_t)(((1u << take) - 1u) << raw16_bit_pos);
        raw16_bit_pos += (int)take;
        count -= take;
        if (raw16_bit_pos == 8) {
            if (raw16_buf_len == sizeof(raw16_buf)) raw16_buf_flush();
            raw16_buf[raw16_buf_len++] = raw16_cur_byte;
            raw16_cur_byte = 0;
            raw16_bit_pos = 0;
        }
    }
    // Bulk-fill full bytes (8 samples per byte)
    uint64_t full_bytes = count >> 3;
    if (full_bytes > 0) {
        uint8_t fill = bit ? 0xFFu : 0x00u;
        while (full_bytes > 0) {
            size_t space = sizeof(raw16_buf) - raw16_buf_len;
            size_t chunk = (full_bytes < space) ? (size_t)full_bytes : space;
            memset(raw16_buf + raw16_buf_len, fill, chunk);
            raw16_buf_len += chunk;
            full_bytes -= chunk;
            if (raw16_buf_len == sizeof(raw16_buf)) raw16_buf_flush();
        }
        count &= 7ull;
    }
    // Stash trailing 1..7 bits
    if (count > 0) {
        if (bit) raw16_cur_byte |= (uint8_t)((1u << count) - 1u);
        raw16_bit_pos = (int)count;
    }
}

static void raw_emit_repeat(uint32_t levels, uint64_t count)
{
    if (!raw_fp || count == 0) return;
    raw_samples_written += count;
    uint32_t val = pack_sample_bits(levels);
    uint64_t c = count;
    if (raw_bytes_per_sample == 1) {
        uint8_t b = (uint8_t)(val & 0xFFu);
        while (c > 0) {
            size_t space = sizeof(raw_buf) - raw_buf_len;
            size_t chunk = (c < space) ? (size_t)c : space;
            memset(raw_buf + raw_buf_len, b, chunk);
            raw_buf_len += chunk;
            c -= chunk;
            if (raw_buf_len == sizeof(raw_buf)) raw_buf_flush();
        }
    } else {
        uint8_t le[2] = { (uint8_t)(val & 0xFFu), (uint8_t)((val >> 8) & 0xFFu) };
        while (c > 0) {
            if (raw_buf_len + 2 > sizeof(raw_buf)) raw_buf_flush();
            raw_buf[raw_buf_len++] = le[0];
            raw_buf[raw_buf_len++] = le[1];
            c--;
        }
    }
    if (raw_split_gpio16) {
        raw16_emit_repeat((int)((levels >> 16) & 1u), count);
    }
}

static void vcd_emit_mask_diff(uint64_t tick, uint32_t levels)
{
    if (!vcd_fp) return;
    uint32_t diff = (levels ^ vcd_last_levels) & export_mask;
    if (!diff) return;
    uint64_t ns = tick_to_ns(tick);
    if (ns != vcd_last_ns) {
        fprintf(vcd_fp, "#%llu\n", (unsigned long long)ns);
        vcd_last_ns = ns;
    }
    for (int i = 0; i < pin_count; i++) {
        int p = pin_list[i];
        if (diff & (1u << p)) {
            int lv = (int)((levels >> p) & 1u);
            fprintf(vcd_fp, "%d%c\n", lv, (char)('!' + p));
        }
    }
    vcd_last_levels = levels;
}

static void csv_emit_mask_diff(uint64_t tick, uint32_t levels)
{
    if (!csv_fp) return;
    uint32_t diff = (levels ^ csv_last_levels) & export_mask;
    if (!diff) return;
    uint64_t ns = tick_to_ns(tick);
    uint64_t us = tick / 160ull;
    for (int i = 0; i < pin_count; i++) {
        int p = pin_list[i];
        if (diff & (1u << p)) {
            int lv = (int)((levels >> p) & 1u);
            fprintf(csv_fp, "%llu,%llu,%llu,%d,%d,%c\n",
                    (unsigned long long)tick, (unsigned long long)ns, (unsigned long long)us,
                    p, lv, cur_modes[p] ? cur_modes[p] : '?');
        }
    }
    csv_last_levels = levels;
}

// Advance uniform sample grid up to (strictly before, or inclusive when inclusive=true) `tick`
// using the constant `cur_levels` that held throughout that interval.
static void advance_sample_grid(uint64_t tick, bool inclusive)
{
    if (export_rate_hz == 0) return;
    // Number of grid samples with sample_idx_to_tick(k) < tick (or <= tick if inclusive)
    // k * EMU_TICK_HZ <= tick * rate_hz  =>  k_max = floor(tick * rate_hz / EMU_TICK_HZ)
    __uint128_t num = (__uint128_t)tick * export_rate_hz;
    uint64_t target_next;
    if (inclusive) {
        target_next = (uint64_t)(num / EMU_TICK_HZ) + 1ull;
    } else {
        target_next = (num == 0) ? 0ull : (uint64_t)((num - 1u) / EMU_TICK_HZ) + 1ull;
    }
    if (target_next <= next_sample_idx) return;

    // First sample in this constant interval may differ from last emitted VCD/CSV level
    uint64_t first_tick = sample_idx_to_tick(next_sample_idx);
    vcd_emit_mask_diff(first_tick, cur_levels);
    csv_emit_mask_diff(first_tick, cur_levels);

    uint64_t count = target_next - next_sample_idx;
    if (raw_fp) {
        raw_emit_repeat(cur_levels, count);
    }
    next_sample_idx = target_next;
}

bool gpio_parse_pin_mask(const char *spec, uint32_t *out_mask)
{
    if (!spec || !*spec || !out_mask) return false;
    if (!strcmp(spec, "all") || !strcmp(spec, "ALL") || !strcmp(spec, "*")) {
        *out_mask = GPIO_EXPORT_ALL_PINS;
        return true;
    }
    uint32_t mask = 0;
    const char *p = spec;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        if ((p[0] == 'g' || p[0] == 'G') && (p[1] == 'p' || p[1] == 'P') &&
            (p[2] == 'i' || p[2] == 'I') && (p[3] == 'o' || p[3] == 'O')) {
            p += 4;
        }
        if (!isdigit((unsigned char)*p)) return false;
        char *end = NULL;
        long lo = strtol(p, &end, 10);
        if (end == p || lo < 0 || lo > 16) return false;
        p = end;
        long hi = lo;
        if (*p == '-') {
            p++;
            if ((p[0] == 'g' || p[0] == 'G') && (p[1] == 'p' || p[1] == 'P') &&
                (p[2] == 'i' || p[2] == 'I') && (p[3] == 'o' || p[3] == 'O')) {
                p += 4;
            }
            if (!isdigit((unsigned char)*p)) return false;
            hi = strtol(p, &end, 10);
            if (end == p || hi < 0 || hi > 16) return false;
            p = end;
            if (hi < lo) { long tmp = lo; lo = hi; hi = tmp; }
        }
        for (long pin = lo; pin <= hi; pin++) mask |= (1u << pin);
        if (*p && *p != ',' && *p != ' ' && *p != '\t') return false;
    }
    if (!mask) return false;
    *out_mask = mask;
    return true;
}

bool gpio_parse_rate(const char *spec, uint64_t *out_hz)
{
    if (!spec || !*spec || !out_hz) return false;
    char *end = NULL;
    double val = strtod(spec, &end);
    if (end == spec || val < 0.0) return false;
    uint64_t mult = 1;
    if (*end == 'k' || *end == 'K') { mult = 1000ull; end++; }
    else if (*end == 'm' || *end == 'M') { mult = 1000000ull; end++; }
    if ((end[0] == 'h' || end[0] == 'H') && (end[1] == 'z' || end[1] == 'Z')) end += 2;
    if (*end != '\0') return false;
    double hz_d = val * (double)mult;
    if (hz_d > (double)EMU_TICK_HZ) return false;
    uint64_t hz = (uint64_t)(hz_d + 0.5);
    if (hz > EMU_TICK_HZ) return false;
    *out_hz = hz;
    return true;
}

bool gpio_export_open(const char *vcd_path, const char *csv_path, const char *raw_path,
                      uint32_t pin_mask, uint64_t rate_hz, uint32_t init_levels)
{
    gpio_export_close(0);
    export_mask = (pin_mask & GPIO_EXPORT_ALL_PINS) ? (pin_mask & GPIO_EXPORT_ALL_PINS) : GPIO_EXPORT_ALL_PINS;
    pin_count = 0;
    for (int p = 0; p <= 16; p++) {
        if (export_mask & (1u << p)) pin_list[pin_count++] = p;
        cur_modes[p] = 'i';
    }
    raw_split_gpio16 = (pin_count == 17);
    raw_bytes_per_sample = (pin_count <= 8) ? 1 : 2;
    cur_levels = init_levels & GPIO_EXPORT_ALL_PINS;
    vcd_last_levels = cur_levels;
    csv_last_levels = cur_levels;
    vcd_last_ns = UINT64_MAX;
    next_sample_idx = 0;
    raw_samples_written = 0;
    raw_buf_len = 0;
    raw16_buf_len = 0;
    raw16_cur_byte = 0;
    raw16_bit_pos = 0;
    raw16_bytes_written = 0;
    raw16_path[0] = 0;

    // If raw export is requested without explicit rate, default to 1 MHz
    export_rate_hz = rate_hz;
    if (raw_path && *raw_path && export_rate_hz == 0) {
        export_rate_hz = 1000000ull;
    }

    if (vcd_path && *vcd_path) {
        vcd_fp = fopen(vcd_path, "w");
        if (!vcd_fp) {
            fprintf(stderr, "error: cannot open VCD file '%s' for writing\n", vcd_path);
            return false;
        }
        fputs("$version esp8266emu GPIO logic analyzer $end\n"
              "$timescale 1ns $end\n"
              "$scope module esp8266 $end\n", vcd_fp);
        for (int i = 0; i < pin_count; i++) {
            int p = pin_list[i];
            fprintf(vcd_fp, "$var wire 1 %c GPIO%d $end\n", (char)('!' + p), p);
        }
        fputs("$upscope $end\n"
              "$enddefinitions $end\n"
              "#0\n"
              "$dumpvars\n", vcd_fp);
        for (int i = 0; i < pin_count; i++) {
            int p = pin_list[i];
            fprintf(vcd_fp, "%d%c\n", (int)((cur_levels >> p) & 1u), (char)('!' + p));
        }
        fputs("$end\n", vcd_fp);
        vcd_last_ns = 0;
    }

    if (csv_path && *csv_path) {
        csv_fp = fopen(csv_path, "w");
        if (!csv_fp) {
            fprintf(stderr, "error: cannot open GPIO CSV file '%s' for writing\n", csv_path);
            gpio_export_close(0);
            return false;
        }
        fputs("tick,time_ns,time_us,pin,level,mode\n", csv_fp);
    }

    if (raw_path && *raw_path) {
        raw_fp = fopen(raw_path, "wb");
        if (!raw_fp) {
            fprintf(stderr, "error: cannot open GPIO raw file '%s' for writing\n", raw_path);
            gpio_export_close(0);
            return false;
        }
        if (raw_split_gpio16) {
            snprintf(raw16_path, sizeof(raw16_path), "%s.gpio16", raw_path);
            raw16_fp = fopen(raw16_path, "wb");
            if (!raw16_fp) {
                fprintf(stderr, "error: cannot open GPIO16 companion file '%s' for writing\n", raw16_path);
                gpio_export_close(0);
                return false;
            }
        }
    }

    g_gpio_export_active = (vcd_fp != NULL || csv_fp != NULL || raw_fp != NULL);
    return true;
}

void gpio_export_edge(uint64_t tick, int pin, int level, char mode)
{
    if (pin < 0 || pin > 16) return;
    if (!(export_mask & (1u << pin))) return;
    int lv = level ? 1 : 0;

    if (export_rate_hz > 0) {
        // Fill all uniform sample ticks strictly before this edge using the previous level
        advance_sample_grid(tick, false);
        if (lv) cur_levels |= (1u << pin); else cur_levels &= ~(1u << pin);
        cur_modes[pin] = mode;
        return;
    }

    // Edge-triggered mode (export_rate_hz == 0, full 160 MHz / 6.25 ns resolution)
    if (lv) cur_levels |= (1u << pin); else cur_levels &= ~(1u << pin);
    cur_modes[pin] = mode;

    uint64_t ns = tick_to_ns(tick);
    if (vcd_fp && ((vcd_last_levels >> pin) & 1u) != (uint32_t)lv) {
        if (lv) vcd_last_levels |= (1u << pin); else vcd_last_levels &= ~(1u << pin);
        if (ns != vcd_last_ns) {
            fprintf(vcd_fp, "#%llu\n", (unsigned long long)ns);
            vcd_last_ns = ns;
        }
        fprintf(vcd_fp, "%d%c\n", lv, (char)('!' + pin));
    }

    if (csv_fp) {
        uint64_t us = tick / 160ull;
        fprintf(csv_fp, "%llu,%llu,%llu,%d,%d,%c\n",
                (unsigned long long)tick, (unsigned long long)ns, (unsigned long long)us,
                pin, lv, mode ? mode : '?');
    }
}

void gpio_export_close(uint64_t end_tick)
{
    if (g_gpio_export_active && export_rate_hz > 0 && end_tick > 0) {
        advance_sample_grid(end_tick, true);
    }
    if (vcd_fp) {
        uint64_t ns = tick_to_ns(end_tick);
        if (end_tick > 0 && ns > vcd_last_ns) {
            fprintf(vcd_fp, "#%llu\n", (unsigned long long)ns);
        }
        fflush(vcd_fp);
        fclose(vcd_fp);
        vcd_fp = NULL;
    }
    if (csv_fp) {
        fflush(csv_fp);
        fclose(csv_fp);
        csv_fp = NULL;
    }
    if (raw16_fp) {
        if (raw16_bit_pos > 0) {
            if (raw16_buf_len == sizeof(raw16_buf)) raw16_buf_flush();
            raw16_buf[raw16_buf_len++] = raw16_cur_byte;
            raw16_cur_byte = 0;
            raw16_bit_pos = 0;
        }
        raw16_buf_flush();
        fflush(raw16_fp);
        fclose(raw16_fp);
        raw16_fp = NULL;
    }
    if (raw_fp) {
        raw_buf_flush();
        fflush(raw_fp);
        fclose(raw_fp);
        raw_fp = NULL;
        if (raw_samples_written > 0) {
            fprintf(stderr, "gpio-raw: %llu samples @ %llu Hz, %d byte/sample (",
                    (unsigned long long)raw_samples_written,
                    (unsigned long long)export_rate_hz,
                    raw_bytes_per_sample);
            if (raw_split_gpio16) {
                fprintf(stderr, "uint16 LE: GPIO0..15) + %s (%llu bytes, 8 samples/byte LSB-first: GPIO16)\n",
                        raw16_path, (unsigned long long)raw16_bytes_written);
            } else {
                if (raw_bytes_per_sample == 2) fprintf(stderr, "uint16 LE: ");
                for (int i = 0; i < pin_count; i++) {
                    fprintf(stderr, "%sbit%d=GPIO%d", i ? "," : "", i, pin_list[i]);
                }
                fprintf(stderr, ")\n");
            }
        }
    }
    g_gpio_export_active = false;
}
