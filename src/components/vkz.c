/*
 * VKZ1 waveform compression (prototype). Interpretation of the spec: tools/vkz/README.md.
 * Input/output are the bit-packed --gpio-raw layout (N bytes per 8-sample block).
 */
#include "components/vkz.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LRU_N 16      /* [GUESS] one MTF list, "LRU k" = first k entries */
#ifndef REPS
#define REPS 32       /* 001XXXXX = slot in LRU of last 32 distinct (len,dist) LZ pairs; slot 0 also has run ops */
#endif
#define REPA (REPS > 0 ? REPS : 1)
#define MAXD 256
#define LZ_MIN 2      /* [GUESS] explicit LZ length = L+2 (2..65) */
#define REP_MIN 2     /* rep length = L+2 (2..17) */

static int NCH;       /* channel count of the capture being coded */
static int B;          /* bytes per symbol (frame) */
static uint8_t *hist;  /* all symbols so far */
static size_t nhist;

typedef struct {
    uint8_t s[LRU_N][32];
    int rep[REPA], replen[REPA];
} State;

static void st_init(State *st) {
    memset(st, 0, sizeof *st);
    for (int i = 0; i < LRU_N; i++) st->s[i][0] = (uint8_t)i;
    for (int i = 0; i < REPS; i++) { st->rep[i] = 1; st->replen[i] = 2; }
}
static int lru_find(State *st, const uint8_t *sym) {
    for (int i = 0; i < LRU_N; i++) if (!memcmp(st->s[i], sym, B)) return i;
    return -1;
}
static void lru_front(State *st, int idx, const uint8_t *sym) { /* idx<0: insert */
    int j = idx < 0 ? LRU_N - 1 : idx;
    memmove(st->s[1], st->s[0], (size_t)j * 32);
    memset(st->s[0], 0, 32);
    memcpy(st->s[0], sym, B);
}
static void rep_front(State *st, int slot, int dist, int len) {
    if (REPS == 0) return;
    int j = slot < 0 ? REPS - 1 : slot;
    memmove(&st->rep[1], &st->rep[0], (size_t)j * sizeof(int));
    memmove(&st->replen[1], &st->replen[0], (size_t)j * sizeof(int));
    st->rep[0] = dist; st->replen[0] = len;
}
static int rep_find(State *st, int dist, int len) {
    for (int s = 0; s < REPS; s++) if (st->rep[s] == dist && st->replen[s] == len) return s;
    return -1;
}

/* LRU byte patterns: prefix, count, bits each, size */
typedef struct { int pre, prebits, cnt, bits; } Pat;
static const Pat pats[] = {
    {0x1, 2, 6, 1}, /* 01ABCDEF */
    {0x1, 3, 5, 1}, /* 001ABCDE */
    {0x1, 4, 4, 1}, /* 0001ABCD */
    {0x2, 2, 3, 2}, /* 10AABBCC */
    {0x3, 2, 2, 3}, /* 11AAABBB */
    {0x0, 4, 1, 4}, /* 0000AAAA */
};
#define NPAT 6

/* ---------------- encoder ---------------- */
static uint8_t *out; static size_t nout, capout;
static void put(int b) {
    if (nout == capout) { capout = capout ? capout * 2 : 1 << 20; out = realloc(out, capout); }
    out[nout++] = (uint8_t)b;
}

int vkz_tune_rep = 3, vkz_tune_lz = 10, vkz_tune_gap = 0;

static int match_len(size_t i, size_t total, int d, int max) {
    int l = 0;
    while (l < max && i + l < total && !memcmp(hist + (i + l) * B, hist + (i + l - d) * B, B)) l++;
    return l;
}

/* try to pack as many symbols as possible at position i with the LRU; returns count, fills byte */
static int try_pack(State *st, size_t i, size_t total, int *byte, int *which) {
    int best = 0, bw = -1, bb = 0;
    for (int p = 0; p < NPAT; p++) {
        const Pat *pt = &pats[p];
        if (i + pt->cnt > total && pt->cnt > 1 && p < 5) { /* need exactly cnt syms */
            if (i + pt->cnt > total) continue;
        }
        if (i + pt->cnt > total) continue;
        State t = *st; int v = 0, ok = 1;
        int size = 1 << pt->bits;
        for (int k = 0; k < pt->cnt; k++) {
            const uint8_t *sym = hist + (i + k) * B;
            int idx = lru_find(&t, sym);
            if (idx < 0 || idx >= size) { ok = 0; break; }
            v = (v << pt->bits) | idx;
            lru_front(&t, idx, sym);
        }
        if (ok && pt->cnt > best) {
            best = pt->cnt; bw = p;
            bb = (pt->pre << (8 - pt->prebits)) | v;
        }
    }
    *byte = bb; *which = bw;
    return best;
}

