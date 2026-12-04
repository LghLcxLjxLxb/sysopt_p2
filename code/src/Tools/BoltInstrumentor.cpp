// src/tools/BoltInstrumentor.cpp
#include <iostream>
#include <fstream>
#include <filesystem>
#include <unordered_map>
#include <vector>
#include <regex>
#include <chrono>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <algorithm>
#include <cstring>

#include "boost/boost_serialization.hpp"
#include "xobo/Core/IndirectCallSite.hpp"


class BoltInstrumentor {
private:
    std::string mysqld_path_;
    std::string bolt_bin_path_;
    std::string work_dir_;
    std::string input_sites_path_;
    std::string output_sites_path_;
    std::string server_cmd_;
    std::string benchmark_cmd_;
    std::string bolt_profile_file_;
    std::string instrumented_datadir_;  // 独立数据目录
    
    pid_t mysqld_pid_ = -1;
    
public:
    BoltInstrumentor() {
        setup_paths();
    }
    
    void run() {
        std::cout << "\n=== BOLT Instrumentation Tool ===" << std::endl;
        
        // 1. 读取原有的 call_sites
        std::unordered_map<long, indirect_call_site_info> call_sites;
        if (!load_call_sites(call_sites)) {
            std::cerr << "Failed to load call sites from: " << input_sites_path_ << std::endl;
            return;
        }
        
        std::cout << "Loaded " << call_sites.size() << " indirect call sites" << std::endl;
        
        // 3. 生成插桩版 mysqld
        if (!generate_instrumented_mysqld()) {
            std::cerr << "Failed to generate instrumented mysqld" << std::endl;
            return;
        }
        
        // 4. 运行插桩版 mysqld 和 benchmark
        if (!run_instrumented_mysqld_and_benchmark()) {
            std::cerr << "Failed to run instrumented mysqld" << std::endl;
            return;
        }
        
        // 5. 收集并解析 BOLT profile
        auto profile_hits = collect_bolt_profile(call_sites);
        
        // 6. 保存结果
        save_profile_hits(profile_hits);
        
        std::cout << "\n=== Done ===" << std::endl;
        print_statistics(profile_hits);
    }
    
private:
    void setup_paths() {
        const char* home = getenv("HOME");
        if (!home) home = "/home/jxli";
        
        const char* xobo_home = getenv("XOBO_HOME");
        std::string base_dir = xobo_home ? xobo_home : std::string(home) + "/xobo-master";
        
        mysqld_path_ = std::string(home) + "/mysql-server/build/bin/mysqld";
        bolt_bin_path_ = std::string(home) + "/llvm/build/bin/llvm-bolt";
        work_dir_ = base_dir + "/xobo_data/";
        input_sites_path_ = work_dir_ + "indirect_call_sites_all.bin";
        output_sites_path_ = work_dir_ + "indirect_call_site_weights.txt";
        bolt_profile_file_ = work_dir_ + "bolt_profile.fdata";
        
        // 直接使用原始数据目录
        std::string original_datadir = std::string(home) + "/mysql-local/data";
        
        // 检查原始数据是否存在
        if (!std::filesystem::exists(original_datadir + "/ibdata1")) {
            std::cerr << "Original MySQL data not found at: " << original_datadir << std::endl;
            std::cerr << "Please run sysbench prepare first!" << std::endl;
            exit(1);
        }
        
        std::cout << "Using original MySQL data directory: " << original_datadir << std::endl;
        
        // 使用端口 3308 避免与现有进程冲突
        server_cmd_ = mysqld_path_ + std::string(
            " --defaults-file=/home/jxli/mysql-server/my.cnf"
            " --user=root --port=3308"
            " --datadir=") + original_datadir +
            " --socket=" + work_dir_ + "mysql_bolt.sock";
        
        // benchmark 使用相同的端口
            benchmark_cmd_ = std::string(
        "numactl -C 16-31 --membind=1 /usr/bin/sysbench"
        " /usr/share/sysbench/oltp_read_only.lua"
        " --threads=16 --time=60"
        " --mysql-socket=" + work_dir_ + "mysql_bolt.sock"  // 改用 socket
        " --mysql-user=root --mysql-db=xobo_db"
        " --tables=50 --table-size=10000 --range_selects=off"
        " --db-ps-mode=disable --report-interval=1 run");

        // 创建工作目录
        std::filesystem::create_directories(work_dir_);
        
        std::cout << "Work directory: " << work_dir_ << std::endl;
        std::cout << "Input file: " << input_sites_path_ << std::endl;
        std::cout << "Output file: " << output_sites_path_ << std::endl;
        std::cout << "Profile file: " << bolt_profile_file_ << std::endl;
    }
    
    
    bool load_call_sites(std::unordered_map<long, indirect_call_site_info>& call_sites) {
        if (!std::filesystem::exists(input_sites_path_)) {
            std::cerr << "File does not exist: " << input_sites_path_ << std::endl;
            std::cerr << "Please run ./bin/ExtractIndirectCallSites first." << std::endl;
            return false;
        }
        
        std::ifstream ifs(input_sites_path_, std::ios::binary);
        if (!ifs) return false;
        
        try {
            boost::archive::binary_iarchive ia(ifs);
            ia >> call_sites;
            std::cout << "Successfully loaded " << call_sites.size() << " sites" << std::endl;
            return true;
        } catch (const std::exception& e) {
            std::cerr << "Deserialize error: " << e.what() << std::endl;
            return false;
        }
    }
    
