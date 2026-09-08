#pragma once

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
