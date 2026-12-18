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

/* ---------------- decoder ---------------- */
/* Decode one payload (in[pos..n)) of B-byte / NCH-bit symbols into hist/nhist (caller frees hist). */
static int decode(const uint8_t *in, size_t n, size_t pos, size_t *outn, State *stp, const uint8_t *tail, size_t ntail) {
    State st = *stp;
    size_t cap = 1 << 16; hist = malloc(cap * B); nhist = ntail;
    if (ntail) memcpy(hist, tail, ntail * B);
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
    *outn = nhist - ntail;   /* new symbols start at hist + ntail*B */
    *stp = st;
    return 0;
}


/* ---------------- VKZ2 container: layout + independent chunks ---------------- */
size_t vkz_chunk_frames = 65536;   /* frames per chunk; 0 = whole capture in one chunk */
int vkz_layout = 8;                /* 0 = interleaved frames; else per-channel, symbol = this many samples of one channel (8..256) */

static int layout_code(int w) { return w <= 0 ? 0 : w >= 256 ? 6 : w >= 128 ? 5 : w >= 64 ? 4 : w >= 32 ? 3 : w >= 16 ? 2 : 1; }
static int code_width(int c) { return c == 0 ? 0 : 8 << (c - 1); }
static int chunk_code(size_t f) { int k = 0; while (f > ((size_t)1 << k) && k < 63) k++; return f ? k : 0; }

static size_t put_varint(uint8_t *d, size_t v) { size_t n = 0; do { d[n++] = (uint8_t)((v & 127) | (v > 127 ? 128 : 0)); v >>= 7; } while (v); return n; }
static int get_varint(const uint8_t *in, size_t n, size_t *pos, size_t *v) {
    size_t r = 0; int sh = 0, more;
    do { if (*pos >= n || sh > 56) return -1; int b = in[(*pos)++]; r |= (size_t)(b & 127) << sh; sh += 7; more = b & 128; } while (more);
    *v = r; return 0;
}

int vkz_crc = 1;                   /* header flag bit 1: every chunk is followed by a CRC32 of its decoded raw bytes */
const uint8_t *vkz_init_levels = NULL;   /* header flag bit 2 when set: ceil(N/8) bytes, channel level before the first sample */
const uint8_t *vkz_ext = NULL; size_t vkz_ext_len = 0;   /* header flag bit 3 when len > 0: TLV extension block (type u8, varint len, data)* */
uint8_t vkz_dec_init[32]; int vkz_dec_has_init = 0;
uint8_t *vkz_dec_ext = NULL; size_t vkz_dec_ext_len = 0;
int vkz_dec_crc_ok = 1;            /* set by the decoder: file had CRCs and all matched (1 also when no CRCs) */
#define EXT_MAX 65535

static uint32_t crc32_buf(const uint8_t *p, size_t n) {
    static uint32_t t[256]; static int init;
    if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; } init = 1; }
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = t[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}
static void put_crc(uint8_t *d, uint32_t v) { for (int k = 0; k < 4; k++) d[k] = (uint8_t)(v >> (8 * k)); }

int vkz_reset = 1;                 /* header flag bit 0: 1 = every chunk starts with fresh LRU/slots/window; 0 = state carries across chunks */

typedef struct { State st; uint8_t *tail; size_t ntail; } Carry;   /* state handed from one chunk to the next when not resetting */
static void carry_init(Carry *cy) { st_init(&cy->st); cy->tail = NULL; cy->ntail = 0; }
static void carry_keep(Carry *cy, const uint8_t *h, size_t nh) {   /* keep the last MAXD symbols */
    size_t k = nh < MAXD ? nh : MAXD;
    uint8_t *t = malloc(k * B + 1); memcpy(t, h + (nh - k) * B, k * B);
    free(cy->tail); cy->tail = t; cy->ntail = k;
}

