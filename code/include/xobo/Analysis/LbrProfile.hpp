#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xobo {

struct LbrBranch {
    uint64_t from = 0;
    uint64_t to = 0;
};

using LbrSiteTargetCounts =
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, uint64_t>>;

struct LbrSiteTargetRecord {
    uint64_t site = 0;
    uint64_t target = 0;
    uint64_t hits = 0;
    size_t rank = 0;
};

inline std::string build_lbr_perf_record_command(const std::string &perf_bin,
                                                 int target_pid,
                                                 const std::string &output,
                                                 const std::string &duration,
                                                 uint64_t sample_period,
                                                 const std::string &profile_cores = {}) {
    if (target_pid <= 0) {
        throw std::invalid_argument("LBR profiling requires a positive target PID");
    }
    if (sample_period == 0) {
        throw std::invalid_argument("LBR sample period must be positive");
    }

    std::string command = perf_bin +
                          " record -e br_inst_retired.indirect:u -c " +
                          std::to_string(sample_period) +
                          " -j ind_call,u -a";
                        //   " -j ind_call,u -p " + std::to_string(target_pid);
    if (!profile_cores.empty()) command += " -C " + profile_cores;
    command += " -o " + output + " -- sleep " + duration;
    return command;
}

inline bool parse_lbr_hex(std::string_view text,
                          size_t position,
                          uint64_t &value,
                          size_t &end_position) {
    if (position + 2 > text.size() || text[position] != '0' ||
        (text[position + 1] != 'x' && text[position + 1] != 'X')) {
        return false;
    }

    size_t cursor = position + 2;
    if (cursor == text.size() || !std::isxdigit(static_cast<unsigned char>(text[cursor]))) {
        return false;
    }

    uint64_t parsed = 0;
    while (cursor < text.size() &&
           std::isxdigit(static_cast<unsigned char>(text[cursor]))) {
        const char ch = text[cursor];
        const uint64_t digit = ch >= '0' && ch <= '9'
                                   ? static_cast<uint64_t>(ch - '0')
                                   : ch >= 'a' && ch <= 'f'
                                         ? static_cast<uint64_t>(ch - 'a' + 10)
                                         : static_cast<uint64_t>(ch - 'A' + 10);
        if (parsed > (UINT64_MAX - digit) / 16) return false;
        parsed = parsed * 16 + digit;
        ++cursor;
    }
    value = parsed;
    end_position = cursor;
    return true;
}

inline std::vector<LbrBranch> parse_lbr_branches(std::string_view line) {
    std::vector<LbrBranch> branches;
    size_t search_position = 0;
    while ((search_position = line.find("0x", search_position)) != std::string_view::npos) {
        uint64_t from = 0;
        size_t from_end = 0;
        if (!parse_lbr_hex(line, search_position, from, from_end)) {
            search_position += 2;
            continue;
        }

        size_t from_dso_begin = from_end;
        while (from_dso_begin < line.size() &&
               (line[from_dso_begin] == ' ' || line[from_dso_begin] == '\t')) {
            ++from_dso_begin;
        }
        if (from_dso_begin >= line.size() || line[from_dso_begin] != '(') {
            search_position = from_end;
            continue;
        }
        const size_t from_dso_end = line.find(')', from_dso_begin + 1);
        if (from_dso_end == std::string_view::npos ||
            from_dso_end + 3 >= line.size() || line[from_dso_end + 1] != '/' ||
            line[from_dso_end + 2] != '0' ||
            (line[from_dso_end + 3] != 'x' && line[from_dso_end + 3] != 'X')) {
            search_position = from_end;
            continue;
        }

        uint64_t to = 0;
        size_t to_end = 0;
        if (!parse_lbr_hex(line, from_dso_end + 2, to, to_end)) {
            search_position = from_dso_end + 2;
            continue;
        }
        branches.push_back(LbrBranch{from, to});
        search_position = to_end;
    }
    return branches;
}

inline std::vector<LbrSiteTargetRecord> rank_lbr_site_targets(
    const LbrSiteTargetCounts &counts) {
    std::vector<LbrSiteTargetRecord> records;
    for (const auto &[site, targets] : counts) {
        for (const auto &[target, hits] : targets) {
            records.push_back(LbrSiteTargetRecord{site, target, hits, 0});
        }
    }
    std::sort(records.begin(), records.end(), [](const auto &left, const auto &right) {
        if (left.site != right.site) return left.site < right.site;
        if (left.hits != right.hits) return left.hits > right.hits;
        return left.target < right.target;
    });

    uint64_t previous_site = 0;
    size_t rank = 0;
    bool have_site = false;
    for (auto &record : records) {
        if (!have_site || record.site != previous_site) {
            previous_site = record.site;
            rank = 1;
            have_site = true;
        } else {
            ++rank;
        }
        record.rank = rank;
    }
    return records;
}

}  // namespace xobo
