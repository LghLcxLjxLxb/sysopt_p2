#include "xobo/Core/Infrastructure.hpp"
#include "xobo/Utils/CommandPattern.hpp"
#include "xobo/Utils/Utils.hpp"
#include "xobo/Core/BoltedDirectCallSite.hpp"
#include "xobo/Core/WriteFiles.hpp"
#include "xobo/Analysis/ExtractMachineCode.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <map>
#include <regex>
#include <unordered_set>

#include "boost/boost_serialization.hpp"

namespace xobo {

namespace {

static bool fits_i32(int64_t value) {
    return value >= std::numeric_limits<int32_t>::min() &&
           value <= std::numeric_limits<int32_t>::max();
}

static bool decode_direct_call_from_objdump_line(const std::string &line,
                                                 uint64_t &site,
                                                 uint64_t &target,
                                                 uint8_t &insn_len) {
    auto words = xobo::utils::split_line(line);
    if (words.empty()) return false;

    bool has_call_token = false;
    bool is_plt = false;
    for (const auto &w : words) {
        if (w == "call" || w == "callq") {
            has_call_token = true;
        }
        if (w.size() >= 5 && w.substr(w.size() - 5) == "@plt>") {
            is_plt = true;
        }
    }
    if (!has_call_token || is_plt) return false;

    std::vector<uint8_t> bytes;
    for (const auto &word : words) {
        if (word.size() == 2 && xobo::utils::is_hex(word)) {
            bytes.push_back(xobo::utils::convert_str_2_uint8(word));
        }
    }
    if (bytes.size() != 5 || bytes[0] != 0xE8) return false;

    try {
        site = xobo::utils::convert_str_2_long(words[0].substr(0, words[0].size() - 1));
    } catch (...) {
        return false;
    }

    uint32_t rel_u32 = 0;
    for (int i = 0; i < 4; ++i) {
        rel_u32 |= static_cast<uint32_t>(bytes[i + 1]) << (8 * i);
    }
    int32_t rel = static_cast<int32_t>(rel_u32);
    insn_len = 5;
    target = static_cast<uint64_t>(static_cast<int64_t>(site) + insn_len + rel);
    return true;
}

static void write_bolted_direct_call_sites(const RuntimeEnvironment &env,
                                           const std::unordered_map<long, func_info> &bolted_func) {
    const std::string bolted_binary = env.getValue<std::string>("directories.tmp_file.bolted_binary", "");
    const std::string out_path =
        env.getValue<std::string>("directories.tmp_data_dir", "") + "direct_call_sites_bolted.bin";
    if (bolted_binary.empty() || bolted_func.empty()) {
        XOBO_INFO("skip bolted direct-call extraction: empty input");
        return;
    }

    std::map<uint64_t, const func_info *> moved_ranges;
    std::unordered_map<uint64_t, uint64_t> orig_to_moved;
    std::unordered_set<uint64_t> moved_entries;
    for (const auto &kv : bolted_func) {
        const func_info &fn = kv.second;
        if (fn.moved_addr != 0 && fn.moved_size > 0) {
            moved_ranges.emplace(static_cast<uint64_t>(fn.moved_addr), &fn);
        }
        if (fn.original_addr != 0 && fn.moved_addr != 0) {
            orig_to_moved[static_cast<uint64_t>(fn.original_addr)] = static_cast<uint64_t>(fn.moved_addr);
            moved_entries.insert(static_cast<uint64_t>(fn.moved_addr));
        }
    }

    std::unordered_map<long, bolted_direct_call_site_info> bolted_sites;
    const bool debug_bolted_dcall = (std::getenv("XOBO_DCALL_BOLTED_DEBUG") != nullptr);
    size_t debug_samples = 0;
    uint64_t total_direct_in_moved = 0;
    uint64_t target_original_with_moved = 0;
    uint64_t target_moved_entry = 0;
    uint64_t target_unmapped = 0;
    uint64_t rel32_far = 0;

    auto cmd = xobo::Command::create_system_command(env.getValue<std::string>("binaries.objdump", "") + " -d " +
                                                    bolted_binary);
    auto pipe = xobo::Command::open_command_pipe(cmd->description().substr(8));
    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe.get())) {
        uint64_t site = 0;
        uint64_t target = 0;
        uint8_t insn_len = 0;
        if (!decode_direct_call_from_objdump_line(buffer, site, target, insn_len)) continue;

        auto upper = moved_ranges.upper_bound(site);
        if (upper == moved_ranges.begin()) continue;
        --upper;
        const func_info *owner = upper->second;
        uint64_t moved_start = static_cast<uint64_t>(owner->moved_addr);
        uint64_t moved_end = moved_start + static_cast<uint64_t>(owner->moved_size);
        if (site < moved_start || site + insn_len > moved_end) continue;

        ++total_direct_in_moved;
        auto moved_target_it = orig_to_moved.find(target);
        if (moved_target_it == orig_to_moved.end()) {
            if (moved_entries.find(target) != moved_entries.end()) {
                ++target_moved_entry;
            } else {
                ++target_unmapped;
            }
            continue;
        }

        const uint64_t moved_target = moved_target_it->second;
        const int64_t new_rel = static_cast<int64_t>(moved_target) -
                                static_cast<int64_t>(site + insn_len);
        if (!fits_i32(new_rel)) {
            ++rel32_far;
            continue;
        }

        bolted_direct_call_site_info bs;
        bs.owner_orig_func = static_cast<uint64_t>(owner->original_addr);
        bs.owner_moved_func = moved_start;
        bs.offset_in_moved_func = site - moved_start;
        bs.moved_site_addr = site;
        bs.orig_target = target;
        bs.moved_target = moved_target;
        bs.insn_len = insn_len;
        bolted_sites.emplace(static_cast<long>(site), bs);
        ++target_original_with_moved;

        if (debug_bolted_dcall && debug_samples < 20) {
            std::ostringstream oss;
            oss << "bolted_dcall_extract[" << debug_samples << "]"
                << " owner_orig=0x" << std::hex << owner->original_addr
                << " owner_moved=0x" << moved_start
                << " moved_site=0x" << site
                << " offset=0x" << (site - moved_start)
                << " orig_target=0x" << target
                << " moved_target=0x" << moved_target;
            XOBO_INFO(oss.str());
            debug_samples++;
        }
    }

    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    boost::archive::binary_oarchive oa(ofs);
    oa << bolted_sites;

