/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-29
 */
#pragma once

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u16 CLOCK_MINUTES_PER_DAY = 1440;
constexpr u64 CLOCK_FORMAT_MAX = 128U;
constexpr u64 CLOCK_TEXT_MAX = 256U;

/**
 * read the local wall-clock time as minutes since midnight.
 *
 * writes a value from 0 to CLOCK_MINUTES_PER_DAY minus 1 into out_minute on success.
 *
 * @param out_minute non-null output receiving minutes since local midnight
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO if wall-clock conversion fails
 */
[[nodiscard]] ExecStatus clock_local_minute(u16* out_minute);

/**
 * compute milliseconds remaining until the wall clock advances to the next minute.
 *
 * returns CLOCK_MS_PER_MINUTE if the realtime clock cannot be queried.
 *
 * @return milliseconds until the next minute boundary, between 1 and 60000
 */
u32 clock_minute_wait(void);

/**
 * read the processor time used by the calling thread, which excludes time spent waiting.
 *
 * @return nanoseconds of processor time, or zero if the clock cannot be read
 */
[[nodiscard]] u64 clock_cpu_ns(void);

/**
 * return the time of a clock that never goes back. much cheaper to read than
 * clock_cpu_ns, and never behind it over the same span.
 *
 * @return nanoseconds since an arbitrary start, or zero if unavailable.
 */
[[nodiscard]] u64 clock_mono_ns(void);

/**
 * format the current local time with the given strftime directives.
 *
 * the output buffer is cleared first. an empty format gives empty text.
 *
 * @param format directives without a NUL, at most CLOCK_FORMAT_MAX bytes
 * @param out non-null buffer receiving the formatted text
 * @return success, STATUS_ERR_INVALID for a NUL in the format, STATUS_ERR_OVERFLOW when the
 * format is too long or the text needs more than CLOCK_TEXT_MAX bytes, STATUS_ERR_IO when the
 * clock cannot be read, or an allocation error
 */
[[nodiscard]] ExecStatus clock_format_local(ByteSlice format, ByteBuffer* out);
