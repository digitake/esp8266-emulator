#include "soc_internal.h"
#include "components/timers.h"

// ---------------------------------------------------------------- FRC1 / FRC2 timers
typedef struct { uint32_t load, ctrl, count_at; uint64_t ref, expire; int running; } frc1_t;
typedef struct { uint32_t ctrl, count_at, alarm; uint64_t ref, alarm_tick; } frc2_t;
static frc1_t frc1;
static frc2_t frc2;

// The FRC timers count APB clocks / prescaler (1, 16, 256). apb_used is the APB clock the references below were taken at,
// so a clock change can snapshot the counts first (timers_clock_changed).
static uint32_t apb_used = 80000;
static uint32_t frc_prescale(uint32_t ctrl)
{
    uint32_t ps = (ctrl >> 2) & 3;
    return ps == 0 ? 1 : ps == 1 ? 16 : 256;
}
static uint64_t frc_ticks(uint64_t counts, uint32_t ctrl)     // timebase ticks for 'counts' timer counts
{
    return (counts * frc_prescale(ctrl) * 160000ull + apb_used / 2) / apb_used;
}
static uint64_t frc_counts(uint64_t ticks, uint32_t ctrl)     // whole timer counts in 'ticks'
{
    return ticks * apb_used / 160000ull / frc_prescale(ctrl);
}

static uint32_t frc1_count(void)
{
    if (!frc1.running) return frc1.count_at;
    uint64_t el = frc_counts(E.tick - frc1.ref, frc1.ctrl);
    return el >= frc1.count_at ? 0 : frc1.count_at - (uint32_t)el;
}

static void frc1_start(void)
{
    frc1.ref = E.tick;
    frc1.running = (frc1.ctrl & 0x80) && frc1.count_at;
    if (frc1.running) frc1.expire = E.tick + frc_ticks(frc1.count_at, frc1.ctrl);
}

static uint32_t frc2_count(void)
{
    if (!(frc2.ctrl & 0x80)) return frc2.count_at;
    return frc2.count_at + (uint32_t)frc_counts(E.tick - frc2.ref, frc2.ctrl);
}

static void frc2_rebase(void)
{
    frc2.count_at = frc2_count();
    frc2.ref = E.tick;
}

static void frc2_sched(void)
{
    if (!(frc2.ctrl & 0x80)) { frc2.alarm_tick = UINT64_MAX; return; }
    uint32_t now = frc2_count();
    uint32_t d = frc2.alarm - now;
    // ticks already elapsed in the current FRC2 period are kept so the alarm lands on the count edge
    frc2.alarm_tick = frc2.ref + frc_ticks((uint64_t)(now - frc2.count_at) + d, frc2.ctrl);
    if (frc2.alarm_tick < E.tick) frc2.alarm_tick = E.tick;
}

uint32_t timer_read(uint32_t off)
{
    switch (off) {
    case 0x00: return frc1.load;
    case 0x04: return frc1_count();
    case 0x08: return frc1.ctrl;
    case 0x20: return frc2.count_at;
    case 0x24: return frc2_count();
    case 0x28: return frc2.ctrl;
    case 0x30: return frc2.alarm;
    default:   return peri[(0x600 + off) / 4];
    }
}

void timer_write(uint32_t off, uint32_t v)
{
    switch (off) {
    case 0x00: frc1.load = v & 0x7FFFFF; frc1.count_at = frc1.load; frc1_start(); break;
    case 0x08: frc1.count_at = frc1_count(); frc1.ctrl = v; frc1_start(); break;
    case 0x0C: break;                                       // FRC1 int clear
    case 0x20: frc2.count_at = v; frc2.ref = E.tick; frc2_sched(); break;
    case 0x28: frc2_rebase(); frc2.ctrl = v; frc2_sched(); break;
    case 0x2C: break;                                       // FRC2 int clear
    case 0x30: frc2.alarm = v; frc2_sched(); break;
    default:   peri[(0x600 + off) / 4] = v; return;
    }
    soc_schedule();
}

void timers_reset(void)
{
    memset(&frc1, 0, sizeof frc1);
    memset(&frc2, 0, sizeof frc2);
    frc2.alarm_tick = UINT64_MAX;
    apb_used = E.apb_khz ? E.apb_khz : 80000;
}

void timers_clock_changed(void)
{
    if (apb_used == E.apb_khz) return;
    if (frc1.running) { frc1.count_at = frc1_count(); frc1.ref = E.tick; }
    if (frc2.ctrl & 0x80) frc2_rebase();
    apb_used = E.apb_khz;
    if (frc1.running) frc1.expire = E.tick + frc_ticks(frc1.count_at, frc1.ctrl);
    frc2_sched();
}

uint64_t timers_due(void)
{
    uint64_t n = UINT64_MAX;
    if (frc1.running && frc1.expire < n) n = frc1.expire;
    if (frc2.alarm_tick < n) n = frc2.alarm_tick;
    return n;
}

void timers_event(uint64_t now)
{
    if (frc1.running && now >= frc1.expire) {
        int nmi = dport[0] & 1;
        // DPORT EDGE_INT_ENABLE bit 1 (TM1_EDGE_INT_ENABLE) gates the FRC1 interrupt: hwtest17 on real hardware never saw it without the bit.
        if (dport[1] & 2) irq_raise_edge(nmi ? INUM_NMI : INUM_FRC1);
        if ((frc1.ctrl & 0x40) && frc1.load) {
            frc1.count_at = frc1.load;
            frc1.ref = frc1.expire;
            frc1.expire += frc_ticks(frc1.load, frc1.ctrl);
        } else {
            frc1.count_at = 0;
            frc1.running = 0;
        }
    }
    if (now >= frc2.alarm_tick) {
        if (dport[1] & 4) irq_raise_edge(INUM_FRC2);       // hwtest17 (real chip, v4): FRC2 reports only with EDGE_INT_ENABLE bit 2; bits 1, 3 and 4 alone do not
        frc2.alarm_tick += frc_ticks(0x100000000ull, frc2.ctrl);
    }
}
