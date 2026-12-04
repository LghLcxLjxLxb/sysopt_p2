#include "xobo/Instrumentation/FastMapConfig.hpp"

#include <cstdlib>
#include <iostream>

int main() {
    constexpr size_t automatic_capacity = 8192;
    constexpr size_t hard_max_capacity = size_t{1} << 24;

    const size_t actual = xobo::resolve_fast_map_capacity(
        "16", automatic_capacity, hard_max_capacity);
    if (actual != 65536) {
        std::cerr << "expected capacity 65536, got " << actual << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
