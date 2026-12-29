/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-29
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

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

typedef struct {
    pid_t child;
    u32 index;
} TestChild;

constexpr u32 TEST_MAX_WORKERS = 64U;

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

/**
 * wait for one active child process and record pass or failure status.
 *
 * @param cases array of test case descriptors
 * @param active array of currently running child descriptors
 * @param active_count pointer to number of entries in active
 * @param failed_name output updated with the first failing test case name
 */
static inline void test_reap_child(
    const TestCase* cases,
    TestChild* active,
    u32* active_count,
    const char** failed_name
) {
    i32 status = 0;
    pid_t done = -1;
    do {
        done = waitpid(-1, &status, 0);
    } while (done < 0 && errno == EINTR);
    if (done < 0) {
        test_fail_at(__FILE__, static_cast(u32, __LINE__), "waitpid failed");
    }
    u32 found = *active_count;
    for (u32 slot = 0; slot < *active_count; slot += 1U) {
        if (active[slot].child == done) {
            found = slot;
            break;
        }
    }
    if (found >= *active_count) {
        return;
    }
    u32 case_index = active[found].index;
    active[found] = active[*active_count - 1U];
    *active_count -= 1U;
    bool exited_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!exited_ok) {
        if (*failed_name == nullptr) {
            *failed_name = cases[case_index].name;
        }
        return;
    }
    fprintf(stdout, "PASS %s\n", cases[case_index].name);
}

/**
 * execute registered test cases concurrently in forked child processes.
 *
 * @param cases array of test case descriptors
 * @param count number of entries in cases
 * @param workers maximum concurrent child processes
 */
static inline void test_run_parallel(const TestCase* cases, u32 count, u32 workers) {
    if (workers <= 1U || count <= 1U) {
        test_run_all(cases, count);
        return;
    }
    if (getenv("NOVUS_TEST_SERIAL") != nullptr) {
        test_run_all(cases, count);
        return;
    }
    u32 limit = workers;
    if (limit > count) {
        limit = count;
    }
    if (limit > TEST_MAX_WORKERS) {
        limit = TEST_MAX_WORKERS;
    }
    TestChild active[TEST_MAX_WORKERS];
    u32 active_count = 0;
    u32 next_index = 0;
    const char* failed_name = nullptr;
    while (next_index < count && failed_name == nullptr) {
        if (active_count >= limit) {
            test_reap_child(cases, active, &active_count, &failed_name);
            continue;
        }
        static_cast(void, fflush(stdout));
        static_cast(void, fflush(stderr));
        pid_t child = fork();
        if (child < 0) {
            test_fail_at(__FILE__, static_cast(u32, __LINE__), "fork failed");
        }
        if (child == 0) {
            cases[next_index].fn();
            static_cast(void, fflush(stdout));
            static_cast(void, fflush(stderr));
            exit(0);
        }
        active[active_count].child = child;
        active[active_count].index = next_index;
        active_count += 1U;
        next_index += 1U;
    }
    while (active_count > 0U) {
        test_reap_child(cases, active, &active_count, &failed_name);
    }
    if (failed_name != nullptr) {
        test_fail_at(__FILE__, static_cast(u32, __LINE__), failed_name);
    }
    fprintf(stdout, "Ran %u tests successfully.\n", count);
}
