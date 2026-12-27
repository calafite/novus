/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"

#include <stdint.h>

constexpr uint16_t CLOCK_MINUTES_PER_DAY = 1440;

/**
 * read the local wall-clock time as minutes since midnight.
 *
 * writes a value from 0 to CLOCK_MINUTES_PER_DAY minus 1 into out_minute on success.
 *
 * @param out_minute non-null output receiving minutes since local midnight
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO if wall-clock conversion fails
 */
[[nodiscard]] ExecStatus clock_local_minute_of_day(uint16_t* out_minute);

/**
 * compute milliseconds remaining until the wall clock advances to the next minute.
 *
 * returns CLOCK_MS_PER_MINUTE if the realtime clock cannot be queried.
 *
 * @return milliseconds until the next minute boundary, between 1 and 60000
 */
uint32_t clock_ms_until_next_minute(void);
