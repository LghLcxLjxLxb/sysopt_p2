#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace xobo {

struct HotInlineTarget {
    uint64_t orig_target = 0;
    uint64_t moved_target = 0;
    uint64_t hits = 0;
};

struct HotInlineDirectPatch {
    size_t branch_position = 0;
    size_t patch_span_size = 0;
    uint64_t moved_target = 0;
};

struct HotInlineEmission {
    size_t emitted_targets = 0;
    size_t skipped_targets = 0;
    std::vector<HotInlineDirectPatch> direct_patches;
};

struct HotInlineDirectPatchStats {
    size_t patched_targets = 0;
    size_t out_of_range_targets = 0;
};

inline bool hot_inline_fits_signed_imm32(uint64_t value) {
    const int64_t sign_extended = static_cast<int64_t>(static_cast<int32_t>(value));
    return static_cast<uint64_t>(sign_extended) == value;
}

inline bool hot_inline_uses_global_hash_fallback(bool profiled_only,
                                                 size_t emitted_targets) {
    return !profiled_only || emitted_targets == 0;
}

inline void hot_inline_emit_u32(std::vector<uint8_t> &code, uint32_t value) {
    for (int byte = 0; byte < 4; ++byte) {
        code.push_back(static_cast<uint8_t>((value >> (byte * 8)) & 0xff));
    }
}

inline void hot_inline_emit_u64(std::vector<uint8_t> &code, uint64_t value) {
    for (int byte = 0; byte < 8; ++byte) {
        code.push_back(static_cast<uint8_t>((value >> (byte * 8)) & 0xff));
    }
}

inline void hot_inline_patch_i32(std::vector<uint8_t> &code,
                                 size_t position,
                                 int32_t value) {
    const uint32_t bits = static_cast<uint32_t>(value);
    for (int byte = 0; byte < 4; ++byte) {
        code[position + byte] = static_cast<uint8_t>((bits >> (byte * 8)) & 0xff);
    }
}

inline HotInlineEmission emit_hot_inline_immediate_prefix(
    std::vector<uint8_t> &code,
    const std::vector<HotInlineTarget> &targets) {
    constexpr size_t max_inline_targets = 2;
    HotInlineEmission result;
    for (const HotInlineTarget &target : targets) {
        if (result.emitted_targets >= max_inline_targets) {
            ++result.skipped_targets;
            continue;
        }
        if (target.orig_target == 0 || target.moved_target == 0 ||
            !hot_inline_fits_signed_imm32(target.orig_target)) {
            ++result.skipped_targets;
            continue;
        }

        // cmp r11, sign-extended imm32
        code.push_back(0x49);
        code.push_back(0x81);
        code.push_back(0xfb);
        hot_inline_emit_u32(code, static_cast<uint32_t>(target.orig_target));

        // Start with a self-contained compatibility path. The miss only skips
        // the adjacent mov+jmp block, so rel8 is sufficient. Once the final
        // trampoline address is known, a reachable target turns this whole
        // span into `je rel32 moved_target` plus NOP padding.
        const size_t branch_position = code.size();
        code.push_back(0x75);  // jne rel8
        const size_t miss_rel8_position = code.size();
        code.push_back(0);

        if (hot_inline_fits_signed_imm32(target.moved_target)) {
            // mov r11, sign-extended imm32
            code.push_back(0x49);
            code.push_back(0xc7);
            code.push_back(0xc3);
            hot_inline_emit_u32(code, static_cast<uint32_t>(target.moved_target));
        } else {
            // movabs r11, imm64
            code.push_back(0x49);
            code.push_back(0xbb);
            hot_inline_emit_u64(code, target.moved_target);
        }

        // Hit paths terminate immediately; misses fall through to the next
        // inline target or to the caller-selected miss path.
        code.push_back(0x41);
        code.push_back(0xff);
        code.push_back(0xe3);  // jmp r11
        result.direct_patches.push_back(HotInlineDirectPatch{
            branch_position,
            code.size() - branch_position,
            target.moved_target,
        });

        // The displacement spans only mov r11,imm + jmp r11: 10 or 13 bytes.
        code[miss_rel8_position] = static_cast<uint8_t>(static_cast<int8_t>(
            code.size() - (miss_rel8_position + 1)));
        ++result.emitted_targets;
    }
    return result;
}

inline HotInlineDirectPatchStats patch_hot_inline_direct_rel32(
    std::vector<uint8_t> &code,
    uint64_t code_address,
    const HotInlineEmission &emission) {
    HotInlineDirectPatchStats stats;
    for (const HotInlineDirectPatch &patch : emission.direct_patches) {
        if (patch.patch_span_size < 6 || patch.branch_position > code.size() ||
            patch.patch_span_size > code.size() - patch.branch_position ||
            code_address > std::numeric_limits<uint64_t>::max() -
                               patch.branch_position - 6) {
            ++stats.out_of_range_targets;
            continue;
        }

        const uint64_t next_instruction =
            code_address + patch.branch_position + 6;
        int32_t displacement = 0;
        if (patch.moved_target >= next_instruction) {
            const uint64_t distance = patch.moved_target - next_instruction;
            if (distance > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
                ++stats.out_of_range_targets;
                continue;
            }
            displacement = static_cast<int32_t>(distance);
        } else {
            const uint64_t distance = next_instruction - patch.moved_target;
            constexpr uint64_t max_negative_distance =
                static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) + 1;
            if (distance > max_negative_distance) {
                ++stats.out_of_range_targets;
                continue;
            }
            displacement = static_cast<int32_t>(-static_cast<int64_t>(distance));
        }

        code[patch.branch_position] = 0x0f;
        code[patch.branch_position + 1] = 0x84;  // je rel32
        hot_inline_patch_i32(code, patch.branch_position + 2, displacement);
        for (size_t position = patch.branch_position + 6;
             position < patch.branch_position + patch.patch_span_size;
             ++position) {
            code[position] = 0x90;
        }
        ++stats.patched_targets;
    }
    return stats;
}

}  // namespace xobo
