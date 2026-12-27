/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#include "core/clock.h"

#include "core/types.h"

#include <assert.h>
#include <stdint.h>
#include <time.h>

constexpr uint32_t CLOCK_MS_PER_MINUTE = 60000;
constexpr uint32_t CLOCK_NS_PER_MS = 1000000;
constexpr uint32_t CLOCK_SECONDS_PER_MINUTE = 60;
constexpr uint32_t CLOCK_MINUTES_PER_HOUR = 60;

/**
 * read the local wall-clock time as minutes since midnight.
 *
 * asserts out_minute is non-null and validates hour and minute bounds returned by POSIX.
 *
 * @param out_minute non-null output receiving minutes since local midnight
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO if time lookup or conversion
 * fails
 */
[[nodiscard]] ExecStatus clock_local_minute_of_day(uint16_t* out_minute) {
    assert(out_minute != nullptr);
    time_t now = time(nullptr);
    struct tm local = { 0 };
    if (now == (time_t)-1 || localtime_r(&now, &local) == nullptr) {
        return STATUS_ERR_IO;
    }
    if (local.tm_hour < 0 || local.tm_hour > 23 || local.tm_min < 0 || local.tm_min > 59) {
        return STATUS_ERR_IO;
    }
    uint32_t minute = (uint32_t)local.tm_hour * CLOCK_MINUTES_PER_HOUR + (uint32_t)local.tm_min;
    *out_minute = u16_from_u32(minute);
    return STATUS_OK;
}

/**
 * compute milliseconds remaining until the wall clock advances to the next minute.
 *
 * falls back to a full minute delay when clock_gettime fails.
 *
 * @return milliseconds until the next minute boundary, between 1 and 60000
 */
uint32_t clock_ms_until_next_minute(void) {
    struct timespec now_spec = { 0 };
    if (clock_gettime(CLOCK_REALTIME, &now_spec) != 0) {
        return CLOCK_MS_PER_MINUTE;
    }
    uint64_t into_minute_ms = ((uint64_t)now_spec.tv_sec % CLOCK_SECONDS_PER_MINUTE) * 1000ULL
                              + (uint64_t)now_spec.tv_nsec / CLOCK_NS_PER_MS;
    return u32_from_u64((uint64_t)CLOCK_MS_PER_MINUTE - into_minute_ms);
}
