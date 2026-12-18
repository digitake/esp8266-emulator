/*
 * vkz: VKZ1 prototype CLI.
 *   vkz enc -n CH -r HZ [-i ID,ID,..] [--rep N --lz N --gap N] RAW OUT.vkz
 *   vkz dec IN.vkz RAW
 * Build: cc -O2 -Isrc -o vkz tools/vkz/vkz.c src/components/vkz.c
 */
#include "components/vkz.h"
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
            else if (!strcmp(argv[a], "--indep")) vkz_chunk_indep = 1;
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
        uint8_t *raw = vkz_decode_raw(in, n, &on, NULL, NULL);
        if (!raw) { fprintf(stderr, "bad or corrupt VKZ1 stream\n"); return 1; }
        wr(argv[3], raw, on);
        return 0;
    }
    fprintf(stderr, "usage: vkz enc|dec ...\n");
    return 2;
}
