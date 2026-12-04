#pragma once
#include <libunwind-ptrace.h>
#include <libunwind.h>

#include <string>

#include "xobo/Analysis/ExtractMachineCode.hpp"
#include "xobo/Core/Runtime.hpp"
#include "xobo/Utils/Utils.hpp"

namespace xobo {

class DataProcess {
   public:
    explicit DataProcess(RuntimeEnvironment &env) : env_(env) {}
    DataProcess();

    void pre_process(pid_t target_pid, std::unordered_map<long, xobo::func_info> bolted_func);
    bool reuse_bolt_artifacts();
    void post_process(std::vector<unw_word_t> call_stack_ips,
                        std::unordered_map<long, call_site_info> call_sites,
                        std::unordered_map<long, std::vector<long>> call_sites_list);

   private:
    xobo::RuntimeEnvironment env_;
    std::unordered_map<long, func_info> bolted_func_;
    std::vector<long> addr_bolted_func_;  // write to bolted_functions_bin
    std::unordered_map<long, func_info> unmoved_func_;
    std::map<long, func_info> func_heap_;
    std::vector<long> addr_unmoved_func_not_in_call_stack_;  // write to unmoved_func_bin

    void clean_files();
    std::unordered_map<long, func_info> get_func_with_original_addr();
    std::unordered_map<long, func_info> get_unmoved_func(
        const std::unordered_map<long, func_info> &orig_func,
        const std::unordered_map<long, func_info> &bolted_func);
    std::map<long, func_info> change_func_to_heap(const std::unordered_map<long, func_info> &func);
    std::vector<long> get_moved_addr_to_array(const std::unordered_map<long, func_info> &func);
    std::unordered_map<long, func_info> get_func_in_call_stack(const std::vector<unw_word_t> &call_stack_ips,
                                                                   std::map<long, func_info> unmoved_func_heap);
    std::unordered_map<long, func_info> get_unmoved_func_not_in_call_stack(
        const std::unordered_map<long, func_info> &func_in_call_stack,
        const std::unordered_map<long, func_info> &unmoved_func);
    std::vector<long> get_keys_to_array(const std::unordered_map<long, func_info> &func);
    void extract_call_sites_to_file(std::unordered_map<long, func_info> func_in_call_stack,
                                    std::unordered_map<long, call_site_info> call_sites,
                                    std::unordered_map<long, std::vector<long>> call_sites_list);
};
}  // namespace xobo
