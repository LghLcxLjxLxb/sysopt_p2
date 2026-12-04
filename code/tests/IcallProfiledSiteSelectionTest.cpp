#include "xobo/Instrumentation/IcallProfiledSiteSelection.hpp"

#include <cstdlib>
#include <iostream>
#include <unordered_set>
#include <vector>

int main() {
    // The hottest site has no usable target and must not consume TOPK=2.
    const std::vector<uint64_t> heat_ranked_sites = {0x1000, 0x2000, 0x3000, 0x4000};
    const std::unordered_set<uint64_t> sites_with_targets = {0x2000, 0x3000};

    const std::vector<uint64_t> selected =
        xobo::select_profiled_icall_sites(heat_ranked_sites,
                                          sites_with_targets,
                                          2);
    const std::vector<uint64_t> expected = {0x2000, 0x3000};
    if (selected != expected) {
        std::cerr << "target filtering must happen before TOPK truncation\n";
        return EXIT_FAILURE;
    }

    const std::vector<uint64_t> top_one =
        xobo::select_profiled_icall_sites(heat_ranked_sites,
                                          sites_with_targets,
                                          1);
    if (top_one != std::vector<uint64_t>{0x2000}) {
        std::cerr << "selection must preserve heat order among eligible sites\n";
        return EXIT_FAILURE;
    }

    const std::vector<uint64_t> top_zero =
        xobo::select_profiled_icall_sites(heat_ranked_sites,
                                          sites_with_targets,
                                          0);
    if (!top_zero.empty()) {
        std::cerr << "TOPK=0 must select no profiled sites\n";
        return EXIT_FAILURE;
    }

    // Long sites and zero-weight short sites must not consume a short-only
    // TOPK budget. The input order already represents descending perf heat.
    const std::vector<uint64_t> mixed_ranked_sites = {
        0x5000,  // long, hotter
        0x6000,  // profiled short
        0x7000,  // zero-weight short
        0x8000,  // profiled short
    };
    const std::unordered_set<uint64_t> profiled_short_sites = {
        0x6000,
        0x8000,
    };
    const std::vector<uint64_t> selected_shorts =
        xobo::select_profiled_short_icall_sites(mixed_ranked_sites,
                                                 profiled_short_sites,
                                                 2);
    if (selected_shorts != std::vector<uint64_t>{0x6000, 0x8000}) {
        std::cerr << "short-site filtering must happen before TOPK truncation\n";
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