    XOBO_INFO("wrote bolted direct_call_sites: " + out_path +
              " remappable=" + std::to_string(bolted_sites.size()) +
              " total_direct_in_moved=" + std::to_string(total_direct_in_moved) +
              " target_original_with_moved=" + std::to_string(target_original_with_moved) +
              " target_moved_entry=" + std::to_string(target_moved_entry) +
              " target_unmapped=" + std::to_string(target_unmapped) +
              " rel32_far=" + std::to_string(rel32_far));
}

}  // namespace

std::unordered_map<long, func_info> DataProcess::get_func_with_original_addr() {
    std::unordered_map<long, func_info> func_with_addr;
    auto nm_cmd = xobo::Command::create_system_command(env_.getValue<std::string>("binaries.nm", "") + " -S -n " + env_.getValue<std::string>("binaries.server", ""));
    auto pipe = xobo::Command::open_command_pipe(nm_cmd->description().substr(8));
    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe.get())) {
        std::vector<std::string> words = xobo::utils::split_line(buffer);
        // TODO:
        if (words.size() > 3 && (words[2] == "T" || words[2] == "t" || words[2] == "W" || words[2] == "w")) {
        // if (words.size() > 3 && (words[2] == "T" || words[2] == "t")) {
            long addr = xobo::utils::convert_str_2_long(words[0]);
            if (func_with_addr.find(addr) == func_with_addr.end()) {
                func_with_addr[addr] = func_info{
                    .original_addr = addr,
                    .moved_addr = 0,
                    .original_size = xobo::utils::convert_str_2_long(words[1]),
                    .moved_size = 0,
                    .func_name = words[3],
                    .orig_addr_str = words[0],
                    .moved_addr_str = "0"
                };
            }
            
        }
    }
    XOBO_INFO("" + std::to_string(func_with_addr.size()) + " functions in target process");
    return func_with_addr;
}

