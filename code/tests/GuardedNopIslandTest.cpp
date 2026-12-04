#include "xobo/Instrumentation/GuardedNopIsland.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

static int32_t read_i32(const std::vector<uint8_t> &code, size_t pos) {
    int32_t value = 0;
    std::memcpy(&value, code.data() + pos, sizeof(value));
    return value;
}

int main() {
    const std::vector<uint8_t> nine_byte_nop = {
        0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    const std::vector<xobo::DecodedNopInstruction> full_scan =
        xobo::scan_complete_nop_instructions(nine_byte_nop.data(),
                                             0x1000,
                                             nine_byte_nop.size(),
                                             0x1000,
                                             0x1009);
    const std::vector<xobo::DecodedNopInstruction> suffix_scan =
        xobo::scan_complete_nop_instructions(nine_byte_nop.data(),
                                             0x1000,
                                             nine_byte_nop.size(),
                                             0x1001,
                                             0x1009);
    if (full_scan.size() != 1 || full_scan[0].begin != 0x1000 ||
        full_scan[0].size != 9 || !suffix_scan.empty()) {
        std::cerr << "scanner must accept a complete NOP but reject a suffix "
                     "when the search window begins inside it\n";
        return EXIT_FAILURE;
    }

    const uint64_t short_jump_next = 0x1080;
    const std::vector<xobo::DecodedNopInstruction> candidates = {
        {0x1070, 6},
        {0x1060, 7},
    };

    const xobo::GuardedNopIsland island =
        xobo::select_guarded_nop_island(candidates, short_jump_next);
    if (!island.found || island.begin != 0x1060 ||
        island.entry != 0x1062 || island.end != 0x1067) {
        std::cerr << "guarded islands must reject a six-byte NOP and use "
                     "the complete seven-byte NOP with a +2 relay entry\n";
        return EXIT_FAILURE;
    }

    const uint64_t trampoline = 0x2000;
    std::vector<uint8_t> relay;
    if (!xobo::emit_guarded_nop_relay(relay, island, trampoline)) {
        std::cerr << "expected reachable trampoline relay\n";
        return EXIT_FAILURE;
    }
    if (relay.size() != 7 || relay[0] != 0xEB || relay[1] != 0x05 ||
        relay[2] != 0xE9) {
        std::cerr << "guarded relay must be 'jmp +5; jmp rel32 trampoline'\n";
        return EXIT_FAILURE;
    }

    const uint64_t normal_destination = island.begin + 2 +
                                        static_cast<int8_t>(relay[1]);
    if (normal_destination != island.end) {
        std::cerr << "normal fall-through must bypass the complete relay\n";
        return EXIT_FAILURE;
    }
    const uint64_t relay_destination = static_cast<uint64_t>(
        static_cast<int64_t>(island.begin + relay.size()) +
        read_i32(relay, 3));
    if (relay_destination != trampoline) {
        std::cerr << "relay must resolve to the requested trampoline\n";
        return EXIT_FAILURE;
    }

    const xobo::GuardedNopIsland nine_byte_island =
        xobo::select_guarded_nop_island({{0x1100, 9}}, 0x1083);
    std::vector<uint8_t> nine_byte_relay;
    if (!nine_byte_island.found || nine_byte_island.end != 0x1109 ||
        !xobo::emit_guarded_nop_relay(nine_byte_relay,
                                      nine_byte_island,
                                      0x3000)) {
        std::cerr << "expected a complete nine-byte NOP allocation\n";
        return EXIT_FAILURE;
    }
    const uint64_t nine_byte_normal_destination =
        nine_byte_island.begin + 2 +
        static_cast<int8_t>(nine_byte_relay[1]);
    if (nine_byte_normal_destination != nine_byte_island.end) {
        std::cerr << "normal flow must skip the complete decoded NOP, not just seven bytes\n";
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
