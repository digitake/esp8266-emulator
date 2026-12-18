#include "components/vkz_vcd.h"
#include "components/vkz.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *vkz_channel_name(int id, char buf[24])
{
    if (id >= 0 && id <= 16) snprintf(buf, 24, "GPIO%d", id);
    else if (id >= 17 && id <= 48) snprintf(buf, 24, "HC595_Q%d", id - 17);
    else if (id == 49) snprintf(buf, 24, "HC595_OE");
    else if (id >= 50 && id <= 57) snprintf(buf, 24, "PCF_P%d", id - 50);
    else snprintf(buf, 24, "CH%d", id);
    return buf;
}

static int name_to_id(const char *scope, const char *name)
{
    int n;
    if (!strncmp(name, "GPIO", 4) && isdigit((unsigned char)name[4])) { n = atoi(name + 4); if (n <= 16) return n; }
    if (!strncmp(name, "HC595_Q", 7)) { n = atoi(name + 7); if (n < 32) return 17 + n; }
    if (!strcmp(name, "HC595_OE")) return 49;
    if (!strncmp(name, "PCF_P", 5)) { n = atoi(name + 5); if (n < 8) return 50 + n; }
    if (scope && !strcmp(scope, "hc595")) {
        if (name[0] == 'Q' && isdigit((unsigned char)name[1])) { n = atoi(name + 1); if (n < 32) return 17 + n; }
        if (!strcmp(name, "OE")) return 49;
    }
    if (scope && !strcmp(scope, "pcf8574") && name[0] == 'P' && isdigit((unsigned char)name[1])) { n = atoi(name + 1); if (n < 8) return 50 + n; }
    return -1;
}

/* ------------------------------------------------------------------ VKZ -> VCD */
static void vcd_id(int i, char *out)   /* printable ASCII 33..126, base 94 */
{
    int k = 0;
    do { out[k++] = (char)(33 + i % 94); i = i / 94 - 1; } while (i >= 0);
    out[k] = 0;
}

