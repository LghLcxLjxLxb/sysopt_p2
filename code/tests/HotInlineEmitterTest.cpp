#include "xobo/Instrumentation/HotInlineEmitter.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <tuple>
#include <vector>

static int32_t read_i32(const std::vector<uint8_t> &code, size_t pos) {
    int32_t value = 0;
    std::memcpy(&value, code.data() + pos, sizeof(value));
    return value;
}

static int8_t read_i8(const std::vector<uint8_t> &code, size_t pos) {
    return static_cast<int8_t>(code[pos]);
}

int main() {
    const std::vector<xobo::HotInlineTarget> targets = {
        {0x11005a0, 0x4a00014, 100},
        {0x219f6a0, 0x4a019c0, 50},
    };
    std::vector<uint8_t> code;
    const xobo::HotInlineEmission result =
        xobo::emit_hot_inline_immediate_prefix(code, targets);

    if (result.emitted_targets != 2 || result.skipped_targets != 0) {
        std::cerr << "expected two emitted inline targets\n";
        return EXIT_FAILURE;
    }
    if (code.size() != 38) {
        std::cerr << "expected two 19-byte fast paths, got " << code.size() << " bytes\n";
        return EXIT_FAILURE;
    }

    // Before the trampoline address is known, each miss uses a compact rel8
    // branch over its adjacent mov+jmp compatibility block.
    for (size_t probe_start : {size_t{0}, size_t{19}}) {
        if (code[probe_start + 7] != 0x75) {
            std::cerr << "unpatched miss path must use jne rel8\n";
            return EXIT_FAILURE;
        }
        const size_t rel_pos = probe_start + 8;
        const size_t branch_end = rel_pos + 1;
        const size_t destination = static_cast<size_t>(
            static_cast<int64_t>(branch_end) + read_i8(code, rel_pos));
        const size_t expected = probe_start + 19;
        if (destination != expected) {
            std::cerr << "jne destination " << destination
                      << " does not match fallback position " << expected << '\n';
            return EXIT_FAILURE;
        }
        if (code[probe_start + 16] != 0x41 ||
            code[probe_start + 17] != 0xff ||
            code[probe_start + 18] != 0xe3) {
            std::cerr << "hot hit path must terminate with jmp r11\n";
            return EXIT_FAILURE;
        }
    }

    const uint64_t trampoline_address = 0x10000000;
    const xobo::HotInlineDirectPatchStats patch_stats =
        xobo::patch_hot_inline_direct_rel32(code, trampoline_address, result);
    if (patch_stats.patched_targets != 2 ||
        patch_stats.out_of_range_targets != 0) {
        std::cerr << "expected two reachable direct rel32 targets\n";
        return EXIT_FAILURE;
    }

    for (const auto &[branch_position, probe_end, expected_target] :
         std::vector<std::tuple<size_t, size_t, uint64_t>>{{7, 19, 0x4a00014},
                                                           {26, 38, 0x4a019c0}}) {
        if (code[branch_position] != 0x0f ||
            code[branch_position + 1] != 0x84) {
            std::cerr << "reachable hot target must use direct je rel32\n";
            return EXIT_FAILURE;
        }
        const uint64_t resolved_target = static_cast<uint64_t>(
            static_cast<int64_t>(trampoline_address + branch_position + 6) +
            read_i32(code, branch_position + 2));
        if (resolved_target != expected_target) {
            std::cerr << "direct conditional rel32 resolved to the wrong moved target\n";
            return EXIT_FAILURE;
        }
        for (size_t pos = branch_position + 6; pos < probe_end; ++pos) {
            if (code[pos] != 0x90) {
                std::cerr << "unused compatibility slot bytes must be NOP-filled\n";
                return EXIT_FAILURE;
            }
        }
    }

    std::vector<uint8_t> far_code;
    const xobo::HotInlineEmission far_emission =
        xobo::emit_hot_inline_immediate_prefix(
            far_code,
            std::vector<xobo::HotInlineTarget>{{0x11005a0,
                                                 0x900000000,
                                                 1}});
    const std::vector<uint8_t> original_far_code = far_code;
    const xobo::HotInlineDirectPatchStats far_stats =
        xobo::patch_hot_inline_direct_rel32(
            far_code,
            trampoline_address,
            far_emission);
    if (far_stats.patched_targets != 0 ||
        far_stats.out_of_range_targets != 1 ||
        far_code != original_far_code) {
        std::cerr << "out-of-range target must retain mov+jmp fallback\n";
        return EXIT_FAILURE;
    }

    // Both inclusive rel32 boundaries must patch, while one byte beyond each
    // boundary must leave the compatibility sequence untouched.
    const auto check_rel32_boundary = [](uint64_t code_address,
                                         uint64_t moved_target,
                                         bool should_patch) {
        std::vector<uint8_t> boundary_code;
        const xobo::HotInlineEmission boundary_emission =
            xobo::emit_hot_inline_immediate_prefix(
                boundary_code,
                std::vector<xobo::HotInlineTarget>{{0x11005a0,
                                                     moved_target,
                                                     1}});
        const std::vector<uint8_t> original_code = boundary_code;
        const xobo::HotInlineDirectPatchStats stats =
            xobo::patch_hot_inline_direct_rel32(boundary_code,
                                                code_address,
                                                boundary_emission);
        return should_patch
                   ? stats.patched_targets == 1 &&
                         stats.out_of_range_targets == 0 &&
                         boundary_code[7] == 0x0f && boundary_code[8] == 0x84
                   : stats.patched_targets == 0 &&
                         stats.out_of_range_targets == 1 &&
                         boundary_code == original_code;
    };
    constexpr uint64_t positive_code_address = 0x100000000ULL;
    constexpr uint64_t positive_next_ip = positive_code_address + 7 + 6;
    if (!check_rel32_boundary(
            positive_code_address,
            positive_next_ip +
                static_cast<uint64_t>(std::numeric_limits<int32_t>::max()),
            true) ||
        !check_rel32_boundary(
            positive_code_address,
            positive_next_ip +
                static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) + 1,
            false)) {
        std::cerr << "positive rel32 boundary handling is incorrect\n";
        return EXIT_FAILURE;
    }

    constexpr uint64_t negative_code_address = 0x200000000ULL;
    constexpr uint64_t negative_next_ip = negative_code_address + 7 + 6;
    constexpr uint64_t max_negative_distance =
        static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) + 1;
    if (!check_rel32_boundary(negative_code_address,
                              negative_next_ip - max_negative_distance,
                              true) ||
        !check_rel32_boundary(negative_code_address,
                              negative_next_ip - max_negative_distance - 1,
                              false)) {
        std::cerr << "negative rel32 boundary handling is incorrect\n";
        return EXIT_FAILURE;
    }

    // A profiled-only trampoline deliberately handles at most two targets.
    // A third target must fall through with r11 unchanged so the common
    // `jmp r11` tail invokes the original target rather than another lookup.
    std::vector<uint8_t> capped_code;
    const xobo::HotInlineEmission capped_emission =
        xobo::emit_hot_inline_immediate_prefix(
            capped_code,
            std::vector<xobo::HotInlineTarget>{{0x11005a0, 0x4a00014, 100},
                                                {0x219f6a0, 0x4a019c0, 50},
                                                {0x31aa100, 0x4a02000, 25}});
    if (capped_emission.emitted_targets != 2 ||
        capped_emission.skipped_targets != 1 ||
        capped_code.size() != 38) {
        std::cerr << "inline emitter must cap comparisons at two targets\n";
        return EXIT_FAILURE;
    }
    if (xobo::hot_inline_uses_global_hash_fallback(true,
                                                   capped_emission.emitted_targets) ||
        !xobo::hot_inline_uses_global_hash_fallback(false,
                                                    capped_emission.emitted_targets)) {
        std::cerr << "profiled-only inline hits must suppress global hash fallback\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
