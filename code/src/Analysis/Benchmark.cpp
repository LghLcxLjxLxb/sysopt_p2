#include "xobo/Analysis/Benchmark.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <unordered_map>
#include <vector>

#include "boost/boost_serialization.hpp"
#include "xobo/Analysis/LbrProfile.hpp"
#include "xobo/Core/IndirectCallSite.hpp"
#include "xobo/Core/WorkloadPaths.hpp"
#include "xobo/Utils/Utils.hpp"

void Optimizer::execute_command(const xobo::Command &cmd) const {
    if (int status = cmd.execute(); status != 0) {
        throw std::runtime_error("Command failed!");
    }
}

void Optimizer::wait_for_process(pid_t pid) const {
    int status;
    do {
        if (waitpid(pid, &status, 0) == -1) {
            throw std::runtime_error("waitpid failed");
        }
    } while (!WIFEXITED(status) && !WIFSIGNALED(status));
}

Optimizer::Optimizer(const xobo::RuntimeEnvironment &env) : env_(env) {
    std::string tmp_dir_path = env_.getValue<std::string>("directories.tmp_data_dir", "");
    if (!std::filesystem::exists(tmp_dir_path)) {
        std::filesystem::create_directories(tmp_dir_path);
    }
    const std::string results_dir =
        env_.getValue<std::string>("directories.results_dir", "");
    if (!results_dir.empty()) {
        std::filesystem::create_directories(results_dir);
    }
}

void Optimizer::initialize_benchmark() {
    sleep(10);
    const std::string init_cmd = env_.getValue<std::string>("commands.init_benchmark_cmd", "");

    std::string cleanup_cmd = init_cmd;
    const std::string suffix = " prepare";
    size_t pos = cleanup_cmd.rfind(suffix);
    if (pos != std::string::npos) {
        cleanup_cmd.replace(pos, suffix.size(), " cleanup");
    } else {
        cleanup_cmd += " cleanup";
    }

    int cleanup_status = xobo::Command::create_system_command(cleanup_cmd)->execute();
    if (cleanup_status != 0) {
        XOBO_WARNING("benchmark cleanup returned non-zero status=" + std::to_string(cleanup_status) +
                     ", continue with prepare");
    }

    execute_command(*xobo::Command::create_system_command(init_cmd));
}

// 异步覆盖全流程 
void Optimizer::run_benchmark(bool wait_for_completion) {
    sleep(20);
    pid_t pid = fork();
    if (pid == 0) {
        const auto output_path = xobo::benchmark_output_path(
            env_.getValue<std::string>("directories.results_dir", ""));
        int fd = open(output_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd == -1) {
            XOBO_ERROR("Failed to open benchmark output file: " + output_path.string());
            std::exit(EXIT_FAILURE);
        }
        dup2(fd, STDOUT_FILENO);
        close(fd);
        auto args = xobo::utils::split_string(env_.getValue<std::string>("commands.run_benchmark_cmd", ""));
        execute_command(*xobo::Command::create_execvp_command(args));
        std::exit(EXIT_SUCCESS);
    }

    if (pid < 0) {
        throw std::runtime_error("fork failed in run_benchmark");
    }

    if (wait_for_completion) {
        wait_for_process(pid);
    }
}

// Profile every process/thread running on the target CPU set. This covers
// both threaded servers and forked workers without sampling unrelated CPUs.
void Optimizer::run_perf_record(int target_pid) {
    sleep(10);

    std::string bolt_cmd =
        env_.getValue<std::string>("binaries.perf", "/usr/bin/perf") +
        " record -e cycles:u -j any,u -a";
        // " record -e cycles:u -j any,u -p " +
        // std::to_string(target_pid);

    const std::string profile_cores =
        env_.getValue<std::string>("generals.bind_core", "");
    if (!profile_cores.empty()) {
        bolt_cmd += " -C " + profile_cores;
    }

    bolt_cmd +=
        " -o " +
        env_.getValue<std::string>("directories.tmp_file.perf_data", "") +
        " -- sleep " +
        env_.getValue<std::string>("generals.perf_profile_time", "10");
#ifdef DEBUG_INFO
    XOBO_DEBUG("Running perf record command: " + bolt_cmd);
#endif
    execute_command(*xobo::Command::create_system_command(bolt_cmd));

    const std::string data_dir =
        env_.getValue<std::string>("directories.tmp_data_dir", "");
    const std::string lbr_data = data_dir + "lbr_icall_perf.data";
    uint64_t sample_period = 1024;
    if (const char *period = std::getenv("XOBO_LBR_ICALL_PERIOD")) {
        char *end = nullptr;
        const unsigned long long parsed = std::strtoull(period, &end, 10);
        if (end != period && *end == '\0' && parsed > 0) {
            sample_period = static_cast<uint64_t>(parsed);
        } else {
            XOBO_WARNING("invalid XOBO_LBR_ICALL_PERIOD; using 1024");
        }
    }
    const std::string lbr_cmd = xobo::build_lbr_perf_record_command(
        env_.getValue<std::string>("binaries.perf", "/usr/bin/perf"),
        target_pid,
        lbr_data,
        env_.getValue<std::string>("generals.perf_profile_time", "10"),
        sample_period,
        profile_cores);
    XOBO_INFO("collecting dedicated indirect-call LBR profile: scope=" +
              (profile_cores.empty() ? "all-cpus" : "cpu:" + profile_cores) +
              " target_pid=" + std::to_string(target_pid) + " period=" +
              std::to_string(sample_period) + " output=" + lbr_data);
    execute_command(*xobo::Command::create_system_command(lbr_cmd));
}

