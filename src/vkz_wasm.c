// WebAssembly entry points for the VKZ1 codec and VKZ1 <-> VCD conversion (used by gui/vkz_api.js).
// Single-threaded: results of the last call are read back through vkzw_out_*().
#include "components/vkz.h"
#include "components/vkz_vcd.h"
#include <stdlib.h>
#include <string.h>

static size_t out_len; static int out_nch; static uint32_t out_rate; static char errbuf[256];

size_t vkzw_out_len(void) { return out_len; }
int vkzw_out_nch(void) { return out_nch; }
uint32_t vkzw_out_rate(void) { return out_rate; }
const char *vkzw_error(void) { return errbuf; }
void vkzw_free(void *p) { free(p); }

// raw: bit-packed capture (nch bytes per 8 samples). ids may be NULL. chunk_frames 0 = whole capture in one chunk;
// layout 0 = interleaved frames, 8/16/32/... = per-channel symbols of that many samples.
uint8_t *vkzw_encode_raw(const uint8_t *raw, size_t n, int nch, uint32_t rate, const uint8_t *ids, size_t chunk_frames, int layout)
{
    vkz_chunk_frames = chunk_frames; vkz_layout = layout;
    errbuf[0] = 0;
    uint8_t *o = vkz_encode_raw(raw, n, nch, rate, ids, &out_len);
    if (!o) strcpy(errbuf, "encode failed (channel count must be 1..256)");
    return o;
}

uint8_t *vkzw_decode_raw(const uint8_t *vkz, size_t n)
{
    errbuf[0] = 0;
    uint8_t *o = vkz_decode_raw(vkz, n, &out_len, &out_nch, &out_rate, NULL);
    if (!o) strcpy(errbuf, "not a valid VKZ1 stream");
    return o;
}

char *vkzw_to_vcd(const uint8_t *vkz, size_t n)
{
    errbuf[0] = 0;
    char *o = vkz_to_vcd(vkz, n, &out_len);
    if (!o) strcpy(errbuf, "not a valid VKZ1 stream");
    return o;
}

// rate 0 = derive from timestamps
uint8_t *vkzw_from_vcd(const char *vcd, size_t n, uint32_t rate, size_t chunk_frames, int layout)
{
    vkz_chunk_frames = chunk_frames; vkz_layout = layout;
    errbuf[0] = 0;
    uint8_t *o = vcd_to_vkz(vcd, n, rate, &out_len, errbuf, sizeof errbuf);
    return o;
}

// Saleae Logic CSV; rate 0 = detect
uint8_t *vkzw_from_csv(const char *csv, size_t n, uint32_t rate, size_t chunk_frames, int layout)
{
    vkz_chunk_frames = chunk_frames; vkz_layout = layout;
    errbuf[0] = 0;
    return csv_to_vkz(csv, n, rate, &out_len, errbuf, sizeof errbuf);
}
