#ifndef TFT_SPI_H
#define TFT_SPI_H

#include <stdbool.h>
#include <stdint.h>

// Dedicated MIPI DBI Type C SPI TFT component: ST7735 / ST7789 / ILI9341 / ILI9488 / GC9A01 / ST7796
#define TFT_MAX_W 480
#define TFT_MAX_H 480

enum {
    TFT_CTRL_ST7735  = 0,
    TFT_CTRL_ST7789  = 1,
    TFT_CTRL_ILI9341 = 2,
    TFT_CTRL_ILI9488 = 3,
    TFT_CTRL_GC9A01  = 4,
    TFT_CTRL_ST7796  = 5,
};

// Bus integration hooks called from soc.c (HSPI and bit-banged SPI)
bool     tft_spi_hspi_active(uint32_t gpio_out, int *dc_out);
void     tft_spi_feed_byte(uint8_t b, int dc);
void     tft_spi_bitbang_step(int (*pin_level_fn)(int), uint64_t *tx_bytes);
uint64_t tft_spi_pixel_count(void);

#endif // TFT_SPI_H