// Stream the LBR data and aggregate branch-from samples that exactly match a
// known original indirect-call site.  Avoid materializing perf.script: it is
// commonly much larger than perf.data.
void Optimizer::run_perf_script() {
    const std::string perf_bin =
        env_.getValue<std::string>("binaries.perf", "/usr/bin/perf");
    const std::string data_dir =
        env_.getValue<std::string>("directories.tmp_data_dir", "");
    const std::string perf_data = data_dir + "lbr_icall_perf.data";
    const std::string weights_out =
        env_.getValue<std::string>("directories.tmp_file.perf_script_sites",
                                   data_dir + "perf_script_sites.txt");
    const std::string targets_out = data_dir + "lbr_indirect_call_site_targets.txt";

    if (perf_data.empty() || weights_out.empty()) {
        XOBO_WARNING("skip indirect-site weight extraction because perf_data or output path is empty");
        return;
    }

    std::unordered_map<long, indirect_call_site_info> known_sites;
    const std::string sites_path = data_dir + "indirect_call_sites_all.bin";
    try {
        std::ifstream ifs(sites_path, std::ios::binary);
        if (!ifs) {
            XOBO_WARNING("skip indirect-site weight extraction; site table not found: " + sites_path);
            return;
        }
        boost::archive::binary_iarchive ia(ifs);
        ia >> known_sites;
    } catch (const std::exception &e) {
        XOBO_WARNING(std::string("failed to load indirect-call site table for perf script: ") + e.what());
        return;
    }

    const std::string cmd =
        perf_bin +
        " script -i " + perf_data +
        " -F comm,pid,tid,time,event,ip,sym,dso,brstack";

#ifdef DEBUG_INFO
    XOBO_DEBUG("Running perf script command: " + cmd);
#endif

    FILE *pipe = popen(cmd.c_str(), "r");
    if (pipe == nullptr) {
        throw std::runtime_error("failed to start perf script");
    }

    std::unordered_map<uint64_t, uint64_t> weights;
    xobo::LbrSiteTargetCounts long_site_targets;
    uint64_t samples_with_brstack = 0;
    uint64_t matched_lbr_entries = 0;
    uint64_t matched_long_lbr_entries = 0;
    char *line = nullptr;
    size_t line_capacity = 0;

    while (getline(&line, &line_capacity, pipe) != -1) {
        const std::vector<xobo::LbrBranch> branches =
            xobo::parse_lbr_branches(line);
        for (const xobo::LbrBranch &branch : branches) {
            // uint64_t normalized_site = branch.from - 0x5cf758b66000; // mongodb基址偏移需要修改
            // auto site_it = known_sites.find(static_cast<long>(normalized_site));
            auto site_it = known_sites.find(static_cast<long>(branch.from));
            if (site_it == known_sites.end()) continue;
            ++weights[branch.from];
            ++matched_lbr_entries;
            if (site_it->second.insn_len >= 2 && branch.to != 0) {
                ++long_site_targets[branch.from][branch.to];
                ++matched_long_lbr_entries;
            }
        }
        if (!branches.empty()) ++samples_with_brstack;
    }
    std::free(line);

    const int status = pclose(pipe);
    if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw std::runtime_error("perf script failed while extracting indirect-site weights");
    }

    std::vector<std::pair<uint64_t, uint64_t>> ranked(weights.begin(), weights.end());
    std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });

    std::ofstream ofs(weights_out, std::ios::out | std::ios::trunc);
    if (!ofs) {
        throw std::runtime_error("failed to open indirect-site weight output: " + weights_out);
    }
    for (const auto &entry : ranked) {
        ofs << "0x" << std::hex << entry.first << std::dec << ' ' << entry.second << '\n';
    }

    const std::vector<xobo::LbrSiteTargetRecord> target_records =
        xobo::rank_lbr_site_targets(long_site_targets);
    std::ofstream target_stream(targets_out, std::ios::out | std::ios::trunc);
    if (!target_stream) {
        throw std::runtime_error("failed to open LBR site-target output: " + targets_out);
    }
    for (const auto &record : target_records) {
        target_stream << "site=0x" << std::hex << record.site
                      << " orig=0x" << record.target << std::dec
                      << " hits=" << record.hits
                      << " rank=" << record.rank << '\n';
    }
    target_stream << "summary pairs=" << target_records.size()
                  << " sites=" << long_site_targets.size()
                  << " samples=" << matched_long_lbr_entries << '\n';

    XOBO_INFO("perf indirect-site weights: known_sites=" + std::to_string(known_sites.size()) +
              " samples_with_brstack=" + std::to_string(samples_with_brstack) +
              " weighted_sites=" + std::to_string(ranked.size()) +
              " matched_lbr_entries=" + std::to_string(matched_lbr_entries) +
              " output=" + weights_out);
    XOBO_INFO("perf long-site target profile: sites=" +
              std::to_string(long_site_targets.size()) +
              " pairs=" + std::to_string(target_records.size()) +
              " matched_lbr_entries=" +
              std::to_string(matched_long_lbr_entries) +
              " output=" + targets_out);
}

