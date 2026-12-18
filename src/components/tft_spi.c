// Dedicated MIPI DBI Type C SPI TFT component: ST7735 / ST7789 / ILI9341
// Split out of soc.c to keep SoC core compact and modular.

#include "components/tft_spi.h"
#include "emu.h"

#include <stdio.h>
#include <string.h>

extern bool soc_save_argb_as_png(const char *path, const uint32_t *argb, int w, int h);

static bool     tft_enabled   = true;
static int      tft_ctrl      = TFT_CTRL_ST7735;
static int      tft_bus_mode  = ST_BUS_HSPI;
static int      tft_dc_pin    = 5;
static int      tft_cs_pin    = 4;
static int      tft_mosi_pin  = 13;
static int      tft_sck_pin   = 14;
static int      tft_w         = 128;
static int      tft_h         = 128;
static int      tft_rot       = 0;
static int      tft_x_off     = 0;
static int      tft_y_off     = 0;
static bool     tft_panel_bgr = true;   // most ST7735 modules are BGR panels
static bool     tft_panel_inv = false;

static int      tft_bb_prev_sck = 0;
static int      tft_bb_bits     = 0;
static uint8_t  tft_bb_shift    = 0;

static uint8_t  tft_cmd      = 0;
static uint8_t  tft_madctl   = 0x00;
static uint8_t  tft_colmod   = 0x05; // 0x05=16-bit RGB565 (0x05/0x55), 0x06=18-bit RGB666 (0x06/0x66)
static bool     tft_inverted = false;
static bool     tft_disp_on  = true;
static uint8_t  tft_args[8];
static int      tft_arg_idx  = 0;
static bool     tft_ramwr    = false;
static int      tft_x0 = 0, tft_y0 = 0, tft_x1 = 127, tft_y1 = 127;
static int      tft_x  = 0, tft_y  = 0;
static uint8_t  tft_pix_buf[3];
static int      tft_pix_idx  = 0;

static uint16_t tft_fb[TFT_MAX_W * TFT_MAX_H];
static uint64_t tft_pixels   = 0;

static inline uint16_t rgb888_to_565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r & 0xF8u) << 8) |
                      ((uint16_t)(g & 0xFCu) << 3) |
                      ((uint16_t)(b & 0xF8u) >> 3));
}

static void tft_write_pixel(uint16_t c565)
{
    // Apply MADCTL BGR bit (0x08) XOR panel native BGR order
    bool swap_rb = (((tft_madctl & 0x08u) != 0) != tft_panel_bgr);
    if (swap_rb) {
        c565 = (uint16_t)(((c565 & 0x001Fu) << 11) |
                          (c565 & 0x07E0u) |
                          ((c565 >> 11) & 0x001Fu));
    }
    // Apply INVON/INVOFF XOR native IPS panel inversion (ST7789 IPS uses 0x21 for normal colors)
    if (tft_inverted != tft_panel_inv) {
        c565 ^= 0xFFFFu;
    }

    // Subtract panel RAM offset and map using MADCTL MV bit (0x20)
    // so e.g. a 240x320 panel with MV=1 accepts full 320x240 landscape coordinates.
    bool mv = (tft_madctl & 0x20u) != 0;
    int log_w = mv ? tft_h : tft_w;
    int log_h = mv ? tft_w : tft_h;
    int ox = mv ? tft_y_off : tft_x_off;
    int oy = mv ? tft_x_off : tft_y_off;
    int dx = tft_x - ox;
    int dy = tft_y - oy;
    if (dx >= 0 && dx < log_w && dy >= 0 && dy < log_h) {
        // MADCTL MX (0x40) mirrors the column address, MY (0x80) the row address
        // (applied after MV swap, at write time as on real controllers).
        if (tft_madctl & 0x40u) dx = log_w - 1 - dx;
        if (tft_madctl & 0x80u) dy = log_h - 1 - dy;
        tft_fb[dy * log_w + dx] = c565;
    }

    tft_pixels++;
    tft_x++;
    if (tft_x > tft_x1) {
        tft_x = tft_x0;
        tft_y++;
        if (tft_y > tft_y1) tft_y = tft_y0;
    }
}

void soc_st7735_clear(void)
{
    memset(tft_fb, 0, sizeof(tft_fb));
    tft_cmd = 0;
    tft_arg_idx = 0;
    tft_ramwr = false;
    tft_pix_idx = 0;
    tft_inverted = false;
    tft_disp_on = true;
    tft_x0 = 0; tft_y0 = 0;
    tft_x1 = tft_w - 1; tft_y1 = tft_h - 1;
    tft_x = 0; tft_y = 0;
    tft_bb_bits = 0;
    tft_bb_shift = 0;
}

