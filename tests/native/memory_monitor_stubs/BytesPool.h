#pragma once
#include <cstddef>
struct BytesPoolConfig {
    static constexpr size_t TINY_SLOTS = 1;
    static constexpr size_t SMALL_SLOTS = 1;
    static constexpr size_t MEDIUM_SLOTS = 1;
    static constexpr size_t LARGE_SLOTS = 1;
};
class BytesPool {
public:
    static BytesPool& instance() { static BytesPool pool; return pool; }
    size_t tiny_in_use() const { return 0; }
    size_t small_in_use() const { return 0; }
    size_t medium_in_use() const { return 0; }
    size_t large_in_use() const { return 0; }
    size_t pool_hits() const { return 0; }
    size_t pool_misses() const { return 0; }
    size_t fallback_count() const { return 0; }
};
