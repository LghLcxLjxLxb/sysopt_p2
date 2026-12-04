#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace xobo {

inline std::vector<uint64_t> select_profiled_icall_sites(
    const std::vector<uint64_t> &heat_ranked_sites,
    const std::unordered_set<uint64_t> &sites_with_targets,
    size_t topk_limit) {
    std::vector<uint64_t> selected;
    if (topk_limit == 0) return selected;
    selected.reserve(std::min(topk_limit, heat_ranked_sites.size()));
    for (uint64_t site : heat_ranked_sites) {
        if (sites_with_targets.find(site) == sites_with_targets.end()) continue;
        selected.push_back(site);
        if (selected.size() == topk_limit) break;
    }
    return selected;
}

inline std::vector<uint64_t> select_profiled_short_icall_sites(
    const std::vector<uint64_t> &heat_ranked_sites,
    const std::unordered_set<uint64_t> &profiled_short_sites,
    size_t topk_limit) {
    return select_profiled_icall_sites(heat_ranked_sites,
                                       profiled_short_sites,
                                       topk_limit);
}

inline std::vector<uint64_t> select_profiled_short_icall_sites_excluding(
    const std::vector<uint64_t> &heat_ranked_sites,
    const std::unordered_set<uint64_t> &profiled_short_sites,
    const std::unordered_set<uint64_t> &excluded_sites,
    size_t topk_limit) {
    std::vector<uint64_t> selected;
    if (topk_limit == 0) return selected;
    selected.reserve(std::min(topk_limit, heat_ranked_sites.size()));
    for (uint64_t site : heat_ranked_sites) {
        if (profiled_short_sites.find(site) == profiled_short_sites.end()) continue;
        if (excluded_sites.find(site) != excluded_sites.end()) continue;
        selected.push_back(site);
        if (selected.size() == topk_limit) break;
    }
    return selected;
}

}  // namespace xobo
