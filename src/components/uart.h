// UART0/UART1 model (peripheral windows 0x60000000 and 0x60000F00).
#pragma once
#include <stdint.h>

void     uart_reset(void);
uint32_t uart_read(int u, uint32_t off);
void     uart_write(int u, uint32_t off, uint32_t v);
void     uart_update(int u);                 // advance the TX shifter / RX queue to E.tick
void     uart_update_if_due(int u, uint64_t now);
uint64_t uart_due(void);                     // next tick at which uart_update must run (UINT64_MAX: idle)
