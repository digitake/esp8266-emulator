#include "soc_internal.h"
#include "components/watchdog.h"

// ---------------------------------------------------------------- hardware watchdog
// Register semantics: Cesanta's measured esp_hw_wdt_register.h (a231435), checked
// against this SDK's wdt_init. Bit 2 disables stage 1; reload n = 2^(16+n)
// APB clocks (80 MHz normally), independent of the CPU's x2 setting.
static struct {
    uint32_t ctrl, reload[2], stage, count;
    uint64_t due;
} wdt;

static uint32_t wdt_count(void)
{
    if (!(wdt.ctrl & 1) || wdt.due == UINT64_MAX) return wdt.count;
    return E.tick >= wdt.due ? 0 : (uint32_t)ticks_to_apb(wdt.due - E.tick + 1);
}

static uint32_t wdt_reload(unsigned stage)
{
    return 1u << (16 + (wdt.reload[stage] & 15));
}

static void wdt_feed(void)
{
    wdt.stage = 0;
    wdt.count = wdt_reload(0);
    wdt.due = (wdt.ctrl & 1) && !(dport[0x18 / 4] & 8)
              ? E.tick + apb_to_ticks(wdt.count) : UINT64_MAX;
}

uint32_t wdt_read(uint32_t off)
{
    switch (off) {
    case 0: return wdt.ctrl;
    case 4: return wdt.reload[0];
    case 8: return wdt.reload[1];
    case 12: return wdt_count();
    case 16: return wdt.stage;
    default: return 0;
    }
}

void wdt_write(uint32_t off, uint32_t v)
{
    switch (off) {
    case 0: {
        uint32_t old = wdt.ctrl;
        wdt.count = wdt_count();
        wdt.ctrl = v;
        if (!(v & 1)) wdt.due = UINT64_MAX;
        else if (!(old & 1)) wdt_feed();
        break;
    }
    case 4: wdt.reload[0] = v & 15; break;
    case 8: wdt.reload[1] = v & 15; break;
    case 20: if ((v & 0xff) == 0x73) wdt_feed(); break;
    case 24: if ((v & 0xff) == 0x73) wdt.stage = 0; break;
    }
    soc_schedule();
}

void wdt_event(void)
{
    while (E.tick >= wdt.due) {
        if ((wdt.ctrl & 4) || (wdt.stage && !(wdt.ctrl & 2))) emu_watchdog_reset();
        if (!wdt.stage) {
            wdt.stage = 1;
            if (dport[1] & 1) irq_raise_edge(INUM_WDT);
        }
        wdt.count = wdt_reload((wdt.ctrl & 2) ? 0 : 1);
        wdt.due += 2ull * wdt.count;
    }
}

void wdt_reset(void)
{
    memset(&wdt, 0, sizeof wdt);
    wdt.due = UINT64_MAX;
}

uint64_t wdt_due(void) { return wdt.due; }

// DPORT 0x18 bit 3: the watchdog holds while the chip is paused (it keeps the count and resumes from it).
void wdt_pause(int on)
{
    if (on) { wdt.count = wdt_count(); wdt.due = UINT64_MAX; }
    else if (wdt.ctrl & 1) wdt.due = E.tick + apb_to_ticks(wdt.count);
}
