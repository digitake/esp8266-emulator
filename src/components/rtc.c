#include "soc_internal.h"
#include "components/rtc.h"

// ---------------------------------------------------------------- RTC block (0x60000700)
// The RTC timer runs from the chip's internal ~150 kHz RC oscillator and keeps counting through deep sleep (it is
// the only thing that does, besides RTC memory and the scratch registers). RTC_CALIB_VALUE reports its period as
// microseconds * 4096, which is what the SDK/Arduino core use to turn deepSleep(us) into RTC ticks.
// Register map (pvvx/esp8266web info/libs/bios/rtc_dtm.c, include/hw/esp8266.h):
//   0x704 SLP_VAL  wake/match value for RTC_COUNTER     0x708 bit 20: enter sleep (rtc_enter_sleep, deep sleep)
//   0x71C COUNTER  free running                         0x720 INT_ENA  0x724 INT_CLR (write 1)  0x728 INT_ST
#define RTC_INT_ENA_OFF 0x720u
static uint32_t rtc_off;                         // RTC_COUNTER = rtc_off + E.tick / ticks-per-RTC-tick
static uint64_t rtc_due = UINT64_MAX;            // E.tick at which RTC_COUNTER reaches SLP_VAL
static uint32_t rtc_st;                          // latched INT_ST bits

static uint64_t rtc_count64(void) { return E.tick * 128ull / (5ull * RTC_CAL_Q12); }
uint32_t soc_rtc_count(void) { return rtc_off + (uint32_t)rtc_count64(); }
uint64_t soc_rtc_ticks(uint32_t n) { return ((uint64_t)n * 5ull * RTC_CAL_Q12 + 127) / 128; }

static void rtc_irq(void)
{
    if (rtc_st & peri[RTC_INT_ENA_OFF / 4] & 7) E.irq_lines |= 1u << INUM_RTC; else E.irq_lines &= ~(1u << INUM_RTC);
    irq_update();
}

// Arm the SLP_VAL match. A value that is not ahead of the counter never matches (the counter would have to wrap).
static void rtc_arm(void)
{
    int32_t delta = (int32_t)(peri[0x704 / 4] - soc_rtc_count());
    rtc_due = delta > 0 ? ((rtc_count64() + (uint64_t)delta) * 5ull * RTC_CAL_Q12 + 127) / 128 : UINT64_MAX;
    soc_schedule();
}

// RTC_CNTL bit 20 after system_deep_sleep_instant() (system_deep_sleep_local_2 -> IO_RTC_2 = 1 << 20): the chip powers down. Everything but the RTC
// domain is lost; the RTC timer wakes it at SLP_VAL by pulsing GPIO16, which only resets the chip if the board wires
// GPIO16 to RST (--gpio16-rst). The main loop owns the sleeping.
static void rtc_enter_sleep(void)
{
    rtc_arm();
    E.sleep_wake_tick = (rtc_due != UINT64_MAX && !E.rtc_unwired) ? rtc_due : UINT64_MAX;
    rtc_due = UINT64_MAX;
    longjmp(E.reset_jmp, RJ_DEEPSLEEP);
}

// Called once the peri[] backing store was cleared (and, for a reset that is not a power cycle, the RTC window restored).
void rtc_reset(bool keep_rtc)
{
    if (!keep_rtc) { rtc_off = (uint32_t)-(int32_t)rtc_count64(); rtc_st = 0; rtc_due = UINT64_MAX; }
    else rtc_arm();
    rtc_irq();
}

int rtc_read(uint32_t off, uint32_t *v)
{
    switch (off) {
    case 0x71C: *v = soc_rtc_count(); return 1;                       // RTC_COUNTER
    case 0x728: *v = rtc_st | 1; return 1;                            // RTC_INT_ST (bit 0 reads set for pm_wait4wakeup(), which polls bits 1:0)
    }
    return 0;
}

// Called after peri[off] was stored.
int rtc_write(uint32_t off, uint32_t v)
{
    switch (off) {
    case 0x704: rtc_arm(); return 1;                              // RTC_SLP_VAL
    case 0x708:                                                   // RTC_CNTL: bit 20 = sleep now
        if (v & (1u << 20)) {
            peri[0x708 / 4] = v & ~(1u << 20);
            // system_deep_sleep_instant() sets 0x744 = 0x20 first; the SDK's modem/light sleep leaves it 0. Light sleep
            // keeps CPU and RAM and only gates the radio, so without a radio it is a no-op here.
            if (peri[0x744 / 4] & 0x20) rtc_enter_sleep();
        }
        return 1;
    case 0x720: rtc_irq(); return 1;                              // RTC_INT_ENA
    case 0x724: rtc_st &= ~v; peri[0x724 / 4] = 0; rtc_irq(); return 1;   // RTC_INT_CLR
    }
    return 0;
}

uint64_t rtc_due_tick(void) { return rtc_due; }

void rtc_event(void)
{
    rtc_due = UINT64_MAX;
    rtc_st |= RTC_INT_MATCH;
    rtc_irq();
}
