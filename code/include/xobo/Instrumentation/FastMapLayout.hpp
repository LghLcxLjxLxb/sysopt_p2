#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <istream>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace xobo {

using IcallTargetHeat = std::unordered_map<uint64_t, uint64_t>;

inline IcallTargetHeat load_icall_target_heat(std::istream &input) {
    IcallTargetHeat heat;
    std::string line;
    while (std::getline(input, line)) {
        if (line.rfind("site=", 0) != 0) continue;

        uint64_t orig = 0;
        uint64_t hits = 0;
        std::istringstream fields(line);
        std::string field;
        while (fields >> field) {
            if (field.rfind("orig=", 0) == 0) {
                char *end = nullptr;
                orig = std::strtoull(field.c_str() + 5, &end, 0);
                if (end == field.c_str() + 5 || *end != '\0') orig = 0;
            } else if (field.rfind("hits=", 0) == 0) {
                char *end = nullptr;
                hits = std::strtoull(field.c_str() + 5, &end, 10);
                if (end == field.c_str() + 5 || *end != '\0') hits = 0;
            }
        }
        if (orig == 0 || hits == 0) continue;

        uint64_t &total = heat[orig];
        if (hits > std::numeric_limits<uint64_t>::max() - total) {
            total = std::numeric_limits<uint64_t>::max();
        } else {
            total += hits;
        }
    }
    return heat;
}

inline void order_fast_map_entries_by_heat(
    std::vector<std::pair<uint64_t, uint64_t>> &entries,
    const IcallTargetHeat &heat) {
    if (heat.empty()) return;

    const auto target_heat = [&heat](uint64_t target) {
        const auto it = heat.find(target);
        return it == heat.end() ? uint64_t{0} : it->second;
    };
    std::sort(entries.begin(), entries.end(), [&](const auto &a, const auto &b) {
        const uint64_t a_heat = target_heat(a.first);
        const uint64_t b_heat = target_heat(b.first);
        if (a_heat != b_heat) return a_heat > b_heat;
        return a.first < b.first;
    });
}

}  // namespace xobo