static size_t make_header(uint8_t *h, int N, uint32_t rate, const uint8_t *ids, int layout_w, size_t chunk) {
    memcpy(h, "VKZ2", 4);
    for (int k = 0; k < 4; k++) h[4 + k] = (uint8_t)(rate >> (8 * k));
    h[8] = (uint8_t)(N & 255);
    h[9] = (uint8_t)layout_code(layout_w);
    h[10] = (uint8_t)chunk_code(chunk);
    size_t el = vkz_ext && vkz_ext_len > EXT_MAX ? 0 : vkz_ext_len;
    h[11] = (uint8_t)((vkz_reset ? 1 : 0) | (vkz_crc ? 2 : 0) | (vkz_init_levels ? 4 : 0) | (vkz_ext && el ? 8 : 0)); /* flags; bits 4-7 reserved (0) */
    for (int i = 0; i < N; i++) h[12 + i] = ids ? ids[i] : (uint8_t)i;
    size_t n = 12 + (size_t)N;
    if (vkz_init_levels) { memcpy(h + n, vkz_init_levels, (size_t)(N + 7) / 8); n += (size_t)(N + 7) / 8; }
    if (vkz_ext && el) { n += put_varint(h + n, el); memcpy(h + n, vkz_ext, el); n += el; }
    return n;
}

static void set_geometry(int N, int w) { if (w == 0) { B = (N + 7) / 8; NCH = N; } else { B = w / 8; NCH = w; } }

/* raw blocks (N bytes per 8 frames) -> symbol array for the chosen layout; returns malloc'd symbols, sets nsym, B, NCH */
static uint8_t *raw_to_symbols(const uint8_t *raw, size_t nblocks, int N, int w, size_t *nsym) {
    if (w == 0) {
        B = (N + 7) / 8; NCH = N; *nsym = nblocks * 8;
        uint8_t *sym = calloc(*nsym * (size_t)B + 1, 1);
        for (size_t blk = 0; blk < nblocks; blk++)
            for (int c = 0; c < N; c++) {
                uint8_t v = raw[blk * N + c];
                for (int k = 0; k < 8; k++)
                    if (v >> k & 1) sym[(blk * 8 + k) * B + (c >> 3)] |= (uint8_t)(1 << (c & 7));
            }
        return sym;
    }
    int bs = w / 8; B = bs; NCH = w;
    size_t per = (nblocks + (size_t)bs - 1) / (size_t)bs;          /* symbols per channel (last one zero-padded) */
    *nsym = per * (size_t)N;
    uint8_t *sym = calloc(*nsym * (size_t)B + 1, 1);
    for (int c = 0; c < N; c++)
        for (size_t j = 0; j < per; j++)
            for (int m = 0; m < bs; m++) {
                size_t blk = j * (size_t)bs + (size_t)m;
                if (blk < nblocks) sym[((size_t)c * per + j) * B + m] = raw[blk * N + c];
            }
    return sym;
}

/* Encode one chunk of raw blocks; the payload is left in the global `out` buffer (caller resets it). */
static void encode_chunk(const uint8_t *raw, size_t nblocks, int N, int w, Carry *cy) {
    size_t nsym; uint8_t *sym = raw_to_symbols(raw, nblocks, N, w, &nsym);
    if (!cy) {
        State st; st_init(&st);
        hist = sym;
        encode_range(&st, 0, 0, nsym);
        hist = NULL; free(sym);
        return;
    }
    size_t nt = cy->ntail;                      /* continue: previous symbols stay reachable for LZ, state is inherited */
    uint8_t *all = malloc((nt + nsym) * B + 1);
    if (nt) memcpy(all, cy->tail, nt * B);
    memcpy(all + nt * B, sym, nsym * B);
    free(sym);
    hist = all;
    encode_range(&cy->st, 0, nt, nt + nsym);
    carry_keep(cy, all, nt + nsym);
    hist = NULL; free(all);
}

static size_t chunk_blocks(size_t chunk_frames, size_t total_blocks) {
    if (!chunk_frames) return total_blocks ? total_blocks : 1;
    size_t b = (chunk_frames + 7) / 8;
    return b ? b : 1;
}

