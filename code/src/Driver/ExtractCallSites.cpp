#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <regex>

#include "boost/boost_serialization.hpp"
#include "xobo/Core/Runtime.hpp"
#include "xobo/Utils/CommandPattern.hpp"
#include "xobo/Utils/Utils.hpp"

constexpr int N = 48;

namespace {

struct FunctionAsmBlock {
    long start_addr;
    long length;
    std::vector<std::string> lines;
};

std::vector<FunctionAsmBlock> split_functions(const std::vector<std::string>& asm_lines) {
    std::vector<FunctionAsmBlock> blocks;
    std::regex func_header(R"(^([0-9a-fA-F]+) <.*>:$)");//用正则表达式分割函数块
    FunctionAsmBlock current;
    bool in_func = false;
    for (const auto& line : asm_lines) {
        std::smatch m;
        if (std::regex_match(line, m, func_header)) {
            if (in_func && !current.lines.empty()) {
                blocks.push_back(current);
            }
            current = FunctionAsmBlock{};
            current.start_addr = std::stol(m[1], nullptr, 16);
            current.lines.clear();
            in_func = true;
        } else if (in_func) {
            if (!line.empty())
                current.lines.push_back(line);
        }
    }
    if (in_func && !current.lines.empty()) {
        blocks.push_back(current);
    }
    return blocks;
}

// 遍历函数的汇编行，查找call/callq指令，解析出调用点地址、目标函数地址、机器码等信息
void process_function_block(const FunctionAsmBlock& block,
                           std::unordered_map<long, call_site_info>& call_sites) {
    long start_addr = block.start_addr;
    const auto& assembly_lines = block.lines;
    for (size_t k = 0; k < assembly_lines.size(); ++k) {
        auto words = xobo::utils::split_line(assembly_lines[k]);
        if (words.size() <= 8 || (words[6] != "call" && words[6] != "callq")) continue;
        if (words[8].size() >= 5 && words[8].compare(words[8].size() - 5, 5, "@plt>") == 0) continue;

        // Original-text direct calls are encoded as E8 rel32.  Reject other
        // call encodings instead of manufacturing five bytes from tokens.
        if (words[1] != "e8") continue;

        call_site_info info{};
        info.addr = xobo::utils::convert_str_2_long(words[0].substr(0, words[0].size() - 1));
        info.belonged_func = start_addr;
        info.next_addr = info.addr + 5;

        size_t idx = 0;
        for (size_t i = 1; i < words.size() && idx < 5; ++i) {
            if (words[i].size() != 2 || !xobo::utils::is_hex(words[i])) break;
            info.machine_code[idx++] = xobo::utils::convert_str_2_uint8(words[i]);
        }
        if (idx != 5) continue;

        try {
            info.target_func_addr = static_cast<long>(std::stoull(words[7], nullptr, 16));
        } catch (const std::exception&) {
            continue;
        }
        call_sites.emplace(info.addr, info);
    }
}

}  // namespace

int main() {
    auto &env = xobo::RuntimeEnvironment::instance();

    try {
        // Ensure the tmp_data_dir exists
        std::string tmp_data_dir = env.getValue<std::string>("directories.tmp_data_dir", "");
        if (!std::filesystem::exists(tmp_data_dir)) {
            std::filesystem::create_directories(tmp_data_dir);
        }

        const auto tmp_binary = std::filesystem::path(tmp_data_dir) /
                                std::filesystem::path(env.getValue<std::string>("binaries.server", "")).filename();

        auto copy_cmd = xobo::Command::create_system_command("cp " + env.getValue<std::string>("binaries.server", "") +
                                                             " " + tmp_binary.string());
        if (copy_cmd->execute() != 0) {
            throw std::runtime_error("Failed to copy target binary");
        }

        std::vector<std::string> asm_lines;
        {
            auto cmd = xobo::Command::create_system_command(env.getValue<std::string>("binaries.objdump", "") + " -d " + tmp_binary.string());
            auto pipe = xobo::Command::open_command_pipe(cmd->description().substr(8));
            char buffer[1024];
            while (fgets(buffer, sizeof(buffer), pipe.get())) {
                asm_lines.emplace_back(buffer);
            }
        }

        auto function_blocks = split_functions(asm_lines);

        std::vector<std::unordered_map<long, call_site_info>> call_sites(N);
        std::vector<std::thread> workers;
        size_t chunk_size = (function_blocks.size() + N - 1) / N;
        for (int i = 0; i < N; ++i) {
            size_t begin = i * chunk_size;
            size_t end = std::min(function_blocks.size(), (i + 1) * chunk_size);
            workers.emplace_back([begin, end, &function_blocks, &call_sites, i]() {
                for (size_t j = begin; j < end; ++j) {
                    process_function_block(function_blocks[j], call_sites[i]);
                }
            });
        }
        for (auto &t : workers) {
            if (t.joinable()) t.join();
        }

        std::unordered_map<long, call_site_info> final_call_sites;
        std::unordered_map<long, std::vector<long>> call_sites_list;

        for (const auto &cs : call_sites) {
            final_call_sites.insert(cs.begin(), cs.end());
        }

        for (const auto &[addr, info] : final_call_sites) {
            call_sites_list[info.target_func_addr].push_back(addr);
        }

        {
            std::ofstream ofs(tmp_data_dir + "call_sites_all.bin",
                              std::ios::binary);
            boost::archive::binary_oarchive oa(ofs);
            oa << final_call_sites;
        }

        {
            std::ofstream ofs(tmp_data_dir + "call_sites_list.bin",
                              std::ios::binary);
            boost::archive::binary_oarchive oa(ofs);
            oa << call_sites_list;
        }

        std::filesystem::remove(tmp_binary);

    } catch (const std::exception &e) {
        XOBO_ERROR("Fatal error: " + std::string(e.what()));
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}