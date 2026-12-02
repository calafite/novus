#pragma once

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

[[noreturn]] static inline void test_fail_at(const char* file, uint32_t line, const char* expr) {
    fprintf(stderr, "FAIL %s:%u: %s\n", file, line, expr);
    abort();
}

#define TEST_ASSERT(cond) \
    do { \
        if (!(cond)) { \
            test_fail_at(__FILE__, (uint32_t)__LINE__, #cond); \
        } \
    } while (0)

[[gnu::format(printf, 3, 4)]] static inline void test_fmt(char* buf, uint64_t cap, const char* fmt,
                                                           ...) {
    va_list args;
    va_start(args, fmt);
    int32_t written = vsnprintf(buf, (size_t)cap, fmt, args);
    va_end(args);
    if (written < 0 || (uint64_t)written >= cap) {
        test_fail_at(__FILE__, (uint32_t)__LINE__, "test_fmt output exceeds buffer");
    }
}

typedef void (*TestFn)(void);

typedef struct {
    const char* name;
    TestFn fn;
} TestCase;

static inline void test_run_all(const TestCase* cases, uint32_t count) {
    for (uint32_t i = 0; i < count; i += 1) {
        cases[i].fn();
        fprintf(stdout, "PASS %s\n", cases[i].name);
    }
    fprintf(stdout, "Ran %u tests successfully.\n", count);
}
