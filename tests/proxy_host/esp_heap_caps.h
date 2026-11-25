#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
inline auto heap_caps_malloc(std::size_t n, int) { return std::malloc(n); }
inline std::size_t heap_caps_get_total_size(int) { return 8 * 1024 * 1024; }
inline std::size_t heap_caps_get_largest_free_block(int) { return 8 * 1024 * 1024; }
