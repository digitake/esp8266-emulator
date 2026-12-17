// RTC timer, sleep and wake (peripheral window 0x60000700, except GPIO16 which is in gpio.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define RTC_CAL_Q12   27307u                 // 6.667 us per RTC tick = 150.0 kHz
#define RTC_INT_MATCH 1u                     // INT_ST bit 0: RTC_COUNTER reached SLP_VAL

void     rtc_reset(bool keep_rtc);           // after the peri[] backing store was restored
int      rtc_read(uint32_t off, uint32_t *v);   // 1 when handled
int      rtc_write(uint32_t off, uint32_t v);
uint64_t rtc_due_tick(void);
void     rtc_event(void);
