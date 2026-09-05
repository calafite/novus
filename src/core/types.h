#pragma once

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

typedef enum : uint8_t {
    STATUS_OK = 0,
    STATUS_ERR_OOM,
    STATUS_ERR_IO,
    STATUS_ERR_INVALID,
    STATUS_ERR_NOT_FOUND,
    STATUS_ERR_OVERFLOW,
    STATUS_ERR_BUSY,
} ExecStatus;

typedef struct {
    uint32_t raw;
} NodeId;

constexpr NodeId NODE_NULL = { .raw = 0 };

static inline bool node_id_is_null(NodeId id) {
    return id.raw == 0;
}

static inline bool node_id_eq(NodeId a, NodeId b) {
    return a.raw == b.raw;
}

static inline uint8_t u8_from_u32(uint32_t v) {
    assert(v <= UINT8_MAX);
    return (uint8_t)v;
}

static inline uint8_t u8_from_size(size_t v) {
    assert(v <= UINT8_MAX);
    return (uint8_t)v;
}

static inline uint16_t u16_from_u32(uint32_t v) {
    assert(v <= UINT16_MAX);
    return (uint16_t)v;
}

static inline uint16_t u16_from_size(size_t v) {
    assert(v <= UINT16_MAX);
    return (uint16_t)v;
}

static inline uint32_t u32_from_u64(uint64_t v) {
    assert(v <= UINT32_MAX);
    return (uint32_t)v;
}

static inline uint32_t u32_from_size(size_t v) {
    assert(v <= UINT32_MAX);
    return (uint32_t)v;
}

static inline int32_t i32_from_size(size_t v) {
    assert(v <= (size_t)INT32_MAX);
    return (int32_t)v;
}

static inline bool is_pow2_size(size_t x) {
    return x != 0 && (x & (x - 1)) == 0;
}

static inline size_t min_size(size_t a, size_t b) {
    return a < b ? a : b;
}

static inline size_t max_size(size_t a, size_t b) {
    return a > b ? a : b;
}

static inline uint64_t min_u64(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

static inline uint64_t max_u64(uint64_t a, uint64_t b) {
    return a > b ? a : b;
}