typedef struct { State st; size_t i; uint8_t lrubuf[64]; int nlru; uint8_t rawbuf[63 * 32]; int nraw; } Enc;

/* Encode frames from e->i until at least `stop` (an op may run past it, never past `total`). Pending LRU/RAW runs stay in e. */
static void enc_run(Enc *e, size_t base, size_t total, size_t stop) {
    State st = e->st;
    size_t i = e->i;
    uint8_t *lrubuf = e->lrubuf; int nlru = e->nlru;
    uint8_t *rawbuf = e->rawbuf; int nraw = e->nraw;
#define FLUSH_LRU() do { if (nlru) { put(0xC0 | (nlru - 1)); for (int q = 0; q < nlru; q++) put(lrubuf[q]); nlru = 0; } } while (0)
#define FLUSH_RAW() do { if (nraw) { put(0x80 | (nraw - 1)); for (int q = 0; q < nraw; q++) for (int z = 0; z < B; z++) put(rawbuf[q * B + z]); nraw = 0; } } while (0)
    while (i < stop) {
        /* slot 0 run (0000xxxx / 0001xxxx+VLQ) and best other slot (001xxxxx) */
        int bl = 0, bd = 0, bslot = -1;
        int maxl = (int)(total - i) < 65 ? (int)(total - i) : 65;
        size_t run0 = 0; int l0 = st.replen[0], d0 = st.rep[0];
        if (REPS > 0) {
            size_t pos = i;
            while (pos + l0 <= total && (size_t)d0 <= pos - base && match_len(pos, total, d0, l0) == l0) { run0++; pos += l0; }
        }
        for (int s = 1; s < REPS; s++) {
            int d = st.rep[s], l = st.replen[s];
            if ((size_t)d > i - base || l > maxl || l <= bl) continue;
            if (match_len(i, total, d, l) == l) { bl = l; bd = d; bslot = s; }
        }
        int ll = 0, ld = 0;
        int maxd = (i - base) < MAXD ? (int)(i - base) : MAXD;
        for (int d = 1; d <= maxd; d++) {
            if (memcmp(hist + i * B, hist + (i - d) * B, B)) continue;
            int l = match_len(i, total, d, maxl);
            if (l > ll) { ll = l; ld = d; if (l == maxl) break; }
        }
        size_t cov0 = run0 * (size_t)l0;
        if (cov0 >= (size_t)vkz_tune_rep && cov0 >= (size_t)bl && cov0 + vkz_tune_gap >= (size_t)ll) {
            FLUSH_LRU(); FLUSH_RAW();
            if (run0 <= 16) put((int)run0 - 1);
            else {
                size_t v = run0 - 17; put(0x10 | (int)(v & 15));
                v >>= 4;
                do { put((int)(v & 127) | (v > 127 ? 128 : 0)); v >>= 7; } while (v);
            }
            i += cov0;
            continue;
        }
        if (bl >= vkz_tune_rep && bl + vkz_tune_gap >= ll) {
            FLUSH_LRU(); FLUSH_RAW();
            put(0x20 | bslot);
            rep_front(&st, bslot, bd, bl);
            i += bl;
            continue;
        }
        if (ll >= vkz_tune_lz) {
            FLUSH_LRU(); FLUSH_RAW();
            put(0x40 | (ll - LZ_MIN)); put(ld - 1);
            rep_front(&st, rep_find(&st, ld, ll), ld, ll);
            i += ll;
            continue;
        }
        int byte, which;
        int n = try_pack(&st, i, total, &byte, &which);
        if (n) {
            FLUSH_RAW();
            if (nlru == 64) FLUSH_LRU();
            lrubuf[nlru++] = (uint8_t)byte;
            for (int k = 0; k < n; k++) {
                const uint8_t *sym = hist + (i + k) * B;
                lru_front(&st, lru_find(&st, sym), sym);
            }
            i += n;
        } else {
            FLUSH_LRU();
            if (nraw == 63) FLUSH_RAW();
            memcpy(rawbuf + nraw * B, hist + i * B, B); nraw++;
            lru_front(&st, -1, hist + i * B);
            i++;
        }
    }
    e->st = st; e->i = i; e->nlru = nlru; e->nraw = nraw;
}

