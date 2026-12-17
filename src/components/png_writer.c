// Zero-dependency PNG output for the display components.
#include "emu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Zero-dependency RGB24 PNG writer (uncompressed zlib stored DEFLATE blocks) ----
static uint32_t png_crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    return crc;
}

static void png_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v);
}

static void png_write_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len)
{
    uint8_t hdr[8];
    png_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    fwrite(hdr, 1, 8, f);
    if (len > 0) fwrite(data, 1, len, f);
    uint32_t crc = 0xFFFFFFFFu;
    crc = png_crc32_update(crc, (const uint8_t *)type, 4);
    if (len > 0) crc = png_crc32_update(crc, data, len);
    uint8_t cbuf[4];
    png_be32(cbuf, crc ^ 0xFFFFFFFFu);
    fwrite(cbuf, 1, 4, f);
}

bool soc_save_argb_as_png(const char *path, const uint32_t *argb, int w, int h)
{
    if (!path || !*path || !argb || w <= 0 || h <= 0) return false;
    size_t row_bytes = 1u + (size_t)w * 3u;
    size_t raw_len = row_bytes * (size_t)h;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) return false;

    uint32_t a = 1u, b = 0u;
    for (int y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * row_bytes;
        row[0] = 0; // PNG filter type 0 (None)
        for (int x = 0; x < w; x++) {
            uint32_t px = argb[y * w + x];
            row[1 + x * 3 + 0] = (uint8_t)((px >> 16) & 0xFFu);
            row[1 + x * 3 + 1] = (uint8_t)((px >> 8)  & 0xFFu);
            row[1 + x * 3 + 2] = (uint8_t)(px & 0xFFu);
        }
        for (size_t i = 0; i < row_bytes; i++) {
            a = (a + row[i]) % 65521u;
            b = (b + a) % 65521u;
        }
    }

    size_t max_blk = 65535u;
    size_t nblks = (raw_len + max_blk - 1u) / max_blk;
    size_t zlen = 2u + raw_len + nblks * 5u + 4u;
    uint8_t *zbuf = (uint8_t *)malloc(zlen);
    if (!zbuf) { free(raw); return false; }

    size_t zpos = 0;
    zbuf[zpos++] = 0x78u; // CMF: deflate, 32K window
    zbuf[zpos++] = 0x01u; // FLG: no dict, check bits valid (0x7801 % 31 == 0)
    size_t rem = raw_len, off = 0;
    while (rem > 0) {
        size_t chunk = (rem > max_blk) ? max_blk : rem;
        uint8_t bfinal = (rem <= max_blk) ? 1u : 0u;
        zbuf[zpos++] = bfinal; // BTYPE = 00 (stored)
        zbuf[zpos++] = (uint8_t)(chunk & 0xFFu);
        zbuf[zpos++] = (uint8_t)((chunk >> 8) & 0xFFu);
        uint16_t nlen = (uint16_t)(~chunk);
        zbuf[zpos++] = (uint8_t)(nlen & 0xFFu);
        zbuf[zpos++] = (uint8_t)((nlen >> 8) & 0xFFu);
        memcpy(zbuf + zpos, raw + off, chunk);
        zpos += chunk;
        off += chunk;
        rem -= chunk;
    }
    png_be32(zbuf + zpos, (b << 16) | a);
    zpos += 4;
    free(raw);

    FILE *f = fopen(path, "wb");
    if (!f) { free(zbuf); return false; }
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13];
    png_be32(ihdr + 0, (uint32_t)w);
    png_be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;  // 8-bit
    ihdr[9] = 2;  // Truecolor RGB
    ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    png_write_chunk(f, "IHDR", ihdr, 13);
    png_write_chunk(f, "IDAT", zbuf, (uint32_t)zpos);
    png_write_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(zbuf);
    return true;
}