    void save_profile_hits(const std::unordered_map<long, uint64_t>& profile_hits) {
        // 文本格式
        std::ofstream ofs_txt(output_sites_path_);
        if (ofs_txt) {
            std::vector<std::pair<long, uint64_t>> sorted;
            for (const auto& kv : profile_hits) {
                if (kv.second > 0) sorted.emplace_back(kv.first, kv.second);
            }
            std::sort(sorted.begin(), sorted.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
            
            for (const auto& kv : sorted) {
                ofs_txt << std::hex << "0x" << kv.first << std::dec << " " << kv.second << "\n";
            }
            std::cout << "Saved text format: " << output_sites_path_ << std::endl;
        }
        
        // 二进制格式
        std::ofstream ofs_bin(work_dir_ + "site_weights.bin", std::ios::binary);
        if (ofs_bin) {
            boost::archive::binary_oarchive oa(ofs_bin);
            oa << profile_hits;
            std::cout << "Saved binary format: " << work_dir_ << "site_weights.bin" << std::endl;
        }
    }
    
    bool generate_instrumented_mysqld() {
        std::string instrumented_binary = work_dir_ + "mysqld.instrumented";
        std::string abs_profile_path = std::filesystem::absolute(bolt_profile_file_).string();
        std::string abs_mysqld_path = std::filesystem::absolute(mysqld_path_).string();

        // 清理旧文件
        std::filesystem::remove(instrumented_binary);
        std::filesystem::remove(bolt_profile_file_);
        
        if (!std::filesystem::exists(abs_mysqld_path)) {
            std::cerr << "mysqld not found: " << abs_mysqld_path << std::endl;
            return false;
        }
        
        if (!std::filesystem::exists(bolt_bin_path_)) {
            std::cerr << "llvm-bolt not found: " << bolt_bin_path_ << std::endl;
            return false;
        }
        
        // 生成插桩版命令
        std::string cmd = bolt_bin_path_ + " " + abs_mysqld_path +
                         " -o " + instrumented_binary +
                         " --instrument" +
                         " --instrumentation-file=" + abs_profile_path +
                         " --instrumentation-sleep-time=10";
        
        std::cout << "\nGenerating instrumented mysqld..." << std::endl;
        std::cout << "Command: " << cmd << std::endl;
        
        int ret = system(cmd.c_str());
        if (ret != 0) {
            std::cerr << "Failed to generate instrumented binary, return code: " << ret << std::endl;
            return false;
        }
        
        if (!std::filesystem::exists(instrumented_binary)) {
            std::cerr << "Instrumented binary not created!" << std::endl;
            return false;
        }
        
        // ========== 关键修复：设置正确的文件权限 ==========
        // 添加读权限，让 BOLT 运行时可以读取生成的插桩后的文件
        try {
            std::filesystem::permissions(instrumented_binary,
                std::filesystem::perms::owner_read |
                std::filesystem::perms::owner_write |
                std::filesystem::perms::owner_exec |
                std::filesystem::perms::group_read |
                std::filesystem::perms::group_exec |
                std::filesystem::perms::others_read |
                std::filesystem::perms::others_exec);
            
            std::cout << "Fixed permissions on: " << instrumented_binary << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "Warning: Failed to set permissions: " << e.what() << std::endl;
        }
        
        // 验证文件
        std::cout << "File size: " << std::filesystem::file_size(instrumented_binary) << " bytes" << std::endl;
        std::cout << "Instrumented binary created: " << instrumented_binary << std::endl;
        
        return true;
    }
    

    bool run_instrumented_mysqld_and_benchmark() {
        std::string instrumented_binary = work_dir_ + "mysqld.instrumented";
        std::string mysql_socket = work_dir_ + "mysql_bolt.sock";
        std::string original_datadir = std::string(getenv("HOME")) + "/mysql-local/data";
        
        if (!std::filesystem::exists(instrumented_binary)) {
            std::cerr << "Instrumented binary not found: " << instrumented_binary << std::endl;
            return false;
        }
        
        // 关闭已有的 mysqld
        std::cout << "\nShutting down existing mysqld if any..." << std::endl;
        system(("mysqladmin -u root --socket=" + mysql_socket + " shutdown 2>/dev/null").c_str());
        std::this_thread::sleep_for(std::chrono::seconds(3));
        
        // 强制杀死可能残留的进程
        system("pkill -9 mysqld.instrumented 2>/dev/null");
        std::this_thread::sleep_for(std::chrono::seconds(2));
        
        // 清理 socket
        std::filesystem::remove(mysql_socket);
        
        // Fork 并启动 mysqld
        mysqld_pid_ = fork();
        if (mysqld_pid_ == 0) {
            setenv("BOLT_PROFILE_FILE", bolt_profile_file_.c_str(), 1);
            setenv("BOLT_INSTRUMENTATION_DEBUG", "0", 1);
            
            std::string log_file = work_dir_ + "mysqld_bolt.log";
            freopen(log_file.c_str(), "w", stdout);
            freopen(log_file.c_str(), "w", stderr);
            
            std::vector<std::string> args = {
                instrumented_binary,
                "--defaults-file=/home/jxli/mysql-server/my.cnf",
                "--user=root",
                "--port=3308",
                "--datadir=" + original_datadir,
                "--socket=" + mysql_socket,
                "--skip-grant-tables",
                "--innodb-buffer-pool-size=512M"
            };
            
            std::vector<char*> argv;
            for (auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
            argv.push_back(nullptr);
            
            execv(instrumented_binary.c_str(), argv.data());
            exit(1);
        } else if (mysqld_pid_ < 0) {
            return false;
        }
        
        std::cout << "\nStarting instrumented mysqld (PID: " << mysqld_pid_ << ")..." << std::endl;
        std::cout << "Waiting 60 seconds for mysqld to initialize..." << std::endl;
        
        // 等待60秒让 mysqld 初始化
        for (int attempt = 0; attempt < 60; attempt++) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (kill(mysqld_pid_, 0) != 0) {
                std::cerr << "mysqld died during startup!" << std::endl;
                return false;
            }
            if ((attempt + 1) % 10 == 0) {
                std::cout << "Waiting... (" << (attempt + 1) << " seconds)" << std::endl;
            }
        }
        
        std::cout << "mysqld is running, proceeding with benchmark..." << std::endl;
        
        // 运行 benchmark（使用 setup_paths 中配置的 benchmark_cmd_）
        std::cout << "\nRunning benchmark (60 seconds)..." << std::endl;
        std::cout << "Command: " << benchmark_cmd_ << std::endl;
        
        int bench_ret = system(benchmark_cmd_.c_str());
        if (bench_ret != 0) {
            std::cerr << "Benchmark failed with return code: " << bench_ret << std::endl;
        }
        
        // 等待 BOLT 写入 profile
        std::cout << "\nBenchmark completed, waiting for BOLT to flush profile data..." << std::endl;
        std::this_thread::sleep_for(std::chrono::seconds(15));
        
        // 检查 profile 文件
        if (std::filesystem::exists(bolt_profile_file_)) {
            size_t size = std::filesystem::file_size(bolt_profile_file_);
            std::cout << "Profile file size: " << size << " bytes" << std::endl;
        } else {
            std::cerr << "Profile file not found: " << bolt_profile_file_ << std::endl;
        }
        
        // 关闭 mysqld
        std::cout << "\nShutting down mysqld..." << std::endl;
        system(("mysqladmin -u root --socket=" + mysql_socket + " shutdown 2>/dev/null").c_str());
        
        // 等待退出
        for (int i = 0; i < 10; i++) {
            if (kill(mysqld_pid_, 0) != 0) break;
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        
        // 强制杀死（如果需要）
        if (kill(mysqld_pid_, 0) == 0) {
            std::cout << "Force killing mysqld..." << std::endl;
            kill(mysqld_pid_, SIGKILL);
        }
        
        waitpid(mysqld_pid_, nullptr, 0);
        
        return true;
    }
        
    std::unordered_map<long, uint64_t> collect_bolt_profile(
        const std::unordered_map<long, indirect_call_site_info>& call_sites) {
        
        std::unordered_map<long, uint64_t> hits;
        for (const auto& kv : call_sites) {
            hits[kv.first] = 0;
        }
        
        std::cout << "\nCollecting BOLT profile..." << std::endl;
        
        if (!std::filesystem::exists(bolt_profile_file_)) {
            std::cerr << "Profile file not found: " << bolt_profile_file_ << std::endl;
            return hits;
        }
        
        size_t file_size = std::filesystem::file_size(bolt_profile_file_);
        if (file_size == 0) {
            std::cerr << "Profile file is empty: " << bolt_profile_file_ << std::endl;
            return hits;
        }
        
        std::cout << "Profile file size: " << file_size << " bytes" << std::endl;
        
        // 使用 llvm-bolt -print-profile 解析二进制 profile
        std::string cmd = bolt_bin_path_ + " " + mysqld_path_ +
                        " -p " + bolt_profile_file_ +
                        " -print-profile -o /dev/null 2>&1";
        
        std::cout << "Running: " << cmd << std::endl;
        
        FILE* pipe = popen(cmd.c_str(), "r");
        if (!pipe) {
            std::cerr << "Failed to run llvm-bolt -print-profile" << std::endl;
            return hits;
        }
        
        // 解析输出，提取函数地址和执行次数
        std::regex addr_regex(R"(Address\s+:\s+(0x[0-9a-fA-F]+))");
        std::regex count_regex(R"(Exec Count\s+:\s+(\d+))");
        
        std::string line;
        long current_addr = 0;
        uint64_t matched = 0;
        char buffer[4096];
        
        // 构建 next_addr 映射
        std::unordered_map<long, long> next_addr_to_site;
        for (const auto& kv : call_sites) {
            next_addr_to_site[kv.second.next_addr] = kv.first;
        }
        
        while (fgets(buffer, sizeof(buffer), pipe)) {
            line = buffer;
            
            std::smatch m;
            if (std::regex_search(line, m, addr_regex)) {
                current_addr = std::stol(m[1].str(), nullptr, 16);
            } else if (std::regex_search(line, m, count_regex) && current_addr != 0) {
                uint64_t count = std::stoull(m[1].str());
                
                // 直接匹配站点地址
                auto it = hits.find(current_addr);
                if (it != hits.end()) {
                    it->second += count;
                    matched++;
                }
                // 匹配 next_addr
                auto it2 = next_addr_to_site.find(current_addr);
                if (it2 != next_addr_to_site.end()) {
                    hits[it2->second] += count;
                    matched++;
                }
                current_addr = 0;
            }
        }
        
        pclose(pipe);
        
        std::cout << "Matched " << matched << " entries from profile" << std::endl;
        
        return hits;
    }
        
    void print_statistics(const std::unordered_map<long, uint64_t>& profile_hits) {
        uint64_t total_weight = 0;
        uint64_t nonzero_sites = 0;
        
        std::vector<std::pair<long, uint64_t>> weights;
        for (const auto& kv : profile_hits) {
            total_weight += kv.second;
            if (kv.second > 0) {
                nonzero_sites++;
                weights.emplace_back(kv.first, kv.second);
            }
        }
        
        std::sort(weights.begin(), weights.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        
        std::cout << "\n=== Statistics ===" << std::endl;
        std::cout << "Total call sites: " << profile_hits.size() << std::endl;
        std::cout << "Sites with calls: " << nonzero_sites << std::endl;
        std::cout << "Total indirect calls: " << total_weight << std::endl;
        
        if (!weights.empty()) {
            std::cout << "\nTop 10 hottest sites:" << std::endl;
            for (size_t i = 0; i < std::min(10ul, weights.size()); ++i) {
                std::cout << "  " << std::hex << "0x" << weights[i].first 
                          << std::dec << " : " << weights[i].second << " calls" << std::endl;
            }
        }
    }
};

int main(int argc, char* argv[]) {
    try {
        BoltInstrumentor instrumentor;
        instrumentor.run();
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    }
    return 0;
}