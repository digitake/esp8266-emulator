// Core state shared by the peripheral models in src/components/ and the memory map / scheduler in src/soc.c.
// A component includes this plus the headers of the components it talks to; it never reaches into another component's
// statics. soc.c is the only place that knows which register window belongs to which component (peri_read/peri_write),
// in which order events run (soc_events), and what a reset does (soc_reset).
#pragma once
#include "emu.h"
#include <string.h>

#define SLICE_TICKS (160u * 1000u)   // return to the host loop every 1 ms of virtual time

extern uint32_t peri[PERI_SIZE / 4];      // 0x60000000..0x60000FFF backing store
extern uint32_t dport[DPORT_SIZE / 4];    // 0x3FF00000..0x3FF3FFFF backing store
extern uint32_t rng_state;

static inline uint32_t rd32le(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