uint8_t *vkz_encode_raw(const uint8_t *raw, size_t rn, int N, uint32_t rate, const uint8_t *ids, size_t *outn)
{
    if (N < 1 || N > 256) return NULL;
    size_t blocks = rn / (size_t)N, cb = chunk_blocks(vkz_chunk_frames, blocks);
    int w = vkz_layout;
    uint8_t *h = malloc(12 + 256 + 32 + 3 + EXT_MAX);   /* heap: the wasm stack is only 64 KB */
    size_t hl = make_header(h, N, rate, ids, w, vkz_chunk_frames);
    size_t cap = hl + 1024, len = 0;
    uint8_t *res = malloc(cap);
    memcpy(res, h, hl); len = hl; free(h);
    Carry cy; carry_init(&cy);
    for (size_t a = 0; a < blocks; a += cb) {
        size_t nb = a + cb <= blocks ? cb : blocks - a;
        out = NULL; nout = capout = 0;
        if (vkz_reset) cy.ntail = 0, st_init(&cy.st);
        set_geometry(N, w);
        encode_chunk(raw + a * (size_t)N, nb, N, w, vkz_reset ? NULL : &cy);
        uint8_t vh[20]; size_t vl = put_varint(vh, nb * 8); vl += put_varint(vh + vl, nout);
        if (len + vl + nout + 4 > cap) { cap = (len + vl + nout + 4) * 2; res = realloc(res, cap); }
        memcpy(res + len, vh, vl); len += vl;
        memcpy(res + len, out, nout); len += nout;
        if (vkz_crc) { put_crc(res + len, crc32_buf(raw + a * (size_t)N, nb * (size_t)N)); len += 4; }
        free(out); out = NULL; nout = capout = 0;
    }
    free(cy.tail);
    *outn = len;
    return res;
}

uint8_t *vkz_decode_raw(const uint8_t *in, size_t n, size_t *outn, int *nch, uint32_t *rate, uint8_t *ids_out)
{
    if (n < 9) return NULL;
    int v2 = !memcmp(in, "VKZ2", 4);
    if (!v2 && memcmp(in, "VKZ1", 4)) return NULL;
    int N = in[8] ? in[8] : 256, w = 0;
    size_t pos = 9;
    int reset = 1;
    int fl = v2 && n > 11 ? in[11] : 0;
    if (v2) { if (n < 12 || (fl & ~15)) return NULL; reset = fl & 1; w = code_width(in[9]); pos = 12; } /* unknown flag bits: reject */
    if (w < 0 || w > 256 || n < pos + (size_t)N) return NULL;
    if (rate) *rate = in[4] | in[5] << 8 | in[6] << 16 | (uint32_t)in[7] << 24;
    if (nch) *nch = N;
    if (ids_out) memcpy(ids_out, in + pos, (size_t)N);
    pos += (size_t)N;
    vkz_dec_has_init = 0; vkz_dec_crc_ok = 1; free(vkz_dec_ext); vkz_dec_ext = NULL; vkz_dec_ext_len = 0;
    if (fl & 4) {
        size_t il = (size_t)(N + 7) / 8;
        if (n < pos + il) return NULL;
        memset(vkz_dec_init, 0, sizeof vkz_dec_init); memcpy(vkz_dec_init, in + pos, il); vkz_dec_has_init = 1; pos += il;
    }
    if (fl & 8) {
        size_t el;
        if (get_varint(in, n, &pos, &el) || el > EXT_MAX || n < pos + el) return NULL;
        vkz_dec_ext = malloc(el + 1); memcpy(vkz_dec_ext, in + pos, el); vkz_dec_ext_len = el; pos += el;
    }
    size_t cap = 1 << 16, len = 0;
    uint8_t *raw = malloc(cap);
    int bad = 0;
    Carry cy; carry_init(&cy);
    while (pos < n && !bad) {
        size_t frames, plen;
        if (v2) {
            if (get_varint(in, n, &pos, &frames) || get_varint(in, n, &pos, &plen) || pos + plen > n || (frames & 7)) { bad = 1; break; }
        } else { frames = 0; plen = n - pos; }
        int ww = v2 ? w : 0;
        size_t nsym;
        if (ww == 0) { B = (N + 7) / 8; NCH = N; } else { B = ww / 8; NCH = ww; }
        if (reset || !v2) { st_init(&cy.st); cy.ntail = 0; }
        if (decode(in, pos + plen, pos, &nsym, &cy.st, cy.tail, cy.ntail)) { free(hist); hist = NULL; bad = 1; break; }
        const uint8_t *sy = hist + cy.ntail * B;
        if (!reset && v2) { /* keep last symbols for the next chunk */ uint8_t *hh = hist; carry_keep(&cy, hh, cy.ntail + nsym); }
        size_t nblocks;
        if (!v2) { frames = nsym; nblocks = (nsym + 7) / 8; } else nblocks = frames / 8;
        if (len + nblocks * (size_t)N > cap) { cap = (len + nblocks * (size_t)N) * 2; raw = realloc(raw, cap); }
        uint8_t *dst = raw + len; memset(dst, 0, nblocks * (size_t)N);
        if (ww == 0) {
            if (nsym < frames) bad = 1;
            else for (size_t f = 0; f < frames; f++)
                for (int c = 0; c < N; c++)
                    if (sy[f * B + (c >> 3)] >> (c & 7) & 1) dst[(f / 8) * (size_t)N + c] |= (uint8_t)(1 << (f & 7));
        } else {
            int bs = ww / 8; size_t per = (nblocks + (size_t)bs - 1) / (size_t)bs;
            if (nsym != per * (size_t)N) bad = 1;
            else for (int c = 0; c < N; c++)
                for (size_t j = 0; j < per; j++)
                    for (int m = 0; m < bs; m++) {
                        size_t blk = j * (size_t)bs + (size_t)m;
                        if (blk < nblocks) dst[blk * (size_t)N + c] = sy[((size_t)c * per + j) * B + m];
                    }
        }
        free(hist); hist = NULL;
        pos += plen;
        if (fl & 2) {
            uint8_t cb[4];
            if (pos + 4 > n) { bad = 1; break; }
            memcpy(cb, in + pos, 4); pos += 4;
            uint8_t want[4]; put_crc(want, crc32_buf(dst, nblocks * (size_t)N));
            if (memcmp(cb, want, 4)) { vkz_dec_crc_ok = 0; bad = 1; break; }
        }
        len += nblocks * (size_t)N;
    }
    free(cy.tail);
    if (bad) { free(raw); return NULL; }
    *outn = len;
    return raw;
}

