/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-29
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

/**
 * return the root heap allocator used by unit test executables.
 *
 * @return heap allocator handle for test-owned resources.
 */
static inline Allocator test_allocator(void) {
    return allocator_heap();
}

/**
 * report a failed assertion location and expression, then abort the test process.
 *
 * @param file source file path where the failure occurred
 * @param line one-based line number of the failing assertion
 * @param expr stringified failing condition expression
 */
[[noreturn]] static inline void test_fail_at(const char* file, u32 line, const char* expr) {
    fprintf(stderr, "FAIL %s:%u: %s\n", file, line, expr);
    abort();
}

#define TEST_ASSERT(cond) \
    do { \
        if (!(cond)) { \
            test_fail_at(__FILE__, static_cast(u32, __LINE__), #cond); \
        } \
    } while (0)

/**
 * format text into a fixed-size output buffer, aborting on encoding error or truncation.
 *
 * @param buffer destination character buffer
 * @param capacity total buffer capacity in bytes including null terminator
 * @param format printf-style format string
 */
[[gnu::format(printf, 3, 4)]] static inline void test_fmt(
    char* buffer,
    u64 capacity,
    const char* format,
    ...
) {
    va_list args;
    va_start(args, format);
    i32 written = vsnprintf(buffer, static_cast(usize, capacity), format, args);
    va_end(args);
    if (written < 0 || static_cast(u64, written) >= capacity) {
        test_fail_at(__FILE__, static_cast(u32, __LINE__), "test_fmt output exceeds buffer");
    }
}

typedef void (*TestFn)(void);

typedef struct {
    const char* name;
    TestFn fn;
} TestCase;

/**
 * execute each registered test case sequentially and report completion to stdout.
 *
 * @param cases array of test case descriptors
 * @param count number of entries in cases
 */
static inline void test_run_all(const TestCase* cases, u32 count) {
    for (u32 index = 0; index < count; index += 1U) {
        cases[index].fn();
        fprintf(stdout, "PASS %s\n", cases[index].name);
    }
    fprintf(stdout, "Ran %u tests successfully.\n", count);
}
