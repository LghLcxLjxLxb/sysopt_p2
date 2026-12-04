#pragma once

#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_set>

namespace xobo {

struct IcallTrampolineMapLoadResult {
    bool ok = false;
    std::unordered_set<uint64_t> site_addresses;
    std::string error;
};

inline IcallTrampolineMapLoadResult load_icall_sites_from_trampoline_map(
    const std::string &path,
    size_t max_records) {
    IcallTrampolineMapLoadResult result;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        result.error = "cannot open trampoline map: " + path;
        return result;
    }

    const std::streamoff file_size = input.tellg();
    if (file_size < static_cast<std::streamoff>(sizeof(uint64_t))) {
        result.error = "trampoline map is shorter than its header: " + path;
        return result;
    }
    input.seekg(0, std::ios::beg);

    uint64_t count = 0;
    input.read(reinterpret_cast<char *>(&count), sizeof(count));
    if (!input) {
        result.error = "failed to read trampoline map header: " + path;
        return result;
    }
    if (count > max_records) {
        result.error = "trampoline map contains more records than known indirect-call sites: " +
                       path;
        return result;
    }
    constexpr uint64_t record_size = sizeof(uint64_t) * 2;
    if (count > (std::numeric_limits<uint64_t>::max() - sizeof(uint64_t)) /
                    record_size) {
        result.error = "trampoline map count overflows its expected size: " + path;
        return result;
    }
    const uint64_t expected_size = sizeof(uint64_t) + count * record_size;
    if (static_cast<uint64_t>(file_size) != expected_size) {
        result.error = "trampoline map size does not match its record count: " + path;
        return result;
    }

    result.site_addresses.reserve(static_cast<size_t>(count));
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t site = 0;
        uint64_t trampoline = 0;
        input.read(reinterpret_cast<char *>(&site), sizeof(site));
        input.read(reinterpret_cast<char *>(&trampoline), sizeof(trampoline));
        if (!input) {
            result.site_addresses.clear();
            result.error = "failed to read trampoline map record: " + path;
            return result;
        }
        result.site_addresses.insert(site);
    }

    result.ok = true;
    return result;
}

}  // namespace xobo
