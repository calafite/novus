#pragma once

#include "core/types.h"

#include <stdint.h>

constexpr uint16_t CLOCK_MINUTES_PER_DAY = 1440;

/* Local wall-clock time as minutes since midnight, 0 to CLOCK_MINUTES_PER_DAY - 1. */
[[nodiscard]] ExecStatus clock_local_minute_of_day(uint16_t* out_minute);

/* Milliseconds from now until the wall clock's minute changes, between 1 and 60000. */
uint32_t clock_ms_until_next_minute(void);
