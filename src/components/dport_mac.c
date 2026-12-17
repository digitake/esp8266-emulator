#include "soc_internal.h"
#include "components/dport_mac.h"
#include "components/watchdog.h"

// ---------------------------------------------------------------- DPORT / eFuse / WDEV
static uint32_t efuse[4];
// SDK 2.2.2-dev wDev_EnableTransmit writes these eight queue-control registers.
// Bits 31:30 hand a descriptor to the MAC; bits 26:24 select its ACK policy.
// This focused model completes only no-ACK frames (beacons/broadcast), with
// idealized 300 us airtime. It does not implement reception or acknowledged TX.
#define MAC_INT_ENA  0x20c18u
#define MAC_INT_ST   0x20c20u
#define MAC_INT_CLR  0x20c24u
#define MAC_TX_RESULT 0x20c84u
#define MAC_TX_CTL0  0x20dc4u
#define MAC_TX_STRIDE 24u
#define MAC_TX_QUEUES 8u
#define MAC_TX_ENABLE 0xc0000000u
#define MAC_TX_ACK_POLICY 0x07000000u
#define MAC_TX_START_DONE 0x000c0000u
static uint64_t mac_tx_due[MAC_TX_QUEUES];
static uint64_t mac_timer1_due = UINT64_MAX;

static void mac_timer1_schedule(void)
{
    if (!(dport[0x210c8 / 4] & 0x80000000u)) {
        mac_timer1_due = UINT64_MAX;
        return;
    }
    uint64_t target = ((uint64_t)dport[0x210d0 / 4] << 32) | dport[0x210cc / 4];
    uint64_t current = now_us();
    mac_timer1_due = target <= current ? E.tick : E.tick - (E.tick - E.tick_epoch) % 160 + (target - current) * 160;
}


static void mac_irq(void)
{
    // Despite its name, wDev_ProcessFiq is attached by this SDK to interrupt 0.
    // Its NMI vector services timer1; routing MAC status to NMI loses completion.
    if (dport[MAC_INT_ST / 4] & dport[MAC_INT_ENA / 4]) E.irq_lines |= 1u << INUM_WDEV;
    else E.irq_lines &= ~(1u << INUM_WDEV);
    irq_update();
}

uint32_t dport_read(uint32_t off)
{
    switch (off) {
    case 0x50: case 0x54: case 0x58: case 0x5C: return efuse[(off - 0x50) / 4];
    case 0x20C00: return (uint32_t)now_us();                 // WDEV free-running microsecond counter
    // SDK beacon scheduling reads this 64-bit TSF counter. A static zero makes
    // wDev_Get_Next_TBTT loop through a 32-bit beacon-interval wrap each call.
    case 0x21048: return (uint32_t)now_us();
    case 0x2104c: return (uint32_t)(now_us() >> 32);
    case 0x20E44:                                            // WDEV random number register
        rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5;
        return rng_state;
    default: return dport[off / 4];
    }
}

void dport_write(uint32_t off, uint32_t v)
{
    uint32_t old = dport[off / 4];
    if (off == MAC_INT_CLR) {
        dport[MAC_INT_ST / 4] &= ~v;       // write-one-to-clear, before SDK dispatch
        mac_irq();
        soc_schedule();
        return;
    }
    dport[off / 4] = v;
    if (off == MAC_INT_ENA) mac_irq();
    if (off == 0x0C || off == 0x24) {               // flash cache control / IRAM blocks handed to the cache
        if (off == 0x0C && (v & 1)) icache_flush();
        icache_sync();
    }
    if (off == 0x210c8 || off == 0x210cc || off == 0x210d0) {
        mac_timer1_schedule();
        soc_schedule();
    }
    if (off == 0x18 && ((old ^ v) & 8)) {
        wdt_pause(v & 8);
        soc_schedule();
    }
    if (off <= MAC_TX_CTL0 && off >= MAC_TX_CTL0 - (MAC_TX_QUEUES - 1) * MAC_TX_STRIDE &&
        (MAC_TX_CTL0 - off) % MAC_TX_STRIDE == 0) {
        unsigned q = (MAC_TX_CTL0 - off) / MAC_TX_STRIDE;
        if ((v & MAC_TX_ENABLE) != MAC_TX_ENABLE || (v & MAC_TX_ACK_POLICY))
            mac_tx_due[q] = UINT64_MAX;
        else if ((old & MAC_TX_ENABLE) != MAC_TX_ENABLE)
            mac_tx_due[q] = E.tick + 300u * 160u;
        soc_schedule();
    }
    if (off == 0x14 && ((v & 1) ? 160u : 80u) != E.cpu_mhz) cpu_set_freq((v & 1) ? 160 : 80);
}

void dport_mac_reset(void)
{
    mac_timer1_due = UINT64_MAX;
    for (unsigned q = 0; q < MAC_TX_QUEUES; q++) mac_tx_due[q] = UINT64_MAX;
    // eFuse as the SDK's call_user_start_local reads it (base 0x3FEFFE00 + 0x250..0x25C): word 2 bit 15 = ESP8266
    // family (else "Firmware ONLY supports ESP8266!!!"), bit 12 clear = default OUI 18:FE:34, so the MAC is
    // 18:FE:34:EE:B0:01 (NIC bytes made up). Chip identity is independent of
    // capacity: an ESP8266 can have 1 MiB external flash, and ESP8285H16 has 2 MiB.
    efuse[0] = 0x01000000u | (E.chip_profile && E.chip_profile->embedded_flash ? 0x10 : 0);
    efuse[1] = 0x0000EEB0u;
    efuse[2] = 0x00008000u;
    efuse[3] = 0;
}

uint64_t dport_mac_due(void)
{
    uint64_t n = mac_timer1_due;
    // TX_RESULT holds one completion. Preserve it until the driver acknowledges
    // the status, even if another queue has already reached its completion time.
    if (!(dport[MAC_INT_ST / 4] & MAC_TX_START_DONE))
        for (unsigned q = 0; q < MAC_TX_QUEUES; q++) if (mac_tx_due[q] < n) n = mac_tx_due[q];
    return n;
}

void dport_mac_event(uint64_t now)
{
    if (now >= mac_timer1_due) {
        mac_timer1_due = UINT64_MAX;
        dport[0x210c8 / 4] &= ~0x80000000u;
        if (dport[0x21058 / 4] & 0x80000000u) {
            dport[MAC_INT_ST / 4] |= 1u << 26;
            mac_irq();
        }
    }
    if (!(dport[MAC_INT_ST / 4] & MAC_TX_START_DONE)) {
        for (unsigned q = 0; q < MAC_TX_QUEUES; q++) if (now >= mac_tx_due[q]) {
            mac_tx_due[q] = UINT64_MAX;
            dport[(MAC_TX_CTL0 - q * MAC_TX_STRIDE) / 4] &= ~MAC_TX_ENABLE;
            dport[MAC_TX_RESULT / 4] = q << 12;  // queue number; result bits 31:28 = success
            // The SDK handles coalesced TX-start/TX-done: it first records the
            // active frame, then runs lmacProcessTxSuccess and releases it itself.
            dport[MAC_INT_ST / 4] |= MAC_TX_START_DONE;
            mac_irq();
            break;
        }
    }
}
