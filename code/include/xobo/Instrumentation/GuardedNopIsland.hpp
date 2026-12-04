#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace xobo {

struct DecodedNopInstruction {
    uint64_t begin = 0;
    size_t size = 0;
};

struct GuardedNopIsland {
    uint64_t begin = 0;
    uint64_t entry = 0;
    uint64_t end = 0;
    bool found = false;
};

inline size_t decode_supported_nop(const uint8_t *bytes, size_t remain) {
    if (remain >= 1 && bytes[0] == 0x90) return 1;
    if (remain >= 2 && bytes[0] == 0x66 && bytes[1] == 0x90) return 2;
    if (remain >= 3 && bytes[0] == 0x0F && bytes[1] == 0x1F &&
        bytes[2] == 0x00) return 3;
    if (remain >= 4 && bytes[0] == 0x0F && bytes[1] == 0x1F &&
        bytes[2] == 0x40 && bytes[3] == 0x00) return 4;
    if (remain >= 5 && bytes[0] == 0x0F && bytes[1] == 0x1F &&
        bytes[2] == 0x44 && bytes[3] == 0x00 && bytes[4] == 0x00) return 5;
    if (remain >= 6 && bytes[0] == 0x66 && bytes[1] == 0x0F &&
        bytes[2] == 0x1F && bytes[3] == 0x44 && bytes[4] == 0x00 &&
        bytes[5] == 0x00) return 6;
    if (remain >= 7 && bytes[0] == 0x0F && bytes[1] == 0x1F &&
        bytes[2] == 0x80 && bytes[3] == 0x00 && bytes[4] == 0x00 &&
        bytes[5] == 0x00 && bytes[6] == 0x00) return 7;
    if (remain >= 8 && bytes[0] == 0x0F && bytes[1] == 0x1F &&
        bytes[2] == 0x84 && bytes[3] == 0x00 && bytes[4] == 0x00 &&
        bytes[5] == 0x00 && bytes[6] == 0x00 && bytes[7] == 0x00) return 8;
    if (remain >= 9 && bytes[0] == 0x66 && bytes[1] == 0x0F &&
        bytes[2] == 0x1F && bytes[3] == 0x84 && bytes[4] == 0x00 &&
        bytes[5] == 0x00 && bytes[6] == 0x00 && bytes[7] == 0x00 &&
        bytes[8] == 0x00) return 9;
    return 0;
}

inline std::vector<DecodedNopInstruction> scan_complete_nop_instructions(
    const uint8_t *mapped_bytes,
    uint64_t mapped_begin,
    size_t mapped_size,
    uint64_t search_begin,
    uint64_t search_end) {
    std::vector<DecodedNopInstruction> result;
    if (mapped_bytes == nullptr || mapped_size == 0 ||
        mapped_begin > std::numeric_limits<uint64_t>::max() - mapped_size) {
        return result;
    }

    const uint64_t mapped_end = mapped_begin + mapped_size;
    if (search_begin < mapped_begin) search_begin = mapped_begin;
    if (search_end > mapped_end) search_end = mapped_end;
    if (search_begin >= search_end) return result;

    for (uint64_t cur = search_begin; cur < search_end;) {
        bool inside_larger_nop = false;
        for (size_t back = 1; back <= 8 && cur >= mapped_begin + back;
             ++back) {
            const uint64_t prior = cur - back;
            const size_t prior_offset = static_cast<size_t>(prior - mapped_begin);
            const size_t prior_size =
                decode_supported_nop(mapped_bytes + prior_offset,
                                     static_cast<size_t>(mapped_end - prior));
            if (prior_size > back) {
                inside_larger_nop = true;
                break;
            }
        }
        if (inside_larger_nop) {
            ++cur;
            continue;
        }

        const size_t offset = static_cast<size_t>(cur - mapped_begin);
        const size_t nop_size =
            decode_supported_nop(mapped_bytes + offset,
                                 static_cast<size_t>(mapped_end - cur));
        if (nop_size == 0 || nop_size > search_end - cur) {
            ++cur;
            continue;
        }
        result.push_back({cur, nop_size});
        cur += nop_size;
    }
    return result;
}

inline GuardedNopIsland select_guarded_nop_island(
    const std::vector<DecodedNopInstruction> &candidates,
    uint64_t short_jump_next) {
    GuardedNopIsland best;
    uint64_t best_distance = 0;

    for (const DecodedNopInstruction &nop : candidates) {
        constexpr uint64_t kGuardedRelaySize = 7;
        constexpr uint64_t kRelayEntryOffset = 2;
        if (nop.size < kGuardedRelaySize ||
            nop.begin > std::numeric_limits<uint64_t>::max() - kGuardedRelaySize) {
            continue;
        }

        const uint64_t entry = nop.begin + kRelayEntryOffset;
        const int64_t rel8 = static_cast<int64_t>(entry) -
                             static_cast<int64_t>(short_jump_next);
        if (rel8 < std::numeric_limits<int8_t>::min() ||
            rel8 > std::numeric_limits<int8_t>::max()) {
            continue;
        }

        const uint64_t distance = entry >= short_jump_next
                                      ? entry - short_jump_next
                                      : short_jump_next - entry;
        if (!best.found || distance < best_distance ||
            (distance == best_distance && nop.begin < best.begin)) {
            best.begin = nop.begin;
            best.entry = entry;
            best.end = nop.begin + nop.size;
            best.found = true;
            best_distance = distance;
        }
    }
    return best;
}

inline bool emit_guarded_nop_relay(std::vector<uint8_t> &code,
                                   const GuardedNopIsland &island,
                                   uint64_t trampoline) {
    constexpr uint64_t kGuardedRelaySize = 7;
    if (!island.found || island.entry != island.begin + 2 ||
        island.end < island.begin + kGuardedRelaySize) {
        return false;
    }
    const uint64_t normal_skip = island.end - island.entry;
    if (normal_skip > static_cast<uint64_t>(std::numeric_limits<int8_t>::max())) {
        return false;
    }
    const int64_t rel32 = static_cast<int64_t>(trampoline) -
                          static_cast<int64_t>(island.begin +
                                               kGuardedRelaySize);
    if (rel32 < std::numeric_limits<int32_t>::min() ||
        rel32 > std::numeric_limits<int32_t>::max()) {
        return false;
    }

    code.push_back(0xEB);
    code.push_back(static_cast<uint8_t>(normal_skip));
    code.push_back(0xE9);
    const uint32_t encoded = static_cast<uint32_t>(static_cast<int32_t>(rel32));
    for (int byte = 0; byte < 4; ++byte) {
        code.push_back(static_cast<uint8_t>((encoded >> (8 * byte)) & 0xFF));
    }
    return true;
}

}  // namespace xobo
