/*
 * vkz: VKZ1 prototype CLI.
 *   vkz enc -n CH -r HZ [-i ID,ID,..]  [--layout interleave|8|16|32|64|128|256] [--chunk N] [--no-reset] RAW OUT.vkz
 *   vkz dec IN.vkz RAW
 *   vkz tovcd IN.vkz OUT.vcd                       VKZ1 -> VCD
 *   vkz fromvcd [-r HZ] [--layout L] [--chunk N] IN.vcd OUT.vkz   VCD -> VKZ2 (rate derived from timestamps if omitted)
 * Defaults: per-channel layout with 8-sample symbols, independent 64K-frame chunks; --chunk 0 = one chunk, --layout interleave = frames.
 * Build: cc -O2 -Isrc -o vkz tools/vkz/vkz.c src/components/vkz.c src/components/vkz_vcd.c -lm
 */
#include "components/vkz.h"
#include "components/vkz_vcd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *rd(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); *n = ftell(f); rewind(f);
    uint8_t *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) { perror("read"); exit(2); }
    fclose(f); return b;
}
static int parse_layout(const char *s) {
    if (!strcmp(s, "interleave") || !strcmp(s, "interleaved") || !strcmp(s, "0")) { vkz_layout = 0; return 0; }
    int w = atoi(s);
    if (w == 8 || w == 16 || w == 32 || w == 64 || w == 128 || w == 256) { vkz_layout = w; return 0; }
    fprintf(stderr, "bad --layout '%s' (interleave, 8, 16, 32, 64, 128 or 256)\n", s);
    return 1;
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
                for (char *t = strtok(argv[++a], ","); t && nid < 256; t = strtok(NULL, ",")) ids[nid++] = (uint8_t)atoi(t);
            } else if (!strcmp(argv[a], "--rep") && a + 1 < argc) vkz_tune_rep = atoi(argv[++a]);
            else if (!strcmp(argv[a], "--gap") && a + 1 < argc) vkz_tune_gap = atoi(argv[++a]);
            else if (!strcmp(argv[a], "--chunk") && a + 1 < argc) vkz_chunk_frames = (size_t)atol(argv[++a]);
            else if (!strcmp(argv[a], "--layout") && a + 1 < argc) { if (parse_layout(argv[++a])) return 2; }
            else if (!strcmp(argv[a], "--no-reset")) vkz_reset = 0;
            else if (!strcmp(argv[a], "--win") && a + 1 < argc) vkz_tune_win = atoi(argv[++a]);
            else if (!strcmp(argv[a], "--lz") && a + 1 < argc) vkz_tune_lz = atoi(argv[++a]);
            else if (nf < 2) files[nf++] = argv[a];
        }
        if (N < 1 || N > 256 || nf != 2) { fprintf(stderr, "usage: vkz enc -n CH -r HZ [-i ids] RAW OUT\n"); return 2; }
        for (int i = nid; i < N; i++) ids[i] = (uint8_t)i;
        size_t rn, on; uint8_t *raw = rd(files[0], &rn);
        uint8_t *o = vkz_encode_raw(raw, rn, N, rate, ids, &on);
        if (!o) return 1;
        wr(files[1], o, on);
        fprintf(stderr, "%zu -> %zu bytes\n", rn, on);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "dec")) {
        size_t n, on; uint8_t *in = rd(argv[2], &n);
        uint8_t *raw = vkz_decode_raw(in, n, &on, NULL, NULL, NULL);
        if (!raw) { fprintf(stderr, "bad or corrupt VKZ1 stream\n"); return 1; }
        wr(argv[3], raw, on);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "tovcd")) {
        size_t n, on; uint8_t *in = rd(argv[2], &n);
        char *v = vkz_to_vcd(in, n, &on);
        if (!v) { fprintf(stderr, "bad or corrupt VKZ1 stream\n"); return 1; }
        wr(argv[3], v, on);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "fromvcd")) {
        unsigned rate = 0; const char *files[2]; int nf = 0;
        for (int a = 2; a < argc; a++) {
            if (!strcmp(argv[a], "-r") && a + 1 < argc) rate = (unsigned)strtoul(argv[++a], 0, 10);
            else if (!strcmp(argv[a], "--chunk") && a + 1 < argc) vkz_chunk_frames = (size_t)atol(argv[++a]);
            else if (!strcmp(argv[a], "--layout") && a + 1 < argc) { if (parse_layout(argv[++a])) return 2; }
            else if (!strcmp(argv[a], "--no-reset")) vkz_reset = 0;
            else if (nf < 2) files[nf++] = argv[a];
        }
        if (nf != 2) { fprintf(stderr, "usage: vkz fromvcd [-r HZ] [--chunk N] IN.vcd OUT.vkz\n"); return 2; }
        size_t n, on; char err[200]; uint8_t *in = rd(files[0], &n);
        uint8_t *o = vcd_to_vkz((const char *)in, n, rate, &on, err, sizeof err);
        if (!o) { fprintf(stderr, "error: %s\n", err); return 1; }
        wr(files[1], o, on);
        fprintf(stderr, "%zu -> %zu bytes\n", n, on);
        return 0;
    }
    fprintf(stderr, "usage: vkz enc|dec|tovcd|fromvcd ...\n");
    return 2;
}