void Optimizer::run_perf2bolt() {
    std::string cmd = env_.getValue<std::string>("binaries.perf2bolt", "") + " -p " +
                      env_.getValue<std::string>("directories.tmp_file.perf_data", "") + " -o " +
                      env_.getValue<std::string>("directories.tmp_file.perf_fdata", "") + " " +
                      env_.getValue<std::string>("binaries.server", "") +
                      (env_.getValue<bool>("generals.LBR", false) ? " " : " -nl");
#ifdef DEBUG_INFO
    XOBO_DEBUG("Running perf2bolt command: " + cmd);
#endif
    xobo::Command::create_system_command(cmd)->execute();
}

std::unordered_map<long, xobo::func_info> Optimizer::run_llvmbolt() {
    std::string cmd =
        env_.getValue<std::string>("binaries.llvm-bolt", "") + " " + env_.getValue<std::string>("binaries.server", "") +
        " -b " + env_.getValue<std::string>("directories.tmp_file.perf_fdata", "") + " -o " +
        env_.getValue<std::string>("directories.tmp_file.bolted_binary", "") + " --enable-bat --enable-ocolos" +
        " " + env_.getValue<std::string>("generals.BOLT_Param", "");
#ifdef DEBUG_INFO
    XOBO_DEBUG("Running llvm-bolt command: " + cmd);
#endif
    auto pipe = xobo::Command::open_command_pipe(cmd);
    std::unordered_map<long, xobo::func_info> functions;
    char buffer[4096];

    while (fgets(buffer, sizeof(buffer), pipe.get())) {
        std::string line(buffer);
        std::vector<std::string> tokens = xobo::utils::split_line(line);
        if (tokens.size() > 1 && tokens[0] == "@@@@") {
            xobo::func_info info{.original_addr = xobo::utils::convert_str_2_long(tokens[2]),
                                 .moved_addr = xobo::utils::convert_str_2_long(tokens[3]),
                                 .original_size = xobo::utils::convert_str_2_long(tokens[4]),
                                 .moved_size = xobo::utils::convert_str_2_long(tokens[5]),
                                 .func_name = tokens[1],
                                 .orig_addr_str = tokens[2],
                                 .moved_addr_str = tokens[3]};
            functions.emplace(info.original_addr, info);
        }
    }
    XOBO_INFO("Optimized " + std::to_string(functions.size()) + " functions");
    return functions;
}

std::unordered_map<long, xobo::func_info> Optimizer::run(int target_pid) {
    // initialize_benchmark();
    run_benchmark();
    run_perf_record(target_pid);

    // Generate original indirect-site weights before the replacement library
    // ranks and installs trampolines.
    run_perf_script();

    run_perf2bolt();
    return run_llvmbolt();
}
