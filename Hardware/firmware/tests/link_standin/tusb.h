// SPDX-License-Identifier: GPL-3.0-or-later
// Offline CDC FIFO for testing the nonblocking arm notice.
#pragma once
#include <stdint.h>
uint32_t tud_cdc_write_available(void);
uint32_t tud_cdc_write(const void *data, uint32_t len);
uint32_t tud_cdc_write_flush(void);
