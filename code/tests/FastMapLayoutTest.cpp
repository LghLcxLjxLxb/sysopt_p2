#include "xobo/Instrumentation/FastMapLayout.hpp"

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <utility>
#include <vector>

int main() {
    std::istringstream profile(
        "site=0x10 orig=0x200 hits=5 rank=1\n"
        "site=0x20 orig=0x300 hits=6 rank=1\n"
        "site=0x30 orig=0x200 hits=7 rank=1\n"
        "summary pairs=3 sites=3 calls=18\n");

    const auto heat = xobo::load_icall_target_heat(profile);
    std::vector<std::pair<uint64_t, uint64_t>> entries = {
        {0x100, 0x1100},
        {0x200, 0x1200},
        {0x300, 0x1300},
    };
    xobo::order_fast_map_entries_by_heat(entries, heat);

    const std::vector<uint64_t> expected_keys = {0x200, 0x300, 0x100};
    for (size_t i = 0; i < expected_keys.size(); ++i) {
        if (entries[i].first != expected_keys[i]) {
            std::cerr << "unexpected key at index " << i << ": got 0x"
                      << std::hex << entries[i].first << ", expected 0x"
                      << expected_keys[i] << '\n';
            return EXIT_FAILURE;
        }
    }
    if (heat.at(0x200) != 12) {
        std::cerr << "expected duplicate target heat to aggregate to 12, got "
                  << std::dec << heat.at(0x200) << '\n';
        return EXIT_FAILURE;
    }

    std::vector<std::pair<uint64_t, uint64_t>> unchanged = {
        {0x300, 0x1300},
        {0x100, 0x1100},
    };
    xobo::order_fast_map_entries_by_heat(unchanged, {});
    if (unchanged[0].first != 0x300 || unchanged[1].first != 0x100) {
        std::cerr << "empty heat profile must preserve the existing entry order\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