typedef struct { char *p; size_t n, cap; } Buf;
static void bput(Buf *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2 + 65536; b->p = realloc(b->p, b->cap); }
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
static void bprintf(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void bprintf(Buf *b, const char *fmt, ...)
{
    char t[256]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(t, sizeof t, fmt, ap); va_end(ap);
    if (n > 0) bput(b, t, (size_t)n);
}

char *vkz_to_vcd(const uint8_t *vkz, size_t len, size_t *out_len)
{
    size_t rawn; int N; uint32_t rate;
    uint8_t ids[256];
    uint8_t *raw = vkz_decode_raw(vkz, len, &rawn, &N, &rate, ids);
    if (!raw) return NULL;
    if (!rate) rate = 1000000;
    Buf b = {0};
    bprintf(&b, "$version vkz1 $end\n$timescale 1ns $end\n$scope module esp8266 $end\n");
    for (int c = 0; c < N; c++) {
        char id[8], nm[24]; vcd_id(c, id);
        bprintf(&b, "$var wire 1 %s %s $end\n", id, vkz_channel_name(ids[c], nm));
    }
    bprintf(&b, "$upscope $end\n$enddefinitions $end\n");
    size_t blocks = rawn / (size_t)N;
    uint8_t *cur = calloc((size_t)N, 1);   /* last emitted level per channel */
    int first = 1;
    uint64_t last_ns = ~0ull;
    for (size_t blk = 0; blk < blocks; blk++) {
        const uint8_t *r = raw + blk * (size_t)N;
        if (!first) {   /* fast skip: block constant and equal to current levels */
            int same = 1;
            for (int c = 0; c < N && same; c++) same = r[c] == (cur[c] ? 0xFF : 0x00);
            if (same) continue;
        }
        for (int k = 0; k < 8; k++) {
            uint64_t frame = blk * 8 + (size_t)k;
            uint64_t ns = (uint64_t)((long double)frame * 1e9L / rate + 0.5L);
            int any = 0;
            for (int c = 0; c < N; c++) {
                int lv = r[c] >> k & 1;
                if (first || lv != cur[c]) {
                    if (!any) {
                        if (first) bprintf(&b, "#0\n$dumpvars\n");
                        else if (ns != last_ns) bprintf(&b, "#%llu\n", (unsigned long long)ns);
                        any = 1;
                    }
                    char id[8]; vcd_id(c, id);
                    bprintf(&b, "%d%s\n", lv, id);
                    cur[c] = (uint8_t)lv;
                }
            }
            if (first) { bprintf(&b, "$end\n"); first = 0; last_ns = 0; }
            else if (any) last_ns = ns;
        }
    }
    uint64_t end_ns = (uint64_t)((long double)(blocks * 8) * 1e9L / rate + 0.5L);
    if (end_ns > last_ns || last_ns == ~0ull) bprintf(&b, "#%llu\n", (unsigned long long)end_ns);
    free(cur); free(raw);
    *out_len = b.n;
    return b.p;
}

/* ------------------------------------------------------------------ VCD -> VKZ */
typedef struct { uint64_t t; int ch; int v; } Ev;

static uint64_t gcd64(uint64_t a, uint64_t b) { while (b) { uint64_t t = a % b; a = b; b = t; } return a; }

static void set_range(uint8_t *raw, int N, int c, uint64_t a, uint64_t b)   /* set frames [a,b) of channel c */
{
    while (a < b && (a & 7)) { raw[(a >> 3) * (uint64_t)N + c] |= (uint8_t)(1u << (a & 7)); a++; }
    while (a + 8 <= b) { raw[(a >> 3) * (uint64_t)N + c] = 0xFF; a += 8; }
    while (a < b) { raw[(a >> 3) * (uint64_t)N + c] |= (uint8_t)(1u << (a & 7)); a++; }
}

#define FAIL(...) do { if (err) snprintf(err, err_len, __VA_ARGS__); goto fail; } while (0)

uint8_t *vcd_to_vkz(const char *vcd, size_t len, uint32_t rate_hz, size_t *out_len, char *err, size_t err_len)
{
    char (*vid)[16] = NULL; int *vch = NULL; int nvar = 0; uint8_t ids[256];
    Ev *ev = NULL; size_t nev = 0, capev = 0;
    uint8_t *raw = NULL, *res = NULL;
    double tscale = 1e-9;
    uint64_t tmax = 0;
    vid = malloc(256 * sizeof *vid); vch = malloc(256 * sizeof *vch);
    char scopes[16][32]; int nscope = 0;
    const char *p = vcd, *end = vcd + len;
    int in_defs = 1;
    char tok[256];
    uint64_t now = 0;
    int next_unnamed = 64;
    #define NEXT() ({ while (p < end && isspace((unsigned char)*p)) p++; const char *s_ = p; while (p < end && !isspace((unsigned char)*p)) p++; \
        size_t l_ = (size_t)(p - s_); if (l_ >= sizeof tok) l_ = sizeof tok - 1; memcpy(tok, s_, l_); tok[l_] = 0; l_; })
    while (NEXT()) {
        if (in_defs) {
            if (!strcmp(tok, "$timescale")) {
                char a[64] = "", u[32] = ""; NEXT(); snprintf(a, sizeof a, "%s", tok);
                char *ue; double mag = strtod(a, &ue);
                if (*ue) snprintf(u, sizeof u, "%s", ue); else { NEXT(); snprintf(u, sizeof u, "%s", tok); }
                double m = !strcmp(u, "s") ? 1 : !strcmp(u, "ms") ? 1e-3 : !strcmp(u, "us") ? 1e-6 : !strcmp(u, "ns") ? 1e-9 : !strcmp(u, "ps") ? 1e-12 : !strcmp(u, "fs") ? 1e-15 : 0;
                if (m == 0 || mag <= 0) FAIL("unsupported $timescale '%s %s'", a, u);
                tscale = mag * m;
                while (NEXT() && strcmp(tok, "$end")) {}
            } else if (!strcmp(tok, "$scope")) {
                NEXT(); NEXT();   /* type, name */
                if (nscope < 16) snprintf(scopes[nscope++], 32, "%s", tok);
                while (NEXT() && strcmp(tok, "$end")) {}
            } else if (!strcmp(tok, "$upscope")) {
                if (nscope) nscope--;
                while (NEXT() && strcmp(tok, "$end")) {}
            } else if (!strcmp(tok, "$var")) {
                char type[32], id[16], name[64]; int width;
                NEXT(); snprintf(type, sizeof type, "%s", tok);
                NEXT(); width = atoi(tok);
                NEXT(); snprintf(id, sizeof id, "%s", tok);
                NEXT(); snprintf(name, sizeof name, "%s", tok);
                while (NEXT() && strcmp(tok, "$end")) {}   /* optional bit range */
                if (width != 1) continue;
                if (nvar >= 256) FAIL("more than 256 one-bit signals");
                int cid = name_to_id(nscope ? scopes[nscope - 1] : NULL, name);
                for (int i = 0; i < nvar; i++) if (cid >= 0 && ids[i] == cid) cid = -1;
                if (cid < 0) { cid = next_unnamed++; if (cid > 255) FAIL("too many signals"); }
                ids[nvar] = (uint8_t)cid; snprintf(vid[nvar], 16, "%s", id); vch[nvar] = nvar; nvar++;
            } else if (!strcmp(tok, "$enddefinitions")) {
                while (NEXT() && strcmp(tok, "$end")) {}
                in_defs = 0;
            } else if (tok[0] == '$') {
                while (NEXT() && strcmp(tok, "$end")) {}   /* $date, $version, $comment ... */
            }
            continue;
        }
        if (tok[0] == '#') {
            now = strtoull(tok + 1, NULL, 10);
            if (now > tmax) tmax = now;
        } else if (tok[0] == '$') {
            /* $dumpvars / $end etc.: changes inside are parsed as normal tokens */
        } else if (tok[0] == 'b' || tok[0] == 'B' || tok[0] == 'r' || tok[0] == 'R') {
            NEXT();   /* vector or real value: skip its id */
        } else if (strchr("01xXzZuUwWlLhH-", tok[0]) && tok[1]) {
            int v = tok[0] == '1' || tok[0] == 'h' || tok[0] == 'H';
            int found = -1;
            for (int i = 0; i < nvar; i++) if (!strcmp(vid[i], tok + 1)) { found = i; break; }
            if (found < 0) continue;
            if (nev == capev) { capev = capev ? capev * 2 : 1 << 16; ev = realloc(ev, capev * sizeof *ev); }
            ev[nev++] = (Ev){ now, found, v };
        }
    }
    if (nvar == 0) FAIL("no one-bit signals found in the VCD");
    {
        double secs_per_unit = tscale;
        if (rate_hz == 0) {
            uint64_t g = 0, prev = 0;
            for (size_t i = 0; i < nev; i++) { if (ev[i].t != prev) { g = gcd64(g, ev[i].t - prev); prev = ev[i].t; } }
            if (tmax > prev) g = gcd64(g, tmax - prev);
            if (g == 0) g = 1;
            double r = 1.0 / ((double)g * secs_per_unit);
            if (r > 4e9) FAIL("timestamps are too fine to derive a rate; pass a sample rate");
            rate_hz = (uint32_t)(r + 0.5);
            if (rate_hz == 0) FAIL("derived sample rate is below 1 Hz; pass a sample rate");
        }
        double frames_per_unit = secs_per_unit * (double)rate_hz;
        #define FRAME_OF(t) ((uint64_t)ceil((double)(t) * frames_per_unit - 1e-6))
        uint64_t last_ev = nev ? FRAME_OF(ev[nev - 1].t) + 1 : 0;   /* a trailing #T with no change just marks the end */
        uint64_t nframes = FRAME_OF(tmax) > last_ev ? FRAME_OF(tmax) : last_ev;
        if (nframes == 0) nframes = 1;
        if (nframes > (1ull << 29)) FAIL("capture would be %llu frames at %u Hz; pass a lower sample rate", (unsigned long long)nframes, rate_hz);
        size_t blocks = (nframes + 7) / 8;
        raw = calloc(blocks * (size_t)nvar + 1, 1);
        uint8_t lv[256] = {0}; uint64_t since[256] = {0};
        for (size_t i = 0; i < nev; i++) {
            int c = ev[i].ch; uint64_t k = FRAME_OF(ev[i].t);
            if (lv[c] != ev[i].v) {
                if (lv[c]) set_range(raw, nvar, c, since[c], k);
                lv[c] = (uint8_t)ev[i].v; since[c] = k;
            }
        }
        for (int c = 0; c < nvar; c++) if (lv[c]) set_range(raw, nvar, c, since[c], blocks * 8);
        res = vkz_encode_raw(raw, blocks * (size_t)nvar, nvar, rate_hz, ids, out_len);
        if (!res) FAIL("encoder failed");
    }
