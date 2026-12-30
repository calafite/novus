/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-29
 */
#include "core/clock.h"

#include "core/byte_buffer.h"
#include "core/slice.h"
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

/**
 * read the processor time used by the calling thread, which excludes time spent waiting.
 *
 * @return nanoseconds of processor time, or zero if the clock cannot be read
 */
[[nodiscard]] u64 clock_cpu_ns(void) {
    struct timespec used = { 0 };
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &used) != 0) {
        return 0U;
    }
    return static_cast(u64, used.tv_sec) * 1000000000ULL + static_cast(u64, used.tv_nsec);
}

/**
 * return the time of a clock that never goes back.
 *
 * @return nanoseconds since an arbitrary start, or zero if unavailable.
 */
[[nodiscard]] u64 clock_mono_ns(void) {
    struct timespec now = { 0 };
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0U;
    }
    return static_cast(u64, now.tv_sec) * 1000000000ULL + static_cast(u64, now.tv_nsec);
}

/**
 * format the current local time with the given strftime directives.
 *
 * the formatter reports both an empty result and a full buffer as zero bytes, so a leading
 * marker byte is added to every format and dropped from the result. the format comes from the
 * user at run time, so the compiler check for literal formats is off for that one call; a bad
 * directive can only give odd text, since the output is bounded and no arguments are read.
 *
 * @param format directives without a NUL, at most CLOCK_FORMAT_MAX bytes
 * @param out non-null buffer receiving the formatted text
 * @return success, or an invalid, overflow, clock, or allocation error
 */
[[nodiscard]] ExecStatus clock_format_local(ByteSlice format, ByteBuffer* out) {
    assert(out != nullptr);
    byte_buffer_clear(out);
    if (format.len > CLOCK_FORMAT_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    char pattern[CLOCK_FORMAT_MAX + 2U] = { '.' };
    for (u64 index = 0U; index < format.len; index += 1U) {
        if (format.ptr[index] == 0U) {
            return STATUS_ERR_INVALID;
        }
        pattern[index + 1U] = static_cast(char, format.ptr[index]);
    }
    time_t now = time(nullptr);
    struct tm local = { 0 };
    if (now == static_cast(time_t, -1) || localtime_r(&now, &local) == nullptr) {
        return STATUS_ERR_IO;
    }
    char text[CLOCK_TEXT_MAX + 2U];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    usize length = strftime(text, sizeof(text), pattern, &local);
#pragma GCC diagnostic pop
    if (length == 0U) {
        return STATUS_ERR_OVERFLOW;
    }
    return byte_buffer_append(
        out, slice_from_parts(reinterpret_cast(const u8*, text) + 1, length - 1U)
    );
}
