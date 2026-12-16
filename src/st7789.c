// ST7789 panel model: decodes the MIPI command stream that the firmware sends
// over HSPI and keeps the controller's 240x320 RGB565 frame memory.
//
// Address mapping follows the ST7789 MADCTL rules as Arduino_GFX drives them:
// with MV set the controller's X counter is the 320-pixel axis, MX flips the
// 240-pixel axis and MY flips the 320-pixel axis. The glass of the SmallTV /
// HelloCubic panel shows RAM rows 0..239.
#include "st7789.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define MADCTL_MY 0x80
#define MADCTL_MX 0x40
#define MADCTL_MV 0x20

// Controller commands we care about (the rest only need their parameters eaten).
#define CMD_SWRESET 0x01
#define CMD_INVOFF  0x20
#define CMD_INVON   0x21
#define CMD_CASET   0x2A
#define CMD_RASET   0x2B
#define CMD_RAMWR   0x2C
#define CMD_MADCTL  0x36
#define CMD_COLMOD  0x3A

static uint16_t ram[ST7789_RAM_W * ST7789_RAM_H];

static uint8_t madctl;
static int invert;            // INVON received
static int ips = 1;           // panel glass inverts unless INVON compensates
// Backlight: the BL pin is active low and the stock firmwares PWM it. A single
// sample of the level would therefore paint random black frames, so the model
// keeps the time of the last low pulse and treats "pulsed within 20 ms" as lit;
// brightness itself is not modelled.
static int bl_pin = -1;       // -1 unknown, 0 high (off), 1 low (on)
static uint64_t bl_last_low_us;
static int bl_force = -1;     // manual override from st7789_set_backlight()
static uint64_t present_us;
// How the glass is bonded to the controller. The 240x240 modules used by the
// GeekMagic family scan columns mirrored, which is why the firmware's default
// rotation 4 (MADCTL_MX) produces an upright picture there.
static int mirror_x = 1;
static int mirror_y = 0;
static int colmod = 0x05;     // RGB565

static int win_x0, win_x1, win_y0, win_y1;
static int cur_x, cur_y;

static int cmd = -1;
static uint8_t params[16];
static int nparams;
static int ramwr;

static uint8_t pix_hi;
static int have_hi;
static int first_px;

static uint32_t frames;
static int dirty;

static char out_path[512];
static uint32_t out_period_ms = 250;
static uint64_t out_next_us;
static st7789_frame_callback_t frame_callback;

static int addr_w(void) { return (madctl & MADCTL_MV) ? 320 : 240; }
static int addr_h(void) { return (madctl & MADCTL_MV) ? 240 : 320; }

static void reset_window(void)
{
    win_x0 = 0;
    win_x1 = addr_w() - 1;
    win_y0 = 0;
    win_y1 = addr_h() - 1;
    cur_x = win_x0;
    cur_y = win_y0;
    have_hi = 0;
}

void st7789_reset(void)
{
    memset(ram, 0, sizeof ram);
    madctl = 0;
    invert = 0;
    colmod = 0x05;
    cmd = -1;
    nparams = 0;
    ramwr = 0;
    first_px = 0;
    frames = 0;
    dirty = 0;
    reset_window();
}

static void put_pixel(uint16_t color)
{
    int px, py;
    if (first_px) {
        first_px = 0;
        if (getenv("ST7789_TRACE"))
            fprintf(stderr, "st7789 first pixel %04x window %d..%d x %d..%d madctl %02x\n",
                    color, win_x0, win_x1, win_y0, win_y1, madctl);
    }
    if (madctl & MADCTL_MV) {
        px = cur_y;
        py = cur_x;
    } else {
        px = cur_x;
        py = cur_y;
    }
    if (madctl & MADCTL_MX) px = ST7789_RAM_W - 1 - px;
    if (madctl & MADCTL_MY) py = ST7789_RAM_H - 1 - py;
    if (px >= 0 && px < ST7789_RAM_W && py >= 0 && py < ST7789_RAM_H) {
        ram[py * ST7789_RAM_W + px] = color;
        dirty = 1;
    }
    if (++cur_x > win_x1) {
        cur_x = win_x0;
        if (++cur_y > win_y1) {
            cur_y = win_y0;
            frames++;
        }
    }
}

static void apply_params(void)
{
    switch (cmd) {
    case CMD_CASET:
        if (nparams >= 4) {
            win_x0 = (params[0] << 8) | params[1];
            win_x1 = (params[2] << 8) | params[3];
            if (win_x0 >= addr_w()) win_x0 = addr_w() - 1;
            if (win_x1 >= addr_w()) win_x1 = addr_w() - 1;
            if (win_x1 < win_x0) win_x1 = win_x0;
            cur_x = win_x0;
            cur_y = win_y0;
        }
        break;
    case CMD_RASET:
        if (nparams >= 4) {
            win_y0 = (params[0] << 8) | params[1];
            win_y1 = (params[2] << 8) | params[3];
            if (win_y0 >= addr_h()) win_y0 = addr_h() - 1;
            if (win_y1 >= addr_h()) win_y1 = addr_h() - 1;
            if (win_y1 < win_y0) win_y1 = win_y0;
            cur_x = win_x0;
            cur_y = win_y0;
        }
        break;
    case CMD_MADCTL:
        if (nparams >= 1) {
            madctl = params[0];
            reset_window();
        }
        break;
    case CMD_COLMOD:
        if (nparams >= 1) colmod = params[0] & 0x07;
        break;
    default:
        break;
    }
}

