#pragma once
// Minimal TFT_eSPI replacement for ESP8266 bare-metal (nosdk8266) targeting an ILI9341 over HSPI.
// Pins: SCLK=14, MOSI=13 (HSPI), DC=GPIO5, CS=GPIO15 (driven by software). Not the real library.
#include <Arduino.h>
#ifndef PI
#define PI 3.1415926535897932384626433832795
#endif
#define TFT_BLACK 0x0000
#define TFT_DC_PIN 5
#define TFT_CS_PIN 15
class TFT_eSPI {
  static void waitIdle() { while (SPI1CMD & SPIBUSY) {} }
  static void sendBytes(const uint8_t *p, uint32_t n) {
    while (n) {
      uint32_t c = n > 64 ? 64 : n;
      waitIdle();
      uint32_t words = (c + 3) / 4;
      for (uint32_t i = 0; i < words; i++) {
        uint32_t w = 0; for (uint32_t b = 0; b < 4; b++) { uint32_t k = i*4+b; if (k < c) w |= (uint32_t)p[k] << (8*b); }
        (&SPI1W0)[i] = w;
      }
      SPI1U1 = ((c*8 - 1) << SPILMOSI) | (7u << SPILMISO);
      SPI1CMD |= SPIBUSY;
      p += c; n -= c;
    }
  }
  void cmd(uint8_t c) { waitIdle(); digitalWrite(TFT_DC_PIN, 0); sendBytes(&c, 1); waitIdle(); digitalWrite(TFT_DC_PIN, 1); }
  void data(const uint8_t *d, uint32_t n) { sendBytes(d, n); }
  void d8(uint8_t v) { sendBytes(&v, 1); }
  void csLow() { digitalWrite(TFT_CS_PIN, 0); }
  void csHigh() { waitIdle(); digitalWrite(TFT_CS_PIN, 1); }
  int w_ = 240, h_ = 320;
public:
  void init() {
    pinMode(TFT_DC_PIN, OUTPUT); pinMode(TFT_CS_PIN, OUTPUT);
    digitalWrite(TFT_CS_PIN, 1); digitalWrite(TFT_DC_PIN, 1);
    for (int pin = 12; pin <= 14; ++pin) { volatile uint32_t *m = nosdk_iomux_reg(pin); *m = (*m & ~0x1B0u) | (2u << 4); }
    SPI1C = 0; SPI1CLK = nosdk_spi_clk_reg(40000000u);
    SPI1U = (1u << 27) | (1u << 0) | (1u << 6); SPI1U1 = (7u << SPILMOSI); SPI1C1 = 0;
    csLow();
    cmd(0x01); delay(5);          // SWRESET
    cmd(0x11); delay(120);        // SLPOUT
    cmd(0x3A); d8(0x55);          // COLMOD 16 bit
    cmd(0x36); d8(0x48);          // MADCTL portrait
    cmd(0x29);                    // DISPON
    csHigh();
  }
  void setRotation(uint8_t r) {
    static const uint8_t mad[4] = {0x48, 0x28, 0x88, 0xE8};  // TFT_eSPI ILI9341: MX|BGR, MV|BGR, MY|BGR, MX|MY|MV|BGR
    csLow(); cmd(0x36); d8(mad[r & 3]); csHigh();
    if (r & 1) { w_ = 320; h_ = 240; } else { w_ = 240; h_ = 320; }
  }
  void startWrite() { csLow(); }
  void endWrite() { csHigh(); }
  void setAddrWindow(int32_t x, int32_t y, int32_t w, int32_t h) {
    int32_t x1 = x + w - 1, y1 = y + h - 1;
    uint8_t a[4] = {(uint8_t)(x >> 8), (uint8_t)x, (uint8_t)(x1 >> 8), (uint8_t)x1};
    uint8_t b[4] = {(uint8_t)(y >> 8), (uint8_t)y, (uint8_t)(y1 >> 8), (uint8_t)y1};
    cmd(0x2A); data(a, 4); cmd(0x2B); data(b, 4); cmd(0x2C);
  }
  // Sends pixels in memory byte order, like TFT_eSPI with _swapBytes == false.
  void pushPixels(const void *p, uint32_t n) { data((const uint8_t *)p, n * 2); }
  void fillScreen(uint32_t c) {
    csLow(); setAddrWindow(0, 0, w_, h_);
    uint8_t line[128]; for (int i = 0; i < 64; i++) { line[i*2] = c >> 8; line[i*2+1] = c; }
    for (uint32_t n = (uint32_t)w_ * h_; n;) { uint32_t k = n > 64 ? 64 : n; data(line, k*2); n -= k; }
    csHigh();
  }
};