int vkz_tune_win = 256;   /* frames per bit-packed-fallback decision window (multiple of 8; 0 = never use the fallback) */

static size_t enc_pending(const Enc *e) { return (size_t)e->nlru + (size_t)e->nraw * B + (e->nlru ? 1 : 0) + (e->nraw ? 1 : 0); }
static void enc_flush(Enc *e) {
    if (e->nlru) { put(0xC0 | (e->nlru - 1)); for (int q = 0; q < e->nlru; q++) put(e->lrubuf[q]); e->nlru = 0; }
    if (e->nraw) { put(0x80 | (e->nraw - 1)); for (int q = 0; q < e->nraw; q++) for (int z = 0; z < B; z++) put(e->rawbuf[q * B + z]); e->nraw = 0; }
}

/* 10111111 + (blocks-1) + blocks*NCH bytes in the --gpio-raw layout (byte per channel = 8 frames, LSB first) */
static size_t pk_cnt_pos = 0, pk_end = (size_t)-1; static int pk_blocks = 0;   /* last packed op, so adjacent windows share one header */
static void put_packed(size_t a, int blocks) {
    if (pk_end == nout && pk_blocks + blocks <= 256) { pk_blocks += blocks; out[pk_cnt_pos] = (uint8_t)(pk_blocks - 1); }
    else { put(0xBF); pk_cnt_pos = nout; put(blocks - 1); pk_blocks = blocks; }
    for (int blk = 0; blk < blocks; blk++)
        for (int c = 0; c < NCH; c++) {
            int v = 0;
            for (int k = 0; k < 8; k++)
                if (hist[(a + (size_t)blk * 8 + k) * B + (c >> 3)] >> (c & 7) & 1) v |= 1 << k;
            put(v);
        }
    pk_end = nout;
}

static void encode_range(State *stp, size_t base, size_t start, size_t total) {
    Enc *e = malloc(sizeof *e), *t = malloc(sizeof *t);
    pk_end = (size_t)-1;
    e->st = *stp; e->i = start; e->nlru = e->nraw = 0;
    size_t W = (size_t)(vkz_tune_win & ~7);
    if (W > 2048) W = 2048;
    while (e->i < total) {
        size_t a = e->i;
        if (W && total - a >= W && NCH > 0) {
            size_t before = nout;
            *t = *e;
            enc_run(t, base, total, a + W);
            size_t n1 = (nout - before) + enc_pending(t) - enc_pending(e), cov = t->i - a;
            size_t n2 = 2 + (W / 8) * (size_t)NCH;
            if (n2 * cov < n1 * W) {            /* packed beats LRU/LZ here: drop the dry run */
                nout = before;
                enc_flush(e);
                put_packed(a, (int)(W / 8));
                e->i = a + W;
            } else *e = *t;                      /* keep the dry run's output */
            continue;
        }
        enc_run(e, base, total, total);
    }
    enc_flush(e);
    *stp = e->st;
    free(e); free(t);
}

/* chunking experiment: frames per chunk (0 = whole capture); indep = reset LRU/slots/window per chunk */
size_t vkz_chunk_frames = 0; int vkz_chunk_indep = 0;
static void encode(size_t total) {
    State st; st_init(&st);
    size_t step = vkz_chunk_frames ? vkz_chunk_frames : total;
    for (size_t a = 0; a < total; a += step) {
        size_t b = a + step < total ? a + step : total;
        if (vkz_chunk_indep) st_init(&st);
        encode_range(&st, vkz_chunk_indep ? a : 0, a, b);
    }
}

