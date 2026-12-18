/*
 * VKZ1 prototype encoder/decoder (waveform compression).
 *
 *   vkz enc -n CH -r HZ [-i ID,ID,..] RAW OUT.vkz   bit-packed --gpio-raw -> VKZ1
 *   vkz dec IN.vkz RAW                              VKZ1 -> bit-packed --gpio-raw
 *
 * Interpretation of the (unfinished) spec: see README.md. Everything that was
 * a guess is a constant or a comment marked [GUESS].
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LRU_N 16      /* [GUESS] one MTF list, "LRU k" = first k entries */
#define REPS 16       /* 0000XXXX = slot in LRU of last 16 distinct (len,dist) LZ pairs */
#define MAXD 256
#define LZ_MIN 2      /* [GUESS] explicit LZ length = L+2 (2..65) */
#define REP_MIN 2     /* rep length = L+2 (2..17) */

static int B;          /* bytes per symbol (frame) */
static uint8_t *hist;  /* all symbols so far */
static size_t nhist;

typedef struct {
    uint8_t s[LRU_N][32];
    int rep[REPS], replen[REPS];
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

static int tune_rep = 3, tune_lz = 10, tune_gap = 0, tune_s = 9, tune_g2 = 2;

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

static void encode(size_t total) {
    State st; st_init(&st);
    size_t i = 0;
    uint8_t lrubuf[64]; int nlru = 0;
    uint8_t rawbuf[64 * 32]; int nraw = 0;
    uint8_t pend[32]; int npend = 0; /* short-match stream: (len-2)<<4 | (dist-1) */
#define FLUSH_PEND() do { if (npend) { int e = npend & ~1; if (e) { put(0x20 | (e / 2 - 1)); for (int q = 0; q < e; q++) put(pend[q]); } \
    if (npend & 1) { int l = (pend[npend - 1] >> 4) + 2, dd = (pend[npend - 1] & 15) + 1; put(0x40 | (l - LZ_MIN)); put(dd - 1); } npend = 0; } } while (0)
#define FLUSH_LRU() do { if (nlru) { put(0xC0 | (nlru - 1)); for (int q = 0; q < nlru; q++) put(lrubuf[q]); nlru = 0; } } while (0)
#define FLUSH_RAW() do { if (nraw) { put(0x80 | (nraw - 1)); for (int q = 0; q < nraw; q++) for (int z = 0; z < B; z++) put(rawbuf[q * B + z]); nraw = 0; } } while (0)
    while (i < total) {
        /* best reuse slot (full len+dist pair) / explicit lz match */
        int bl = 0, bd = 0, bslot = -1;
        int maxl = (int)(total - i) < 65 ? (int)(total - i) : 65;
        for (int s = 0; s < REPS; s++) {
            int d = st.rep[s], l = st.replen[s];
            if ((size_t)d > i || l > maxl || l <= bl) continue;
            if (match_len(i, total, d, l) == l) { bl = l; bd = d; bslot = s; }
        }
        int ll = 0, ld = 0;
        int maxd = i < MAXD ? (int)i : MAXD;
        for (int d = 1; d <= maxd; d++) {
            if (memcmp(hist + i * B, hist + (i - d) * B, B)) continue;
            int l = match_len(i, total, d, maxl);
            if (l > ll) { ll = l; ld = d; if (l == maxl) break; }
        }
        int use_rep = bl >= tune_rep && bl + tune_gap >= ll;
        if (use_rep) {
            FLUSH_PEND(); FLUSH_LRU(); FLUSH_RAW();
            put(bslot);
            rep_front(&st, bslot, bd, bl);
            i += bl;
            continue;
        }
        int ls = 0, ds = 0;
        for (int d = 1; d <= 16 && (size_t)d <= i; d++) {
            if (memcmp(hist + i * B, hist + (i - d) * B, B)) continue;
            int l = match_len(i, total, d, maxl < 17 ? maxl : 17);
            if (l > ls) { ls = l; ds = d; }
        }
        if (ls >= tune_s && !(ll >= tune_lz && ll > ls + tune_g2)) {
            FLUSH_LRU(); FLUSH_RAW();
            pend[npend++] = (uint8_t)(((ls - 2) << 4) | (ds - 1));
            rep_front(&st, rep_find(&st, ds, ls), ds, ls);
            i += ls;
            if (npend == 32) FLUSH_PEND();
            continue;
        }
        if (ll >= tune_lz) {
            FLUSH_PEND(); FLUSH_LRU(); FLUSH_RAW();
            put(0x40 | (ll - LZ_MIN)); put(ld - 1);
            rep_front(&st, rep_find(&st, ld, ll), ld, ll);
            i += ll;
            continue;
        }
        FLUSH_PEND();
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
            if (nraw == 64) FLUSH_RAW();
            memcpy(rawbuf + nraw * B, hist + i * B, B); nraw++;
            lru_front(&st, -1, hist + i * B);
            i++;
        }
    }
    FLUSH_PEND(); FLUSH_LRU(); FLUSH_RAW();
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
        } else if (top == 2) { /* RAW stream: x+1 symbols */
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
        } else if (x < 16) {   /* 0000XXXX: reuse (len,dist) of slot X */
            int d = st.rep[x], len = st.replen[x];
            if ((size_t)d > nhist) return -1;
            for (int k = 0; k < len; k++) EMIT(hist + (nhist - d) * B);
            rep_front(&st, x, d, len);
        } else if ((x & 0x30) == 0x20) { /* 0010nnnn: 2*(n+1) one-byte matches */
            int cnt = ((x & 15) + 1) * 2;
            if (pos + cnt > n) return -1;
            for (int q = 0; q < cnt; q++) {
                int len = (in[pos] >> 4) + 2, d = (in[pos] & 15) + 1; pos++;
                if ((size_t)d > nhist) return -1;
                for (int k = 0; k < len; k++) EMIT(hist + (nhist - d) * B);
                rep_front(&st, rep_find(&st, d, len), d, len);
            }
        } else return -1;
    }
    *outn = nhist;
    return 0;
}

