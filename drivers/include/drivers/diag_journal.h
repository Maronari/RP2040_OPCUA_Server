#pragma once
#include "drivers/watchdog_driver.h"

#define DIAG_PAGE_BYTES 256u

/* Single writer, static SRAM page borrowed for this call only. Returns the
 * committed boot number, or zero on failure (including counter exhaustion). */
uint32_t diag_journal_append(watchdog_evidence_t evidence, uint8_t page[DIAG_PAGE_BYTES]);