bool soc_st7735_is_enabled(void)
{
    return tft_enabled;
}

void soc_st7735_config_ex(const st7735_cfg_t *cfg)
{
    if (!cfg) return;
    tft_enabled   = cfg->enabled;
    tft_bus_mode  = (cfg->bus_mode == ST_BUS_BITBANG) ? ST_BUS_BITBANG : ST_BUS_HSPI;
    tft_dc_pin    = cfg->dc_pin;
    tft_cs_pin    = cfg->cs_pin;
    tft_mosi_pin  = cfg->mosi_pin;
    tft_sck_pin   = cfg->sck_pin;
    if (cfg->w > 0 && cfg->w <= TFT_MAX_W) tft_w = cfg->w;
    if (cfg->h > 0 && cfg->h <= TFT_MAX_H) tft_h = cfg->h;
    tft_rot       = cfg->rotation & 3;
    tft_ctrl      = (cfg->controller >= TFT_CTRL_ST7735 && cfg->controller <= TFT_CTRL_ST7796)
                        ? cfg->controller : TFT_CTRL_ST7735;
    // ILI9488 4-wire SPI requires 18-bit RGB666 by default (overridable via COLMOD 0x3A)
    tft_colmod    = (tft_ctrl == TFT_CTRL_ILI9488) ? 0x06u : 0x05u;
    tft_x_off     = (cfg->x_off >= 0 && cfg->x_off <= 128) ? cfg->x_off : 0;
    tft_y_off     = (cfg->y_off >= 0 && cfg->y_off <= 128) ? cfg->y_off : 0;
    tft_panel_bgr = cfg->panel_bgr;
    tft_panel_inv = cfg->panel_inv;
    tft_x0 = 0; tft_y0 = 0;
    tft_x1 = tft_w - 1;
    tft_y1 = tft_h - 1;
    tft_bb_bits = 0;
    tft_bb_shift = 0;
}

void soc_st7735_get_config(st7735_cfg_t *out)
{
    if (!out) return;
    out->enabled    = tft_enabled;
    out->bus_mode   = tft_bus_mode;
    out->dc_pin     = tft_dc_pin;
    out->cs_pin     = tft_cs_pin;
    out->mosi_pin   = tft_mosi_pin;
    out->sck_pin    = tft_sck_pin;
    out->w          = tft_w;
    out->h          = tft_h;
    out->rotation   = tft_rot;
    out->controller = tft_ctrl;
    out->x_off      = tft_x_off;
    out->y_off      = tft_y_off;
    out->panel_bgr  = tft_panel_bgr;
    out->panel_inv  = tft_panel_inv;
}

void soc_st7735_config(int dc_pin, int cs_pin, int w, int h)
{
    tft_dc_pin = dc_pin;
    tft_cs_pin = cs_pin;
    if (w > 0 && w <= TFT_MAX_W) tft_w = w;
    if (h > 0 && h <= TFT_MAX_H) tft_h = h;
    tft_x1 = tft_w - 1;
    tft_y1 = tft_h - 1;
}

bool tft_spi_hspi_active(uint32_t gpio_out, int *dc_out)
{
    bool active = tft_enabled && (tft_bus_mode == ST_BUS_HSPI) &&
                  ((tft_cs_pin < 0) || !((gpio_out >> tft_cs_pin) & 1u));
    if (dc_out) *dc_out = (tft_dc_pin >= 0) ? (int)((gpio_out >> tft_dc_pin) & 1u) : 1;
    return active;
}

uint64_t tft_spi_pixel_count(void)
{
    return tft_pixels;
}

