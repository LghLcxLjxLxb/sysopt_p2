#pragma once

#include "xobo/Core/Infrastructure.hpp"
#include "xobo/Core/Runtime.hpp"
#include "xobo/Utils/CommandPattern.hpp"
#include "xobo/Utils/Utils.hpp"

class Optimizer {
   public:
    explicit Optimizer(const xobo::RuntimeEnvironment &env);
    void initialize_benchmark();
    void run_benchmark(bool wait_for_completion = false);
    void run_perf_record(int target_pid);
    void run_perf_script();
    void run_perf2bolt();
    std::unordered_map<long, xobo::func_info> run_llvmbolt();

    std::unordered_map<long, xobo::func_info> run(int target_pid);

   private:
    const xobo::RuntimeEnvironment &env_;
    void execute_command(const xobo::Command &cmd) const;
    void wait_for_process(pid_t pid) const;
};
