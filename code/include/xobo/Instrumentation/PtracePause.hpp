#pragma once
#include <libunwind-ptrace.h>
#include <libunwind.h>
#include <sys/types.h>
#include <sys/user.h>

#include <vector>

#include "xobo/Utils/Utils.hpp"

namespace xobo {
class PtraceController {
   public:
    static std::vector<pid_t> pause_and_get_tids(pid_t target_pid);
    static std::vector<unw_word_t> unwind_call_stack(const std::vector<pid_t> &tids);

    struct ThreadState {
        struct user_regs_struct regs;
        struct user_regs_struct old_regs;
        struct user_fpregs_struct fregs;
    };

    static bool ptrace_single_step(pid_t tid, void *lib_addr, ThreadState &state);
    static void ptrace_cont(pid_t tid, ThreadState &state);
    static void instrument_process(std::vector<pid_t> tids, void *lib_addr_);

};

}  // namespace xobo