std::unordered_map<long, func_info> DataProcess::get_unmoved_func(
    const std::unordered_map<long, func_info> &orig_func,
    const std::unordered_map<long, func_info> &bolted_func) {
    std::unordered_map<long, func_info> unmoved_func;
    unmoved_func.reserve(orig_func.size());

    for (const auto &[addr, info] : orig_func) {
        auto it = bolted_func.find(addr);
        if (it == bolted_func.end()) {
            unmoved_func.emplace(addr, info);
        }
    }

    XOBO_INFO("Unmoved functions: " + std::to_string(unmoved_func.size()) + " / " + std::to_string(orig_func.size()));

    return unmoved_func;
}

std::map<long, func_info> DataProcess::change_func_to_heap(const std::unordered_map<long, func_info> &func) {
    // return {func.begin(), func.end()};
    std::map<long, func_info> func_heap;
    for(auto it = func.begin(); it != func.end(); it++){
        func_heap[it->first] = it->second;
    }
    return func_heap;
}

void DataProcess::clean_files() {
    auto safe_remove = [](const std::string &path) {
        try {
            if (std::filesystem::exists(path)) {
                std::filesystem::remove_all(path);
            }
        } catch (const std::filesystem::filesystem_error &e) {
            throw std::runtime_error("File removal failed: " + std::string(e.what()));
        }
    };
    safe_remove(env_.getValue<std::string>("directories.tmp_file.bolted_functions_bin", ""));
    safe_remove(env_.getValue<std::string>("directories.tmp_file.vtable_bin", ""));
    safe_remove(env_.getValue<std::string>("directories.tmp_file.call_sites_bin", ""));
    safe_remove(env_.getValue<std::string>("directories.tmp_file.unmoved_func_bin", ""));
    safe_remove(env_.getValue<std::string>("directories.tmp_file.bolted_func_map_bin", "")); // TODO
    safe_remove(env_.getValue<std::string>("directories.tmp_data_dir", "") + "direct_call_sites_bolted.bin");
    // safe_remove(env_.getValue<std::string>("directories.tmp_file.indirect_call_sites_bin", "")); // 这个无法删除，并不是tracer进程生成的，而是ExtractIndirectCallSites进程生成的 
}

std::vector<long> DataProcess::get_moved_addr_to_array(const std::unordered_map<long, func_info> &func) {
    std::vector<long> addr_vec;
    for (auto it = func.begin(); it!=func.end(); it++){
        addr_vec.push_back(it->second.moved_addr);
    }
    return addr_vec;
}

std::unordered_map<long, func_info> DataProcess::get_func_in_call_stack(
    const std::vector<unw_word_t> &call_stack_ips,
    std::map<long, func_info> unmoved_func_heap) {
    std::unordered_map<long, func_info> func_in_call_stack;

    for (const auto &ip : call_stack_ips) {
        auto it_low = unmoved_func_heap.lower_bound(ip);
        if (it_low != unmoved_func_heap.end()) {
            auto it = prev(it_low);
            if (it!=unmoved_func_heap.end()){
                func_in_call_stack[it->first] = it-> second;
            }
        }
    }

    XOBO_INFO("number of functions in call stack: " + std::to_string(func_in_call_stack.size()));

    return func_in_call_stack;
}