void tft_spi_feed_byte(uint8_t b, int dc)
{
    if (dc == 0) {
        tft_cmd = b;
        tft_arg_idx = 0;
        tft_ramwr = (b == 0x2Cu);
        tft_pix_idx = 0;
        if (b == 0x01u) {
            soc_st7735_clear();
        } else if (b == 0x20u) {
            tft_inverted = false;
        } else if (b == 0x21u) {
            tft_inverted = true;
        } else if (b == 0x28u) {
            tft_disp_on = false;
        } else if (b == 0x29u) {
            tft_disp_on = true;
        } else if (b == 0x2Cu) {
            tft_x = tft_x0;
            tft_y = tft_y0;
        }
        return;
    }

    if (tft_ramwr) {
        int bpp = (tft_colmod == 0x06u) ? 3 : 2;
        tft_pix_buf[tft_pix_idx++] = b;
        if (tft_pix_idx >= bpp) {
            uint16_t c565 = (bpp == 3)
                ? rgb888_to_565(tft_pix_buf[0], tft_pix_buf[1], tft_pix_buf[2])
                : (uint16_t)(((uint16_t)tft_pix_buf[0] << 8) | tft_pix_buf[1]);
            tft_pix_idx = 0;
            tft_write_pixel(c565);
        }
        return;
    }

    if (tft_arg_idx < (int)sizeof(tft_args)) tft_args[tft_arg_idx++] = b;
    if (tft_cmd == 0x2Au && tft_arg_idx == 4) {
        tft_x0 = ((int)tft_args[0] << 8) | tft_args[1];
        tft_x1 = ((int)tft_args[2] << 8) | tft_args[3];
        tft_x = tft_x0;
    } else if (tft_cmd == 0x2Bu && tft_arg_idx == 4) {
        tft_y0 = ((int)tft_args[0] << 8) | tft_args[1];
        tft_y1 = ((int)tft_args[2] << 8) | tft_args[3];
        tft_y = tft_y0;
    } else if (tft_cmd == 0x36u && tft_arg_idx == 1) {
        tft_madctl = tft_args[0];
    } else if (tft_cmd == 0x3Au && tft_arg_idx == 1) {
        tft_colmod = (uint8_t)(tft_args[0] & 0x07u);
    }
}

void tft_spi_bitbang_step(int (*pin_level_fn)(int), uint64_t *tx_bytes)
{
    if (!tft_enabled || tft_bus_mode != ST_BUS_BITBANG || tft_mosi_pin < 0 || tft_sck_pin < 0)
        return;
    bool cs_active = (tft_cs_pin < 0) || (pin_level_fn(tft_cs_pin) == 0);
    int sck = pin_level_fn(tft_sck_pin);
    if (!cs_active) {
        tft_bb_bits = 0;
        tft_bb_shift = 0;
    } else if (tft_bb_prev_sck == 0 && sck == 1) {
        tft_bb_shift = (uint8_t)((tft_bb_shift << 1) | (uint8_t)(pin_level_fn(tft_mosi_pin) & 1));
        tft_bb_bits++;
        if (tft_bb_bits == 8) {
            int dc = (tft_dc_pin >= 0) ? (pin_level_fn(tft_dc_pin) & 1) : 1;
            if (tx_bytes) (*tx_bytes)++;
            tft_spi_feed_byte(tft_bb_shift, dc);
            tft_bb_bits = 0;
            tft_bb_shift = 0;
        }
    }
    tft_bb_prev_sck = sck;
}

void soc_st7735_render_argb(uint32_t *dst, int *out_w, int *out_h)
{
    bool mv = (tft_madctl & 0x20u) != 0;
    int log_w = mv ? tft_h : tft_w;
    int log_h = mv ? tft_w : tft_h;
    int ow = (tft_rot & 1) ? log_h : log_w;
    int oh = (tft_rot & 1) ? log_w : log_h;
    if (out_w) *out_w = ow;
    if (out_h) *out_h = oh;
    if (!dst) return;
    if (!tft_disp_on) {
        for (int i = 0; i < ow * oh; i++) dst[i] = 0xFF000000u;
        return;
    }
    for (int sy = 0; sy < log_h; sy++) {
        for (int sx = 0; sx < log_w; sx++) {
            uint16_t p = tft_fb[sy * log_w + sx];
            uint32_t r = ((p >> 11) & 0x1Fu) * 255u / 31u;
            uint32_t g = ((p >> 5)  & 0x3Fu) * 255u / 63u;
            uint32_t b = (p & 0x1Fu) * 255u / 31u;
            int dx = sx, dy = sy;
            if (tft_rot == 1)      { dx = log_h - 1 - sy; dy = sx; }
            else if (tft_rot == 2) { dx = log_w - 1 - sx; dy = log_h - 1 - sy; }
            else if (tft_rot == 3) { dx = sy;             dy = log_w - 1 - sx; }
            dst[dy * ow + dx] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}

bool soc_st7735_save_ppm(const char *path)
{
    if (!path || !*path) return false;
    static uint32_t argb[TFT_MAX_W * TFT_MAX_H];
    int w = 0, h = 0;
    soc_st7735_render_argb(argb, &w, &h);
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint8_t rgb[3] = {
            (uint8_t)((argb[i] >> 16) & 0xFFu),
            (uint8_t)((argb[i] >> 8) & 0xFFu),
            (uint8_t)(argb[i] & 0xFFu)
        };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    return true;
}

bool soc_st7735_save_png(const char *path)
{
    static uint32_t argb[TFT_MAX_W * TFT_MAX_H];
    int w = 0, h = 0;
    soc_st7735_render_argb(argb, &w, &h);
    return soc_save_argb_as_png(path, argb, w, h);
}
