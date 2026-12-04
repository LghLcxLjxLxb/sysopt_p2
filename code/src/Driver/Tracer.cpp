#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <fstream>
#include <chrono>

#include "xobo/Analysis/Benchmark.hpp"
#include "xobo/Core/Communication.hpp"
#include "xobo/Core/Infrastructure.hpp"
#include "xobo/Core/Runtime.hpp"
#include "xobo/Core/WorkloadPaths.hpp"
#include "xobo/Instrumentation/PtracePause.hpp"
#include "boost/boost_serialization.hpp"

class TracerProcess {
   public:
    explicit TracerProcess(xobo::RuntimeEnvironment &env) : env_(env), dp(env) { init_tcp_connection(); }

    void run() {
        spawn_target_process();
#ifdef DEBUG_INFO
        XOBO_INFO("running server at " + std::to_string(target_pid_));
#endif
        lib_addr_ = communication::get_library_address(server.descriptor());
        std::thread t = std::thread(communication::send_data_path,
                                    env_.getValue<std::string>("directories.tmp_data_dir", ""),
                                    18000);
        const bool reuse_bolt = (std::getenv("XOBO_REUSE_BOLT") != nullptr);
        std::unordered_map<long, xobo::func_info> bolted_func;
        if (!reuse_bolt) {
            bolted_func = create_BOLT();
        } else {
            XOBO_INFO("XOBO_REUSE_BOLT=1: skip perf/BOLT regeneration and reuse xobo_data artifacts");
        }
        pause_and_inject(bolted_func, reuse_bolt);
        t.join();

        if (reuse_bolt) {
            XOBO_INFO("BOLT artifact injection completed; starting benchmark");
            Optimizer opt(env_);
            opt.run_benchmark(true);
        }

        // archive_runtime_logs();
        // write_experiment_metadata(reuse_bolt);

    }

   private:
    xobo::RuntimeEnvironment &env_;
    pid_t target_pid_;
    TCPSocket server;
    void *lib_addr_;
    xobo::DataProcess dp;
    std::vector<pid_t> tids_;

    void archive_runtime_logs() const {
        const std::filesystem::path results_dir =
            env_.getValue<std::string>("directories.results_dir", "");
        if (results_dir.empty()) return;

        std::filesystem::create_directories(results_dir);
        const std::filesystem::path source =
            std::filesystem::path(
                env_.getValue<std::string>("directories.tmp_data_dir", "")) /
            "debug.log";
        if (!std::filesystem::is_regular_file(source)) return;

        std::error_code error;
        std::filesystem::copy_file(source,
                                   xobo::debug_log_path(results_dir),
                                   std::filesystem::copy_options::overwrite_existing,
                                   error);
        if (error) {
            XOBO_WARNING("failed to archive debug.log: " + error.message());
        }
    }

    void write_experiment_metadata(bool reuse_bolt) const {
        const std::filesystem::path results_dir =
            env_.getValue<std::string>("directories.results_dir", "");
        if (results_dir.empty()) return;

        nlohmann::json metadata;
        metadata["workload_name"] =
            env_.getValue<std::string>("workload_name", "unspecified");
        metadata["config_path"] = env_.config_path().string();
        metadata["tmp_data_dir"] =
            env_.getValue<std::string>("directories.tmp_data_dir", "");
        metadata["results_dir"] = results_dir.string();
        metadata["reuse_bolt"] = reuse_bolt;
        metadata["icall_topk"] =
            std::getenv("XOBO_ICALL_TOPK") ? std::getenv("XOBO_ICALL_TOPK") : "";
        metadata["completed_unix"] =
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();

        std::ofstream output(results_dir / "experiment_metadata.json");
        if (!output) {
            XOBO_WARNING("failed to open experiment_metadata.json");
            return;
        }
        output << metadata.dump(2) << '\n';
    }

    void init_tcp_connection() {
        server = TCPSocket();
        server.create_sockaddr(8100);
        server.bind();
        server.listen(10);
    }

    void spawn_target_process() {
        target_pid_ = fork();
        if (target_pid_ == 0) {
            env_.create_target_server_process();
            XOBO_ERROR("target server process creation fails");
        }
    }

    std::unordered_map<long, xobo::func_info> create_BOLT() {
        Optimizer opt(env_);
        return opt.run(target_pid_);
    }

    void pause_and_inject(std::unordered_map<long, xobo::func_info> bolted_func, bool reuse_bolt) {
        if (reuse_bolt) {
            if (!dp.reuse_bolt_artifacts()) {
                throw std::runtime_error("failed to reuse BOLT artifacts");
            }
        } else {
            dp.pre_process(target_pid_, bolted_func);
        }
        // preload
        std::unordered_map<long, call_site_info> call_sites;
        std::ifstream filestream1(env_.getValue<std::string>("directories.tmp_data_dir", "") + "call_sites_all.bin", std::ios::binary);
        boost::archive::binary_iarchive archive1(filestream1);
        archive1 >> call_sites;
        std::unordered_map<long, std::vector<long>> call_sites_list;
        std::ifstream filestream2(env_.getValue<std::string>("directories.tmp_data_dir", "") + "call_sites_list.bin", std::ios::binary);
        boost::archive::binary_iarchive archive2(filestream2);
        archive2 >> call_sites_list;
// #ifdef DEBUG_INFO
//         auto begin = std::chrono::high_resolution_clock::now();
// #endif
//         tids_ = xobo::PtraceController::pause_and_get_tids(target_pid_);
//         XOBO_INFO("the target process is paused, and the number of threads is: " + std::to_string(tids_.size()));
        // std::vector<unw_word_t> call_stack_ips = xobo::PtraceController::unwind_call_stack(tids_);
        std::vector<unw_word_t> call_stack_ips = {};
        dp.post_process(call_stack_ips, call_sites, call_sites_list);
#ifdef DEBUG_INFO
        auto begin = std::chrono::high_resolution_clock::now();
#endif
        tids_ = xobo::PtraceController::pause_and_get_tids(target_pid_);
        XOBO_INFO("the target process is paused, and the number of threads is: " + std::to_string(tids_.size()));
        xobo::PtraceController::instrument_process(tids_, lib_addr_);
#ifdef DEBUG_INFO
        auto end = std::chrono::high_resolution_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin);
        XOBO_INFO("Code replacement time: " + std::to_string(elapsed.count() * 1e-9));
#endif
    }
};

int main() {
    try {
        auto &env = xobo::RuntimeEnvironment::instance();
        TracerProcess tracer(env);
        tracer.run();
        XOBO_INFO("Code replacement completed successfully");
    } catch (const std::exception &e) {
        XOBO_ERROR("Error: " + std::string(e.what()));
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
