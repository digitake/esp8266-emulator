// Unit tests for the ST7789 model: command framing, address windows, MADCTL
// mapping and the PPM screenshot. No firmware or emulator CPU is involved.
#include "st7789.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static void cmd(uint8_t c) { st7789_spi(&c, 1, 0); }
static void data(const uint8_t *d, size_t n) { st7789_spi(d, n, 1); }
static void data8(uint8_t v) { data(&v, 1); }
static void data16(uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    data(b, 2);
}

static void window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint8_t c[5];
    c[0] = 0x2A; cmd(c[0]);
    c[0] = x0 >> 8; c[1] = x0 & 0xFF; c[2] = x1 >> 8; c[3] = x1 & 0xFF;
    data(c, 4);
    cmd(0x2B);
    c[0] = y0 >> 8; c[1] = y0 & 0xFF; c[2] = y1 >> 8; c[3] = y1 & 0xFF;
    data(c, 4);
    cmd(0x2C);
}

int main(void)
{
    st7789_reset();

    // Rotation 0: no MADCTL flips, the driver writes RAM rows 0..239.
    cmd(0x01);                       // software reset
    cmd(0x36); data8(0x00);         // MADCTL
    cmd(0x3A); data8(0x05);         // RGB565
    cmd(0x21);                       // INVON (IPS panel)

    window(0, 0, 239, 239);
    for (int i = 0; i < 240 * 240; i++) data16(0xF800);   // red
    CHECK(st7789_ram(0, 0) == 0xF800);
    CHECK(st7789_ram(239, 239) == 0xF800);
    CHECK(st7789_ram(0, 240) == 0x0000);
    CHECK(st7789_frames() > 0);

    // A sub-window write must touch only its rectangle.
    window(10, 20, 19, 29);
    for (int i = 0; i < 10 * 10; i++) data16(0x001F);     // blue
    CHECK(st7789_ram(10, 20) == 0x001F);
    CHECK(st7789_ram(19, 29) == 0x001F);
    CHECK(st7789_ram(9, 20) == 0xF800);
    CHECK(st7789_ram(20, 20) == 0xF800);

    // Rotation 2 (MX|MY): the driver uses the 240x240 window at row 80, and the
    // panel maps address (0,80) to the bottom-right physical pixel.
    cmd(0x36); data8(0xC0);
    window(0, 80, 239, 319);
    for (int i = 0; i < 240 * 240; i++) data16(0x07E0);   // green
    CHECK(st7789_ram(239, 239) == 0x07E0);
    CHECK(st7789_ram(0, 239) == 0x07E0);
    CHECK(st7789_ram(0, 0) == 0x07E0);
    CHECK(st7789_ram(120, 120) == 0x07E0);

    // Glass bonding: the GeekMagic modules mirror X, so the leftmost visible
    // column is the controller's rightmost column.
    static uint16_t vis[ST7789_GLASS_W * ST7789_GLASS_H];
    CHECK(st7789_visible(NULL) == -1);
    CHECK(st7789_visible(vis) == 0);
    CHECK(vis[0] == st7789_ram(239, 0));
    CHECK(vis[239] == st7789_ram(0, 0));
    st7789_set_mirror(0, 0);
    CHECK(st7789_visible(vis) == 0);
    CHECK(vis[0] == st7789_ram(0, 0));
    st7789_set_mirror(1, 0);

    // Colours, RGB565 decoding and the screenshot itself.
    cmd(0x36); data8(0x00);
    window(0, 0, 239, 239);
    data16(0x1234);
    CHECK(st7789_ram(0, 0) == 0x1234);

    const char *path = "build/st7789-test.ppm";
    CHECK(st7789_save_ppm(path) == 0);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (f) {
        char hdr[32] = {0};
        CHECK(fread(hdr, 1, 15, f) == 15);
        CHECK(strcmp(hdr, "P6\n240 240\n255\n") == 0);
        fseek(f, 0, SEEK_END);
        CHECK(ftell(f) == 15 + 240 * 240 * 3);
        fclose(f);
    }

    // Backlight: the stock firmwares PWM GPIO5, so a pulse within the last
    // 20 ms counts as lit and a steady high level for longer means dark.
    st7789_set_mirror(0, 0);
    st7789_backlight_pin(1, 1000);
    st7789_backlight_pin(0, 1500);
    st7789_tick(1600);
    CHECK(st7789_visible(vis) == 0);
    CHECK(vis[0] == 0x1234);
    st7789_tick(30000);
    CHECK(st7789_visible(vis) == 0);
    CHECK(vis[0] == 0x0000);
    st7789_backlight_pin(1, 31000);
    st7789_tick(31500);
    CHECK(st7789_visible(vis) == 0);
    CHECK(vis[0] == 0x1234);

    if (failures) {
        printf("st7789: %d failure(s)\n", failures);
        return 1;
    }
    printf("st7789: all checks passed (frames %u)\n", st7789_frames());
    return 0;
}