/* ---------------- decoder ---------------- */
static int decode(const uint8_t *in, size_t n, size_t pos, size_t *outn) {
    State st; st_init(&st);
    size_t cap = 1 << 20; hist = malloc(cap * B); nhist = 0;
#define EMIT(sym) do { if (nhist == cap) { cap *= 2; hist = realloc(hist, cap * B); } memcpy(hist + nhist * B, (sym), B); nhist++; } while (0)
    while (pos < n) {
        int c = in[pos++];
        int top = c >> 6, x = c & 63;
        if (top == 3) {        /* LRU stream: x+1 bytes */
            for (int q = 0; q <= x; q++) {
                if (pos >= n) return -1;
                int b = in[pos++];
                const Pat *pt = NULL;
                for (int p = 0; p < NPAT; p++) {
                    if ((b >> (8 - pats[p].prebits)) == pats[p].pre) { pt = &pats[p]; break; }
                }
                if (!pt) return -1;
                int sh = pt->cnt * pt->bits;
                for (int k = 0; k < pt->cnt; k++) {
                    sh -= pt->bits;
                    int idx = (b >> sh) & ((1 << pt->bits) - 1);
                    uint8_t sym[32]; memcpy(sym, st.s[idx], B);
                    EMIT(sym); lru_front(&st, idx, sym);
                }
            }
        } else if (top == 2 && x == 63) { /* 10111111: bit-packed block fallback, no LRU update */
            if (pos >= n) return -1;
            size_t nb = (size_t)in[pos++] + 1;
            if (pos + nb * NCH > n) return -1;
            for (size_t blk = 0; blk < nb; blk++)
                for (int k = 0; k < 8; k++) {
                    uint8_t sym[32]; memset(sym, 0, sizeof sym);
                    for (int c = 0; c < NCH; c++)
                        if (in[pos + blk * NCH + c] >> k & 1) sym[c >> 3] |= (uint8_t)(1 << (c & 7));
                    EMIT(sym);
                }
            pos += nb * NCH;
        } else if (top == 2) { /* RAW stream: x+1 symbols (1..63) */
            if (pos + (size_t)(x + 1) * B > n) return -1;
            for (int q = 0; q <= x; q++) {
                EMIT(in + pos); lru_front(&st, -1, in + pos); pos += B;
            }
        } else if (top == 1) { /* LZ */
            if (pos >= n) return -1;
            int len = x + LZ_MIN, d = in[pos++] + 1;
            if ((size_t)d > nhist) return -1;
            for (int k = 0; k < len; k++) EMIT(hist + (nhist - d) * B);
            rep_front(&st, rep_find(&st, d, len), d, len);
        } else if (x < 32) {   /* 0000xxxx / 0001xxxx+VLQ: repeat slot 0 match */
            size_t cnt;
            if (x < 16) cnt = (size_t)x + 1;
            else {
                size_t v = 0; int sh = 0, more;
                do {
                    if (pos >= n || sh > 56) return -1;
                    int by = in[pos++]; v |= (size_t)(by & 127) << sh; sh += 7; more = by & 128;
                } while (more);
                cnt = 17 + ((v << 4) | (size_t)(x & 15));
            }
            int d = st.rep[0], len = st.replen[0];
            if ((size_t)d > nhist) return -1;
            for (size_t r = 0; r < cnt; r++)
                for (int k = 0; k < len; k++) EMIT(hist + (nhist - d) * B);
        } else {               /* 001xxxxx: reuse (len,dist) of slot X */
            x &= 31;
            if (x >= REPS) return -1;
            int d = st.rep[x], len = st.replen[x];
            if ((size_t)d > nhist) return -1;
            for (int k = 0; k < len; k++) EMIT(hist + (nhist - d) * B);
            rep_front(&st, x, d, len);
        }
    }
    *outn = nhist;
    return 0;
}

/* ---------------- raw (bit-packed) <-> frames ---------------- */
uint8_t *vkz_encode_raw(const uint8_t *raw, size_t rn, int N, uint32_t rate, const uint8_t *ids, size_t *outn)
{
    if (N < 1 || N > 256) return NULL;
    size_t blocks = rn / (size_t)N, total = blocks * 8;
    B = (N + 7) / 8; NCH = N;
    hist = calloc(total * B + 1, 1);
    out = NULL; nout = capout = 0;
    for (size_t blk = 0; blk < blocks; blk++)
        for (int c = 0; c < N; c++) {
            uint8_t v = raw[blk * N + c];
            for (int k = 0; k < 8; k++)
                if (v >> k & 1) hist[(blk * 8 + k) * B + (c >> 3)] |= 1 << (c & 7);
        }
    put('V'); put('K'); put('Z'); put('1');
    for (int k = 0; k < 4; k++) put(rate >> (8 * k) & 255);
    put(N & 255);
    for (int i = 0; i < N; i++) put(ids ? ids[i] : (uint8_t)i);
    encode(total);
    free(hist); hist = NULL;
    uint8_t *r = out; *outn = nout; out = NULL; nout = capout = 0;
    return r;
}

