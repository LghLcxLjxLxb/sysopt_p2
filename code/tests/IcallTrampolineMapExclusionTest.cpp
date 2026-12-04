#include "xobo/Instrumentation/IcallProfiledSiteSelection.hpp"
#include "xobo/Instrumentation/IcallTrampolineMapExclusion.hpp"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_set>
#include <unistd.h>
#include <vector>

namespace {

std::string make_temp_path() {
    char path[] = "/tmp/xobo-icall-exclusion-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) return {};
    close(fd);
    return path;
}

void write_u64(std::ofstream &out, uint64_t value) {
    out.write(reinterpret_cast<const char *>(&value), sizeof(value));
}

}  // namespace

int main() {
    // Regression guarded: a valid round-1 trampoline map must return the
    // original site addresses, not the trampoline addresses.
    const std::string valid_path = make_temp_path();
    if (valid_path.empty()) return EXIT_FAILURE;
    {
        std::ofstream out(valid_path, std::ios::binary | std::ios::trunc);
        write_u64(out, 2);
        write_u64(out, 0x1000);
        write_u64(out, 0x9000);
        write_u64(out, 0x2000);
        write_u64(out, 0xa000);
    }

    const xobo::IcallTrampolineMapLoadResult loaded =
        xobo::load_icall_sites_from_trampoline_map(valid_path, 2);
    if (!loaded.ok ||
        loaded.site_addresses != std::unordered_set<uint64_t>{0x1000, 0x2000}) {
        std::cerr << "valid trampoline map must load both original sites\n";
        unlink(valid_path.c_str());
        return EXIT_FAILURE;
    }
    const xobo::IcallTrampolineMapLoadResult oversized =
        xobo::load_icall_sites_from_trampoline_map(valid_path, 1);
    unlink(valid_path.c_str());
    if (oversized.ok) {
        std::cerr << "map count larger than the known site table must be rejected\n";
        return EXIT_FAILURE;
    }

    // Regression guarded: exclusion must happen before TOPK. Excluding the
    // first two hot sites must allow the next two sites to consume TOPK=2.
    const std::vector<uint64_t> heat_ranked_sites = {
        0x1000, 0x2000, 0x3000, 0x4000,
    };
    const std::unordered_set<uint64_t> profiled_short_sites = {
        0x1000, 0x2000, 0x3000, 0x4000,
    };
    const std::vector<uint64_t> selected =
        xobo::select_profiled_short_icall_sites_excluding(
            heat_ranked_sites,
            profiled_short_sites,
            loaded.site_addresses,
            2);
    if (selected != std::vector<uint64_t>{0x3000, 0x4000}) {
        std::cerr << "round-1 exclusion must happen before TOPK truncation\n";
        return EXIT_FAILURE;
    }

    // Regression guarded: a truncated map must be rejected instead of
    // silently running a duplicate profiling round.
    const std::string truncated_path = make_temp_path();
    if (truncated_path.empty()) return EXIT_FAILURE;
    {
        std::ofstream out(truncated_path, std::ios::binary | std::ios::trunc);
        write_u64(out, 2);
        write_u64(out, 0x1000);
        write_u64(out, 0x9000);
    }
    const xobo::IcallTrampolineMapLoadResult truncated =
        xobo::load_icall_sites_from_trampoline_map(truncated_path, 2);
    unlink(truncated_path.c_str());
    if (truncated.ok) {
        std::cerr << "truncated trampoline map must be rejected\n";
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
