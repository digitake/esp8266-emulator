// DPORT registers, eFuse, WDEV and the focused MAC TX completion model.
#pragma once
#include <stdint.h>

void     dport_mac_reset(void);
uint32_t dport_read(uint32_t off);
void     dport_write(uint32_t off, uint32_t v);
uint64_t dport_mac_due(void);
void     dport_mac_event(uint64_t now);