uint8_t *vkz_decode_raw(const uint8_t *in, size_t n, size_t *outn, int *nch, uint32_t *rate)
{
    if (n < 9 || memcmp(in, "VKZ1", 4)) return NULL;
    int N = in[8] ? in[8] : 256;
    B = (N + 7) / 8; NCH = N;
    size_t nf;
    if (rate) *rate = in[4] | in[5] << 8 | in[6] << 16 | (uint32_t)in[7] << 24;
    if (nch) *nch = N;
    if (n < (size_t)9 + N || decode(in, n, 9 + N, &nf)) { free(hist); hist = NULL; return NULL; }
    size_t blocks = (nf + 7) / 8;
    uint8_t *raw = calloc(blocks * N + 1, 1);
    for (size_t f = 0; f < nf; f++)
        for (int c = 0; c < N; c++)
            if (hist[f * B + (c >> 3)] >> (c & 7) & 1) raw[(f / 8) * N + c] |= 1 << (f & 7);
    free(hist); hist = NULL;
    *outn = blocks * N;
    return raw;
}

/* ---------------- streaming encoder: chunks of frames, LRU/slots/window carried across chunks ---------------- */
struct vkz_stream {
    FILE *fp;
    int N;
    size_t chunk;        /* frames per encode pass */
    State st;
    uint8_t *buf;        /* [carry window | pending frames], B bytes per frame */
    size_t carry, nbuf;  /* frames of history kept / total frames in buf */
    size_t bytes;
    int err;
};

vkz_stream_t *vkz_stream_open(FILE *fp, int nch, uint32_t rate, const uint8_t *ids, size_t chunk_frames)
{
    if (!fp || nch < 1 || nch > 256) return NULL;
    vkz_stream_t *z = calloc(1, sizeof *z);
    z->fp = fp; z->N = nch;
    z->chunk = chunk_frames ? ((chunk_frames + 7) & ~(size_t)7) : 65536;
    int b = (nch + 7) / 8;
    z->buf = malloc((z->chunk + MAXD) * (size_t)b);
    uint8_t h[9 + 256];
    memcpy(h, "VKZ1", 4);
    for (int k = 0; k < 4; k++) h[4 + k] = (uint8_t)(rate >> (8 * k));
    h[8] = (uint8_t)(nch & 255);
    for (int i = 0; i < nch; i++) h[9 + i] = ids ? ids[i] : (uint8_t)i;
    if (fwrite(h, 1, 9 + (size_t)nch, fp) != 9 + (size_t)nch) z->err = 1;
    z->bytes = 9 + (size_t)nch;
    B = b; NCH = nch;
    st_init(&z->st);
    return z;
}

static void stream_encode(vkz_stream_t *z, size_t upto)
{
    B = (z->N + 7) / 8; NCH = z->N;
    if (upto <= z->carry) return;
    hist = z->buf;
    out = NULL; nout = capout = 0;
    encode_range(&z->st, 0, z->carry, upto);
    if (nout && fwrite(out, 1, nout, z->fp) != nout) z->err = 1;
    z->bytes += nout;
    free(out); out = NULL; nout = capout = 0; hist = NULL;
    size_t keep = upto < MAXD ? upto : MAXD;
    memmove(z->buf, z->buf + (upto - keep) * (size_t)B, keep * (size_t)B);
    z->carry = keep; z->nbuf = keep;
}

int vkz_stream_push(vkz_stream_t *z, const uint8_t *raw, size_t nblocks)
{
    int N = z->N, b = (N + 7) / 8;
    for (size_t blk = 0; blk < nblocks; blk++) {
        if (z->nbuf + 8 > z->chunk + MAXD) stream_encode(z, z->nbuf);
        uint8_t *f = z->buf + z->nbuf * (size_t)b;
        memset(f, 0, 8 * (size_t)b);
        for (int c = 0; c < N; c++) {
            uint8_t v = raw[blk * (size_t)N + c];
            for (int k = 0; k < 8; k++)
                if (v >> k & 1) f[k * (size_t)b + (c >> 3)] |= 1 << (c & 7);
        }
        z->nbuf += 8;
    }
    return z->err ? -1 : 0;
}

int vkz_stream_close(vkz_stream_t *z, size_t *bytes_out)
{
    stream_encode(z, z->nbuf);
    fflush(z->fp);
    int err = z->err;
    if (bytes_out) *bytes_out = z->bytes;
    free(z->buf); free(z);
    return err ? -1 : 0;
}
