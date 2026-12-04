#pragma once
#include "xobo/Utils/Utils.hpp"
#include "boost/boost_serialization.hpp"
#include <cstdio>
#include <unordered_map>
#include <cstdint>
#include <string>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>

namespace xobo {

struct func_info {
    long original_addr;
    long moved_addr;
    long original_size;
    long moved_size;
    std::string func_name;
    std::string orig_addr_str;
    std::string moved_addr_str;
};

namespace call_site_utils {

// 全局开关：是否启用直接调用相关优化（默认关闭，跳过所有处理）
inline bool enable_direct_call_opt = true;

// void extract_call_sites(FILE* pFile, 
//         const std::unordered_map<uint64_t, func_info>& moved_func,
//         const std::unordered_map<uint64_t, func_info>& func_in_call_stack,
//         const std::string call_sites_all_bin_path,
//         const std::string call_sites_list_bin_path);

__attribute__((always_inline)) inline void extract_call_sites(FILE* pFile, 
    const std::unordered_map<long, func_info> &moved_func, 
    const std::unordered_map<long, func_info> &func_in_call_stack, 
    std::unordered_map<long, call_site_info> call_sites, 
    std::unordered_map<long, std::vector<long>> call_sites_list);

__attribute__((always_inline)) inline void extract_call_sites(FILE* pFile, 
                                                                const std::unordered_map<long, func_info> &moved_func, 
                                                                const std::unordered_map<long, func_info> &func_in_call_stack, 
                                                                std::unordered_map<long, call_site_info> call_sites, 
                                                                std::unordered_map<long, std::vector<long>> call_sites_list) {

    if (!enable_direct_call_opt) return; // 跳过所有处理
    // ...existing code...
    for (auto it = moved_func.begin(); it!=moved_func.end(); it++){
        if (call_sites_list.find(it->first)!=call_sites_list.end()){
            std::vector<long> caller_lists = call_sites_list[it->first];
            for (unsigned i=0; i<caller_lists.size(); i++){
                long addr = caller_lists[i];

                long belonged_func = call_sites[addr].belonged_func;
                // if (func_in_call_stack.find(belonged_func)==func_in_call_stack.end()) continue;

                long base_addr = call_sites[addr].next_addr;
                long new_target_addr = it->second.moved_addr;
                long offset = new_target_addr - base_addr;
                std::vector<uint8_t> machine_code_line = xobo::utils::convert_long_2_vec_uint8(offset);
                // write the virtual address + the size of the machine code
                // and machine code itself into a file
                long machine_code_address = addr; // 
                long machine_code_size = (long)(machine_code_line.size()+1);
                fwrite(&machine_code_address, sizeof(long), 1, pFile);
                fwrite(&machine_code_size, sizeof(long), 1, pFile);
                uint8_t buffer[machine_code_line.size()+1]; 
                
                buffer[0]= (uint8_t)232;
                for (unsigned i=0; i<machine_code_line.size(); i++){
                buffer[i+1] = machine_code_line[i];
                }
                fwrite (buffer , sizeof(uint8_t), machine_code_line.size()+1, pFile);

                fflush(pFile);
            }  
        }
    }
}


} // namespace call_site_utils

} // namespace xobo