std::unordered_map<long, func_info> DataProcess::get_unmoved_func_not_in_call_stack(
    const std::unordered_map<long, func_info> &func_in_call_stack,
    const std::unordered_map<long, func_info> &unmoved_func) {
    std::unordered_map<long, func_info> unmoved_func_not_in_call_stack;

    for (auto it=unmoved_func.begin(); it!=unmoved_func.end(); it++){
        if (func_in_call_stack.find(it->first)==func_in_call_stack.end()){
            unmoved_func_not_in_call_stack[it->first] = it->second;
        }
    }
    return unmoved_func_not_in_call_stack;
}

std::vector<long> DataProcess::get_keys_to_array(const std::unordered_map<long, func_info> &func) {
    std::vector<long> addr_vec;

    for (auto it = func.begin(); it!=func.end(); it++){
        addr_vec.push_back(it->first);
    }

    return addr_vec;
}

void DataProcess::extract_call_sites_to_file(std::unordered_map<long, func_info> func_in_call_stack, 
                                                std::unordered_map<long, call_site_info> call_sites,
                                                std::unordered_map<long, std::vector<long>> call_sites_list) {
    auto file_path = env_.getValue<std::string>("directories.tmp_file.call_sites_bin", "");
    FILE *fp = fopen(file_path.c_str(), "w");
    xobo::call_site_utils::extract_call_sites(
        fp,
        bolted_func_,
        func_in_call_stack,
        call_sites,
        call_sites_list);
}

void DataProcess::pre_process(pid_t target_pid, std::unordered_map<long, xobo::func_info> bolted_func) {
    clean_files();
    bolted_func_ = std::move(bolted_func);
    std::unordered_map<long, func_info> func_with_addr = get_func_with_original_addr();
    unmoved_func_ = get_unmoved_func(func_with_addr, bolted_func_);
    func_heap_ = change_func_to_heap(func_with_addr);
    addr_bolted_func_ = get_moved_addr_to_array(bolted_func_);
    xobo::write_functions(env_.getValue<std::string>("directories.tmp_file.bolted_binary", "").c_str(),
                                        env_.getValue<std::string>("directories.tmp_file.bolted_functions_bin", "").c_str(),
                                        addr_bolted_func_.data(),
                                        addr_bolted_func_.size());
#ifdef DEBUG_INFO
    XOBO_INFO("writed BOLTed functions to bolted_functions.bin");
#endif
    xobo::process_vtables(env_.getValue<std::string>("directories.tmp_file.bolted_binary", "").c_str(),
                          std::to_string(target_pid),
                          env_.getValue<std::string>("directories.tmp_file.vtable_bin", "").c_str());
#ifdef DEBUG_INFO
    XOBO_INFO("writed vtables to vtable.bin");
#endif
    
    // [TODO]：Write bolted function map (orig -> moved) to a compact binary file for preload.
    try {
        std::string map_path = env_.getValue<std::string>("directories.tmp_file.bolted_func_map_bin", "");
        if (!map_path.empty()) {
            std::ofstream ofs(map_path, std::ios::binary | std::ios::trunc);
            if (ofs) {
                uint64_t count = bolted_func_.size();
                ofs.write(reinterpret_cast<const char *>(&count), sizeof(count));
                // 把tracer进程前面生成的映射表写入到二进制文件中
                for (const auto &p : bolted_func_) {
                    uint64_t orig = static_cast<uint64_t>(p.first);
                    uint64_t moved = static_cast<uint64_t>(p.second.moved_addr);
                    ofs.write(reinterpret_cast<const char *>(&orig), sizeof(orig));
                    ofs.write(reinterpret_cast<const char *>(&moved), sizeof(moved));
                }
                ofs.close();
                try {
                    std::ostringstream oss;
                    oss << "wrote bolted_func_map_bin: " << map_path << " count=" << count;
                    XOBO_INFO(oss.str());
                    // tracer端检验生成并写入的映射表内容是否正确，打印前10个样例即可，每个样例包含函数映射前后的地址
                    int sample = 0;
                    for (const auto &p : bolted_func_) {
                        if (sample++ >= 10) break;
                        std::ostringstream s2;
                        s2 << "bolted_map sample: orig=0x" << std::hex << p.first << " moved=0x" << std::hex << p.second.moved_addr;
                        XOBO_INFO(s2.str());
                    }
                } catch (...) {
                    // avoid throwing from cleanup/logging
                }
            } else {
                XOBO_ERROR("failed to open bolted_func_map_bin for writing: " + map_path);
            }
        }
    } catch (const std::exception &e) {
        XOBO_ERROR("exception when writing bolted_func_map_bin: " + std::string(e.what()));
    }

    write_bolted_direct_call_sites(env_, bolted_func_);
}

