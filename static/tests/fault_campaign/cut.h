#pragma once
#include "fault.h"
#include <setjmp.h>

/* Drop the entire write stack before the backend can classify or clean up.
 * Keep media and plan in static storage across longjmp. */
static jmp_buf t6_reset;
static t6_plan_t t6_program;
static unsigned t6_prefix;

static inline void t6_cut_page(uint8_t *destination, const uint8_t *page, bool *programmed)
{
    if (!t6_fault_hit(&t6_program, T6_CUT))
        return;
    assert(t6_prefix <= 256u);
    if (programmed && t6_prefix)
        *programmed = true;
    for (unsigned i = 0; i < t6_prefix; ++i)
        destination[i] &= page[i];
    longjmp(t6_reset, 1);
}
