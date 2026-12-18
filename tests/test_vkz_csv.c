// Saleae CSV import: a known waveform written as a change-only CSV (24 MHz grid, times rounded to 1 ns like Saleae) must
// come back identical after csv_to_vkz -> vkz_decode_raw, with the rate detected.
#include "components/vkz.h"
#include "components/vkz_vcd.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    enum { FR = 10000, N = 3 };
    static uint8_t lv[FR][N];
    unsigned s = 12345;
    int cur[N] = {1, 0, 1};
    for (int f = 0; f < FR; f++) {
        for (int c = 0; c < N; c++) { s = s * 1103515245u + 12345u; if ((s >> 16) % (c == 0 ? 3 : 40) == 0) cur[c] ^= 1; lv[f][c] = (uint8_t)cur[c]; }
    }
    char *csv = malloc(2000000); size_t n = 0;
    n += (size_t)sprintf(csv + n, "Time [s],Channel 0,Channel 1,Channel 2\n");
    int prev[N] = {-1, -1, -1};
    for (int f = 0; f < FR; f++) {
        int ch = f == 0; for (int c = 0; c < N; c++) if (lv[f][c] != prev[c]) ch = 1;
        if (!ch) continue;
        n += (size_t)sprintf(csv + n, "%.9f,%d,%d,%d\n", floor(f / 24e6 * 1e9 + 0.5) / 1e9, lv[f][0], lv[f][1], lv[f][2]);
        for (int c = 0; c < N; c++) prev[c] = lv[f][c];
    }
    n += (size_t)sprintf(csv + n, "%.9f,%d,%d,%d\n", floor((FR - 1) / 24e6 * 1e9 + 0.5) / 1e9, lv[FR - 1][0], lv[FR - 1][1], lv[FR - 1][2]);   // end marker row
    char err[200]; size_t on = 0;
    uint8_t *z = csv_to_vkz(csv, n, 0, &on, err, sizeof err);
    if (!z) { fprintf(stderr, "csv_to_vkz: %s\n", err); return 1; }
    size_t rn; int nch; uint32_t rate; uint8_t ids[256];
    uint8_t *raw = vkz_decode_raw(z, on, &rn, &nch, &rate, ids);
    assert(raw && nch == N && rate == 24000000 && ids[0] == 0 && ids[2] == 2);
    for (int f = 0; f < FR; f++)
        for (int c = 0; c < N; c++)
            assert((raw[(size_t)(f / 8) * N + c] >> (f & 7) & 1) == lv[f][c]);
    uint8_t *z2 = csv_to_vkz(csv, n, 12000000, &on, err, sizeof err);   // explicit (wrong) rate still parses; times land on other frames
    assert(z2);
    assert(!csv_to_vkz("Time [s],A\n", 11, 0, &on, err, sizeof err));     // no rows
    printf("vkz csv import OK (%zu CSV bytes -> %zu)\n", n, on);
    return 0;
}
