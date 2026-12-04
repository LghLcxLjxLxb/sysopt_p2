#pragma once

#include <cstddef>
#include <cstdlib>

namespace xobo {

inline size_t resolve_fast_map_capacity(const char *log2_value,
                                        size_t automatic_capacity,
                                        size_t hard_max_capacity) {
    if (log2_value == nullptr || *log2_value == '\0') return automatic_capacity;

    char *end = nullptr;
    const unsigned long long log2_capacity = std::strtoull(log2_value, &end, 10);
    if (end == log2_value || *end != '\0' || log2_capacity >= sizeof(size_t) * 8) {
        return automatic_capacity;
    }

    const size_t requested_capacity = size_t{1} << log2_capacity;
    if (requested_capacity < automatic_capacity) return automatic_capacity;
    if (hard_max_capacity < automatic_capacity) return automatic_capacity;
    if (requested_capacity > hard_max_capacity) return hard_max_capacity;
    return requested_capacity;
}

}  // namespace xobo