/* ---------------- raw (bit-packed) <-> frames ---------------- */
static uint8_t *rd(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); *n = ftell(f); rewind(f);
    uint8_t *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) { perror("read"); exit(2); }
    fclose(f); return b;
}
static void wr(const char *p, const void *b, size_t n) {
    FILE *f = fopen(p, "wb"); if (!f) { perror(p); exit(2); }
    fwrite(b, 1, n, f); fclose(f);
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "enc")) {
        int N = 0; unsigned rate = 0; uint8_t ids[256]; int nid = 0;
        const char *files[2]; int nf = 0;
        for (int a = 2; a < argc; a++) {
            if (!strcmp(argv[a], "-n") && a + 1 < argc) N = atoi(argv[++a]);
            else if (!strcmp(argv[a], "-r") && a + 1 < argc) rate = (unsigned)strtoul(argv[++a], 0, 10);
            else if (!strcmp(argv[a], "-i") && a + 1 < argc) {
                char *s = argv[++a];
                for (char *t = strtok(s, ","); t && nid < 256; t = strtok(NULL, ",")) ids[nid++] = (uint8_t)atoi(t);
            } else if (!strcmp(argv[a], "--rep") && a + 1 < argc) tune_rep = atoi(argv[++a]);
            else if (!strcmp(argv[a], "--s") && a + 1 < argc) tune_s = atoi(argv[++a]);
            else if (!strcmp(argv[a], "--g2") && a + 1 < argc) tune_g2 = atoi(argv[++a]);
            else if (!strcmp(argv[a], "--gap") && a + 1 < argc) tune_gap = atoi(argv[++a]);
            else if (!strcmp(argv[a], "--lz") && a + 1 < argc) tune_lz = atoi(argv[++a]);
            else if (nf < 2) files[nf++] = argv[a];
        }
        if (N < 1 || N > 256 || nf != 2) { fprintf(stderr, "usage: vkz enc -n CH -r HZ [-i ids] RAW OUT\n"); return 2; }
        for (int i = nid; i < N; i++) ids[i] = (uint8_t)i;
        size_t rn; uint8_t *raw = rd(files[0], &rn);
        size_t blocks = rn / N, total = blocks * 8;
        B = (N + 7) / 8;
        hist = malloc(total * B + 1); memset(hist, 0, total * B);
        for (size_t blk = 0; blk < blocks; blk++)
            for (int c = 0; c < N; c++) {
                uint8_t v = raw[blk * N + c];
                for (int k = 0; k < 8; k++)
                    if (v >> k & 1) hist[(blk * 8 + k) * B + (c >> 3)] |= 1 << (c & 7);
            }
        for (size_t f = total; f-- > 1;)   /* symbol = frame XOR previous frame */
            for (int z = 0; z < B; z++) hist[f * B + z] ^= hist[(f - 1) * B + z];
        put('V'); put('K'); put('Z'); put('1');
        for (int k = 0; k < 4; k++) put(rate >> (8 * k) & 255);
        put(N & 255);
        for (int i = 0; i < N; i++) put(ids[i]);
        encode(total);
        wr(files[1], out, nout);
        fprintf(stderr, "%zu frames, %zu -> %zu bytes\n", total, rn, nout);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "dec")) {
        size_t n; uint8_t *in = rd(argv[2], &n);
        if (n < 9 || memcmp(in, "VKZ1", 4)) { fprintf(stderr, "bad magic\n"); return 1; }
        int N = in[8] ? in[8] : 256;
        B = (N + 7) / 8;
        size_t nf;
        if (decode(in, n, 9 + N, &nf)) { fprintf(stderr, "corrupt stream\n"); return 1; }
        for (size_t f = 1; f < nf; f++)    /* undo XOR delta */
            for (int z = 0; z < B; z++) hist[f * B + z] ^= hist[(f - 1) * B + z];
        size_t blocks = (nf + 7) / 8;
        uint8_t *raw = calloc(blocks * N + 1, 1);
        for (size_t f = 0; f < nf; f++)
            for (int c = 0; c < N; c++)
                if (hist[f * B + (c >> 3)] >> (c & 7) & 1) raw[(f / 8) * N + c] |= 1 << (f & 7);
        wr(argv[3], raw, blocks * N);
        return 0;
    }
    fprintf(stderr, "usage: vkz enc|dec ...\n");
    return 2;
}