/* ---------------- streaming encoder: one independent chunk at a time ---------------- */
struct vkz_stream {
    FILE *fp;
    int N, w;
    size_t capblk, nblk;   /* chunk capacity / fill, in 8-frame blocks */
    uint8_t *raw;
    size_t bytes;
    int err, reset, crc;
    Carry cy;
};

static void stream_flush(vkz_stream_t *z) {
    if (!z->nblk) return;
    out = NULL; nout = capout = 0;
    if (z->reset) z->cy.ntail = 0, st_init(&z->cy.st);
    set_geometry(z->N, z->w);
    encode_chunk(z->raw, z->nblk, z->N, z->w, z->reset ? NULL : &z->cy);
    uint8_t vh[20]; size_t vl = put_varint(vh, z->nblk * 8); vl += put_varint(vh + vl, nout);
    if (fwrite(vh, 1, vl, z->fp) != vl || (nout && fwrite(out, 1, nout, z->fp) != nout)) z->err = 1;
    z->bytes += vl + nout;
    if (z->crc) { uint8_t cb[4]; put_crc(cb, crc32_buf(z->raw, z->nblk * (size_t)z->N)); if (fwrite(cb, 1, 4, z->fp) != 4) z->err = 1; z->bytes += 4; }
    free(out); out = NULL; nout = capout = 0;
    z->nblk = 0;
}

vkz_stream_t *vkz_stream_open(FILE *fp, int nch, uint32_t rate, const uint8_t *ids, size_t chunk_frames)
{
    if (!fp || nch < 1 || nch > 256) return NULL;
    vkz_stream_t *z = calloc(1, sizeof *z);
    z->fp = fp; z->N = nch; z->w = vkz_layout; z->reset = vkz_reset; z->crc = vkz_crc; carry_init(&z->cy);
    z->capblk = chunk_blocks(chunk_frames ? chunk_frames : 65536, 0);
    z->raw = malloc(z->capblk * (size_t)nch);
    uint8_t *h = malloc(12 + 256 + 32 + 3 + EXT_MAX);
    size_t hl = make_header(h, nch, rate, ids, z->w, chunk_frames ? chunk_frames : 65536);
    if (fwrite(h, 1, hl, fp) != hl) z->err = 1;
    free(h);
    z->bytes = hl;
    return z;
}

int vkz_stream_push(vkz_stream_t *z, const uint8_t *raw, size_t nblocks)
{
    size_t N = (size_t)z->N;
    while (nblocks) {
        size_t take = z->capblk - z->nblk < nblocks ? z->capblk - z->nblk : nblocks;
        memcpy(z->raw + z->nblk * N, raw, take * N);
        z->nblk += take; raw += take * N; nblocks -= take;
        if (z->nblk == z->capblk) stream_flush(z);
    }
    return z->err ? -1 : 0;
}

int vkz_stream_close(vkz_stream_t *z, size_t *bytes_out)
{
    stream_flush(z);
    fflush(z->fp);
    int err = z->err;
    if (bytes_out) *bytes_out = z->bytes;
    free(z->cy.tail); free(z->raw); free(z);
    return err ? -1 : 0;
}