fail:
    free(vid); free(vch); free(ev); free(raw);
    return res;
}

/* ------------------------------------------------------------------ Saleae CSV -> VKZ */
/* "Time [s],Channel 0,Channel 1,..." with one row per value change (Saleae Logic digital export). */
static const double csv_rates[] = { 1, 1.25, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 12, 16, 24, 32, 48 };

uint8_t *csv_to_vkz(const char *csv, size_t len, uint32_t rate_hz, size_t *out_len, char *err, size_t err_len)
{
    double *tt = NULL; uint8_t *lv = NULL, *raw = NULL, *res = NULL;
    size_t nrow = 0, cap = 0;
    int N = 0; uint8_t ids[256];
    const char *p = csv, *end = csv + len;
    /* header */
    const char *eol = memchr(p, '\n', (size_t)(end - p));
    if (!eol) FAIL("CSV has no data rows");
    {
        char hdr[4096]; size_t hl = (size_t)(eol - p); if (hl >= sizeof hdr) hl = sizeof hdr - 1;
        memcpy(hdr, p, hl); hdr[hl] = 0;
        char *save = hdr, *fld; int col = 0;
        for (int more = 1; more;) {
            fld = save; char *comma = strchr(save, ',');
            if (comma) { *comma = 0; save = comma + 1; } else more = 0;
            if (col++ == 0) continue;   /* time column */
            if (N >= 256) FAIL("more than 256 channels");
            while (*fld == ' ' || *fld == '"') fld++;
            size_t l = strlen(fld); while (l && (fld[l - 1] == '"' || fld[l - 1] == '\r' || fld[l - 1] == ' ')) fld[--l] = 0;
            int cid = name_to_id(NULL, fld);
            for (int i = 0; i < N; i++) if (cid >= 0 && ids[i] == cid) cid = -1;
            if (cid < 0) { cid = N; for (int i = 0; i < N; i++) if (ids[i] == cid) { cid = 64 + N; break; } }
            ids[N++] = (uint8_t)cid;
        }
        if (N < 1) FAIL("CSV header has no channel columns");
    }
    p = eol + 1;
    size_t capl = 0;   /* levels: N bytes per row */
    while (p < end) {
        while (p < end && (*p == '\n' || *p == '\r')) p++;
        if (p >= end) break;
        char *e1; double t = strtod(p, &e1);
        if (e1 == p) FAIL("row %zu: bad time", nrow + 2);
        if (nrow == cap) { cap = cap ? cap * 2 : 1 << 16; tt = realloc(tt, cap * sizeof *tt); }
        if (nrow * (size_t)N + (size_t)N > capl) { capl = cap * (size_t)N; lv = realloc(lv, capl); }
        p = e1;
        for (int c = 0; c < N; c++) {
            if (p >= end || *p != ',') FAIL("row %zu: expected %d channel values", nrow + 2, N);
            p++;
            while (p < end && *p == ' ') p++;
            lv[nrow * (size_t)N + c] = (uint8_t)(*p == '1');
            while (p < end && *p != ',' && *p != '\n' && *p != '\r') p++;
        }
        tt[nrow++] = t;
    }
    if (nrow == 0) FAIL("CSV has no data rows");
    for (size_t i = 1; i < nrow; i++) if (tt[i] < tt[i - 1]) FAIL("row %zu: time goes backwards", i + 2);
    {
        double t0 = tt[0];
        if (rate_hz == 0) {   /* lowest common Saleae-style rate on whose grid every timestamp lies (timestamps are rounded to 1 ns) */
            double best = 0;
            for (int e = 3; e <= 9 && !best; e++)
                for (size_t m = 0; m < sizeof csv_rates / sizeof *csv_rates && !best; m++) {
                    double f = csv_rates[m] * pow(10, e), tol = 0.6e-9 * f + 1e-6;
                    int ok = 1;
                    for (size_t i = 0; i < nrow && ok; i++) { double x = (tt[i] - t0) * f; if (fabs(x - floor(x + 0.5)) > tol) ok = 0; }
                    if (ok) best = f;
                }
            if (!best) FAIL("timestamps do not fit a common sample rate; pass the sample rate");
            rate_hz = (uint32_t)(best + 0.5);
        }
        double f = (double)rate_hz;
        uint64_t last = (uint64_t)floor((tt[nrow - 1] - t0) * f + 0.5);
        uint64_t nframes = last + 1;
        if (nframes > (1ull << 29)) FAIL("capture would be %llu frames at %u Hz; pass a lower sample rate", (unsigned long long)nframes, rate_hz);
        size_t blocks = (nframes + 7) / 8;
        raw = calloc(blocks * (size_t)N + 1, 1);
        uint8_t cur[256] = {0}; uint64_t since[256] = {0};
        for (size_t i = 0; i < nrow; i++) {
            uint64_t k = (uint64_t)floor((tt[i] - t0) * f + 0.5);
            for (int c = 0; c < N; c++) {
                uint8_t v = lv[i * (size_t)N + c];
                if (v == cur[c]) continue;
                if (cur[c]) set_range(raw, N, c, since[c], k);
                cur[c] = v; since[c] = k;
            }
        }
        for (int c = 0; c < N; c++) if (cur[c]) set_range(raw, N, c, since[c], blocks * 8);
        res = vkz_encode_raw(raw, blocks * (size_t)N, N, rate_hz, ids, out_len);
        if (!res) FAIL("encoder failed");
    }
fail:
    free(tt); free(lv); free(raw);
    return res;
}