static void start_command(uint8_t b)
{
    cmd = b;
    nparams = 0;
    ramwr = 0;
    have_hi = 0;
    switch (b) {
    case CMD_SWRESET:
        st7789_reset();
        dirty = 1;
        break;
    case CMD_INVON:
        invert = 1;
        dirty = 1;
        break;
    case CMD_INVOFF:
        invert = 0;
        dirty = 1;
        break;
    case CMD_CASET:
    case CMD_RASET:
    case CMD_MADCTL:
    case CMD_COLMOD:
        break;
    case CMD_RAMWR:
        ramwr = 1;
        first_px = 1;
        cur_x = win_x0;
        cur_y = win_y0;
        have_hi = 0;
        break;
    default:
        // Sleep, porch, power, gamma, tearing: the model tracks nothing else.
        break;
    }
}

void st7789_spi(const uint8_t *bytes, size_t n, int dc)
{
    static int trace_left = -1;
    if (trace_left < 0) {
        const char *t = getenv("ST7789_TRACE");
        trace_left = t ? atoi(t) : 0;
    }
    if (trace_left > 0 && (dc == 0 || !ramwr)) {
        trace_left--;
        fprintf(stderr, "st7789 %c n=%zu:", dc ? 'D' : 'C', n);
        for (size_t k = 0; k < n && k < 8; k++) fprintf(stderr, " %02x", bytes[k]);
        fprintf(stderr, "%s\n", n > 8 ? " ..." : "");
    }
    for (size_t i = 0; i < n; i++) {
        uint8_t b = bytes[i];
        if (dc == 0) {
            start_command(b);
            continue;
        }
        if (ramwr) {
            if (colmod != 0x05) continue;          // only RGB565 is used by these panels
            if (!have_hi) {
                pix_hi = b;
                have_hi = 1;
            } else {
                put_pixel((uint16_t)((pix_hi << 8) | b));
                have_hi = 0;
            }
        } else if (nparams < (int)sizeof params) {
            params[nparams++] = b;
            apply_params();
        }
    }
}

static uint16_t visible_pixel(int x, int y);

uint16_t st7789_ram(int x, int y)
{
    if (x < 0 || x >= ST7789_RAM_W || y < 0 || y >= ST7789_RAM_H) return 0;
    return ram[y * ST7789_RAM_W + x];
}

void st7789_set_ips(int v) { ips = v ? 1 : 0; }
void st7789_set_backlight(int v) { bl_force = v ? 1 : 0; dirty = 1; }

void st7789_backlight_pin(int low, uint64_t now_us)
{
    present_us = now_us;
    bl_pin = low ? 1 : 0;
    if (low) bl_last_low_us = now_us;
    dirty = 1;                        // the lit state may have flipped
}
void st7789_set_mirror(int x, int y) { mirror_x = x ? 1 : 0; mirror_y = y ? 1 : 0; dirty = 1; }
int st7789_visible(uint16_t *out)
{
    if (!out) return -1;
    for (int y = 0; y < ST7789_GLASS_H; y++)
        for (int x = 0; x < ST7789_GLASS_W; x++)
            out[y * ST7789_GLASS_W + x] = visible_pixel(x, y);
    return 0;
}

int st7789_dirty(void) { return dirty; }
void st7789_clear_dirty(void) { dirty = 0; }
uint32_t st7789_frames(void) { return frames; }

static int lit_at(uint64_t now_us)
{
    if (bl_force >= 0) return bl_force;
    if (bl_pin != 0) return 1;                     // steady low, or unknown
    return now_us - bl_last_low_us < 20000;        // software PWM
}

static uint16_t visible_pixel(int x, int y)
{
    int sx = mirror_x ? ST7789_GLASS_W - 1 - x : x;
    int sy = mirror_y ? ST7789_GLASS_H - 1 - y : y;
    uint16_t c = ram[sy * ST7789_RAM_W + sx];
    if (!lit_at(present_us)) return 0;
    // IPS glass shows inverted colours until the driver sends INVON.
    if (ips ? !invert : invert) c = (uint16_t)~c;
    return c;
}

int st7789_save_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", ST7789_GLASS_W, ST7789_GLASS_H);
    static uint8_t rgb[ST7789_GLASS_W * ST7789_GLASS_H * 3];
    size_t n = 0;
    for (int y = 0; y < ST7789_GLASS_H; y++) {
        for (int x = 0; x < ST7789_GLASS_W; x++) {
            uint16_t c = visible_pixel(x, y);
            rgb[n++] = (uint8_t)(((c >> 11) & 0x1F) * 255 / 31);
            rgb[n++] = (uint8_t)(((c >> 5) & 0x3F) * 255 / 63);
            rgb[n++] = (uint8_t)((c & 0x1F) * 255 / 31);
        }
    }
    fwrite(rgb, 1, n, f);
    fclose(f);
    return 0;
}

void st7789_set_output(const char *path, uint32_t period_ms)
{
    if (path) {
        snprintf(out_path, sizeof out_path, "%s", path);
        out_period_ms = period_ms ? period_ms : 100;
    } else {
        out_path[0] = '\0';
    }
    out_next_us = 0;
}

void st7789_set_frame_callback(st7789_frame_callback_t callback)
{
    frame_callback = callback;
}

void st7789_tick(uint64_t now_us)
{
    present_us = now_us;
    if (!out_path[0] || !dirty) return;
    if (now_us < out_next_us) return;
    if (st7789_save_ppm(out_path) == 0) {
        if (frame_callback) frame_callback(now_us, frames);
        if (getenv("ST7789_TRACE"))
            fprintf(stderr, "st7789 saved at %llu us (frames %u)\n", (unsigned long long)now_us, frames);
        dirty = 0;
        out_next_us = now_us + (uint64_t)out_period_ms * 1000u;
    }
}