bool DataProcess::reuse_bolt_artifacts() {
    const std::string map_path = env_.getValue<std::string>("directories.tmp_file.bolted_func_map_bin", "");
    std::ifstream ifs(map_path, std::ios::binary);
    if (!ifs) {
        XOBO_ERROR("XOBO_REUSE_BOLT=1 but bolted_func_map.bin is missing: " + map_path);
        return false;
    }

    uint64_t count = 0;
    if (!ifs.read(reinterpret_cast<char *>(&count), sizeof(count))) {
        XOBO_ERROR("failed to read bolted_func_map count: " + map_path);
        return false;
    }

    bolted_func_.clear();
    bolted_func_.reserve(static_cast<size_t>(count));
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t orig = 0;
        uint64_t moved = 0;
        if (!ifs.read(reinterpret_cast<char *>(&orig), sizeof(orig)) ||
            !ifs.read(reinterpret_cast<char *>(&moved), sizeof(moved))) {
            XOBO_ERROR("truncated bolted_func_map entry: " + map_path);
            bolted_func_.clear();
            return false;
        }
        if (orig == 0 || moved == 0) continue;
        bolted_func_[static_cast<long>(orig)] = func_info{
            .original_addr = static_cast<long>(orig),
            .moved_addr = static_cast<long>(moved),
            .original_size = 0,
            .moved_size = 0,
            .func_name = "",
            .orig_addr_str = "",
            .moved_addr_str = ""
        };
    }

    std::unordered_map<long, func_info> func_with_addr = get_func_with_original_addr();
    unmoved_func_ = get_unmoved_func(func_with_addr, bolted_func_);
    func_heap_ = change_func_to_heap(func_with_addr);

    XOBO_INFO("reused BOLT artifacts: bolted_func_map entries=" +
              std::to_string(bolted_func_.size()));
    return !bolted_func_.empty();
}

void DataProcess::post_process(std::vector<unw_word_t> call_stack_ips, 
                                std::unordered_map<long, call_site_info> call_sites,
                                std::unordered_map<long, std::vector<long>> call_sites_list) {
    std::unordered_map<long, func_info> func_in_call_stack = get_func_in_call_stack(call_stack_ips, func_heap_);
    std::unordered_map<long, func_info> unmoved_func_not_in_call_stack =
        get_unmoved_func_not_in_call_stack(func_in_call_stack, unmoved_func_);
    addr_unmoved_func_not_in_call_stack_ = get_keys_to_array(unmoved_func_not_in_call_stack);
    xobo::write_functions(env_.getValue<std::string>("directories.tmp_file.bolted_binary", "").c_str(),
                                        env_.getValue<std::string>("directories.tmp_file.unmoved_func_bin", "").c_str(),
                                        addr_unmoved_func_not_in_call_stack_.data(),
                                        addr_unmoved_func_not_in_call_stack_.size());
#ifdef DEBUG_INFO
    XOBO_INFO("writed unmoved functions to unmoved_func.bin");
#endif
    extract_call_sites_to_file(func_in_call_stack, call_sites, call_sites_list);
}

}  // namespace xobo
