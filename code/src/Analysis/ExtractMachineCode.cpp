#include "xobo/Analysis/ExtractMachineCode.hpp"

#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>

#include "boost/boost_serialization.hpp"

namespace {
/**
 * @brief write the virtual address and the size of the machine code into the file.write_machine_code.
 */
void write_machine_code(FILE *pFile, uint64_t addr, const std::vector<uint8_t> &machine_code_line) {
    constexpr uint8_t CALL_OPCODE = 0xE8;  // x86 CALL opcode

    std::vector<uint8_t> buffer;
    buffer.reserve(machine_code_line.size() + 1);
    buffer.push_back(CALL_OPCODE);
    buffer.insert(buffer.end(), machine_code_line.begin(), machine_code_line.end());

    const uint64_t size = static_cast<uint64_t>(buffer.size());
    fwrite(&addr, sizeof(addr), 1, pFile);
    fwrite(&size, sizeof(size), 1, pFile);

    fwrite(buffer.data(), sizeof(uint8_t), buffer.size(), pFile);
}
}  // anonymous namespace

// void xobo::call_site_utils::extract_call_sites(FILE *pFile,
//                                                const std::unordered_map<uint64_t, func_info> &moved_func,
//                                                const std::unordered_map<uint64_t, func_info> &func_in_call_stack,
//                                                const std::string call_sites_all_bin_path,
//                                                const std::string call_sites_list_bin_path) {
//     std::unordered_map<uint64_t, call_site_info> call_sites;
//     {
//         std::ifstream filestream(call_sites_all_bin_path, std::ios::binary);
//         boost::archive::binary_iarchive archive(filestream);
//         archive >> call_sites;
//     }

//     std::unordered_map<uint64_t, std::vector<uint64_t>> call_sites_list;
//     {
//         std::ifstream filestream(call_sites_list_bin_path, std::ios::binary);
//         boost::archive::binary_iarchive archive(filestream);
//         archive >> call_sites_list;
//     }

//     for (const auto &[func_addr, func] : moved_func) {
//         if (auto it = call_sites_list.find(func_addr); it != call_sites_list.end()) {
//             for (uint64_t addr : it->second) {
//                 if (auto cs_it = call_sites.find(addr); cs_it != call_sites.end()) {
//                     const auto &cs_info = cs_it->second;

//                     if (!func_in_call_stack.count(cs_info.belonged_func)) continue;

//                     const uint64_t base_addr = cs_info.next_addr;
//                     const uint64_t offset = func.moved_addr - base_addr;
//                     auto machine_code_line = xobo::utils::convert_long_2_vec_uint8(offset);

//                     write_machine_code(pFile, addr, machine_code_line);
//                 }
//             }
//         }
//     }
// }

// __attribute__((always_inline)) inline void xobo::call_site_utils::extract_call_sites(FILE* pFile, 
//                                                                 const std::unordered_map<uint64_t, func_info> &moved_func, 
//                                                                 const std::unordered_map<uint64_t, func_info> &func_in_call_stack, 
//                                                                 const std::string call_sites_all_bin_path, 
//                                                                 const std::string call_sites_list_bin_path) {
//     std::unordered_map<uint64_t, call_site_info> call_sites;
//     {
//         std::ifstream filestream(call_sites_all_bin_path, std::ios::binary);
//         boost::archive::binary_iarchive archive(filestream);
//         archive >> call_sites;
//     }

//     std::unordered_map<uint64_t, std::vector<uint64_t>> call_sites_list;
//     {
//         std::ifstream filestream(call_sites_list_bin_path, std::ios::binary);
//         boost::archive::binary_iarchive archive(filestream);
//         archive >> call_sites_list;
//     }
//     for (auto it = moved_func.begin(); it!=moved_func.end(); it++){
//         if (call_sites_list.find(it->first)!=call_sites_list.end()){
//             std::vector<uint64_t> caller_lists = call_sites_list[it->first];
//             for (unsigned i=0; i<caller_lists.size(); i++){
//                 long addr = caller_lists[i];
//                 long belonged_func = call_sites[addr].belonged_func;
//                 if (func_in_call_stack.find(belonged_func)==func_in_call_stack.end()) continue;

//                 long base_addr = call_sites[addr].next_addr;
//                 long new_target_addr = it->second.moved_addr;
//                 long offset = new_target_addr - base_addr;
//                 std::vector<uint8_t> machine_code_line = xobo::utils::convert_long_2_vec_uint8(offset);
//                 // write the virtual address + the size of the machine code
//                 // and machine code itself into a file
//                 long machine_code_address = addr;
//                 long machine_code_size = (long)(machine_code_line.size()+1);
//                 fwrite(&machine_code_address, sizeof(long), 1, pFile);
//                 fwrite(&machine_code_size, sizeof(long), 1, pFile);
//                 uint8_t buffer[machine_code_line.size()+1];
                
//                 buffer[0]= (uint8_t)232;
//                 for (unsigned i=0; i<machine_code_line.size(); i++){
//                 buffer[i+1] = machine_code_line[i];
//                 }
//                 fwrite (buffer , sizeof(uint8_t), machine_code_line.size()+1, pFile);
//             }  
//         }
//     }
// }