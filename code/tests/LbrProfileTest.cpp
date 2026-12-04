#include "xobo/Analysis/LbrProfile.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

int main() {
    const std::string command = xobo::build_lbr_perf_record_command(
        "/usr/bin/perf", 4242, "/tmp/perf.data", "80", 1024);
    const std::string expected_command =
        "/usr/bin/perf record -e br_inst_retired.indirect:u -c 1024"
        // " -j ind_call,u -a -o /tmp/perf.data -- sleep 80";
        " -j ind_call,u -p 4242 -o /tmp/perf.data -- sleep 80";
    if (command != expected_command) {
        std::cerr << "indirect-call LBR command mismatch:\n" << command << '\n';
        return EXIT_FAILURE;
    }

    const std::string scoped_command = xobo::build_lbr_perf_record_command(
        "/usr/bin/perf", 4242, "/tmp/perf.data", "80", 64, "0-15");
    const std::string expected_scoped_command =
        "/usr/bin/perf record -e br_inst_retired.indirect:u -c 64"
        // " -j ind_call,u -a -C 0-15 -o /tmp/perf.data -- sleep 80";
        " -j ind_call,u -p 4242 -C 0-15 -o /tmp/perf.data -- sleep 80";
    if (scoped_command != expected_scoped_command) {
        std::cerr << "scoped indirect-call LBR command mismatch:\n"
                  << scoped_command << '\n';
        return EXIT_FAILURE;
    }

    const std::string line =
        "mysqld 4242/4243 1.000: cycles:u: 0x400100 foo (mysqld) "
        "0x401005 (/opt/mysql/bin/mysqld)/0x501000 (/opt/mysql/bin/mysqld)/P/-/-/0 "
        "0x40200a (/opt/mysql/bin/mysqld)/0x502000 (/opt/mysql/bin/mysqld)/M/-/-/0";
    const auto branches = xobo::parse_lbr_branches(line);
    if (branches.size() != 2 ||
        branches[0].from != 0x401005 || branches[0].to != 0x501000 ||
        branches[1].from != 0x40200a || branches[1].to != 0x502000) {
        std::cerr << "failed to parse FROM/TO pairs from perf brstack\n";
        return EXIT_FAILURE;
    }

    xobo::LbrSiteTargetCounts counts;
    counts[0x401005][0x501000] = 7;
    counts[0x401005][0x500000] = 11;
    counts[0x401005][0x503000] = 7;
    const auto ranked = xobo::rank_lbr_site_targets(counts);
    if (ranked.size() != 3 ||
        ranked[0].site != 0x401005 || ranked[0].target != 0x500000 ||
        ranked[0].hits != 11 || ranked[0].rank != 1 ||
        ranked[1].target != 0x501000 || ranked[1].rank != 2 ||
        ranked[2].target != 0x503000 || ranked[2].rank != 3) {
        std::cerr << "site targets were not ranked by hits then address\n";
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
