/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "core/clock.h"

#include "core/types.h"

#include <assert.h>
#include <time.h>

static constexpr u32 CLOCK_MS_PER_MINUTE = 60000;
static constexpr u32 CLOCK_NS_PER_MS = 1000000;
static constexpr u32 CLOCK_SECONDS_PER_MINUTE = 60;
static constexpr u32 CLOCK_MINUTES_PER_HOUR = 60;

/**
 * read the local wall-clock time as minutes since midnight.
 *
 * asserts out_minute is non-null and validates hour and minute bounds returned by POSIX.
 *
 * @param out_minute non-null output receiving minutes since local midnight
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO if time lookup or conversion
 * fails
 */
[[nodiscard]] ExecStatus clock_local_minute(u16* out_minute) {
    assert(out_minute != nullptr);
    time_t now = time(nullptr);
    struct tm local = { 0 };
    if (now == static_cast(time_t, -1) || localtime_r(&now, &local) == nullptr) {
        return STATUS_ERR_IO;
    }
    bool hour_ok = local.tm_hour >= 0 && local.tm_hour <= 23;
    bool min_ok = local.tm_min >= 0 && local.tm_min <= 59;
    if (!hour_ok || !min_ok) {
        return STATUS_ERR_IO;
    }
    u32 minute =
        static_cast(u32, local.tm_hour) * CLOCK_MINUTES_PER_HOUR + static_cast(u32, local.tm_min);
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
u32 clock_minute_wait(void) {
    struct timespec now_spec = { 0 };
    if (clock_gettime(CLOCK_REALTIME, &now_spec) != 0) {
        return CLOCK_MS_PER_MINUTE;
    }
    u64 into_minute_ms = (static_cast(u64, now_spec.tv_sec) % CLOCK_SECONDS_PER_MINUTE) * 1000ULL
                         + static_cast(u64, now_spec.tv_nsec) / CLOCK_NS_PER_MS;
    return u32_from_u64(static_cast(u64, CLOCK_MS_PER_MINUTE) - into_minute_ms);
}
