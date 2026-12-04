#include "xobo/Instrumentation/PtracePause.hpp"

#include <dirent.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <elf.h>

#include <cstring>
#include <filesystem>
#include <iostream>
#include <system_error>
#include <unordered_set>

#define panic(msg)                                                       \
    do {                                                                 \
        fprintf(stderr, "[ERROR] %s:%d: %s\n", __FILE__, __LINE__, msg); \
        std::terminate();                                                \
    } while (0)

std::vector<pid_t> xobo::PtraceController::pause_and_get_tids(pid_t target_pid) {
    std::vector<pid_t> tids;
    std::unordered_set<pid_t> tids_set;
    while (true) {
        std::string path_cpp = "/proc/" + std::to_string(target_pid) + "/task";
        char *path = new char[path_cpp.length() + 1];
        strcpy(path, path_cpp.c_str());

        struct dirent *entry;
        DIR *dir = opendir(path);
        if (dir == NULL) {
            exit(-1);
        }

        bool has_new_tid = false;
        while ((entry = readdir(dir)) != NULL) {
            std::string tid(entry->d_name);
            if (xobo::utils::is_number(tid)) {
                pid_t tid_number = xobo::utils::convert_str_2_int(tid);
                if (tids_set.find(tid_number) == tids_set.end()) {
                    tids.push_back((pid_t)tid_number);
                    tids_set.insert(tid_number);
                    has_new_tid = true;
                }
            }
        }
        closedir(dir);
        if (!has_new_tid) break;
    }
    for (unsigned i = 0; i < tids.size(); i++) {
        ptrace(PTRACE_ATTACH, tids[i], 0, 0);
    }

    for (unsigned i = 0; i < tids.size(); i++) {
        int status;
        waitpid(tids[i], &status, 0);
    }
    return tids;
}

std::vector<unw_word_t> xobo::PtraceController::unwind_call_stack(const std::vector<pid_t> &tids) {
    std::vector<unw_word_t> call_stack;

    for (pid_t tid : tids) {
        unw_addr_space_t as = unw_create_addr_space(&_UPT_accessors, 0);
        if (!as) panic("unw_create_addr_space failed");

        struct UPT_info *ui = (struct UPT_info*)_UPT_create(tid);
        if (!ui) panic("_UPT_create failed");

        unw_cursor_t cursor;
        if (int rc = unw_init_remote(&cursor, as, ui); rc != 0) {
            const char *err =
                (rc == UNW_EINVAL)
                    ? "UNW_EINVAL"
                    : (rc == UNW_EUNSPEC) ? "UNW_EUNSPEC" : (rc == UNW_EBADREG) ? "UNW_EBADREG" : "UNKNOWN";
            panic(err);
        }

        do {
            unw_word_t ip;
            unw_get_reg(&cursor, UNW_REG_IP, &ip);
            call_stack.push_back(ip);
        } while (unw_step(&cursor) > 0);

        _UPT_destroy(ui);
    }
    return call_stack;
}

// bool xobo::PtraceController::ptrace_single_step(pid_t tid, void *lib_addr, ThreadState &s){
//     // setting the IP points to function in library
//     struct iovec io_regs;
//     io_regs.iov_base = &s.regs;
//     io_regs.iov_len = sizeof(s.regs);
//     struct iovec io_old_regs;
//     io_old_regs.iov_base = &s.old_regs;
//     io_old_regs.iov_len = sizeof(s.old_regs);
//     struct iovec io_fregs;
//     io_fregs.iov_base = &s.fregs;
//     io_fregs.iov_len = sizeof(s.fregs);

//     if (ptrace(PTRACE_GETREGSET, tid, (void *)NT_PRSTATUS, &io_regs)){
//         fprintf(stderr, "Error getting register set: %s\n", strerror(errno));
//         exit(-1);
//     }
//     if (ptrace(PTRACE_GETREGSET, tid, (void *)NT_PRFPREG, &io_fregs)){
//         fprintf(stderr, "Error getting fp register set: %s\n", strerror(errno));
//         exit(-1);
//     }

//     s.old_regs = s.regs;
//     s.regs.rip = (long)lib_addr;
//     s.regs.rsp = ((s.regs.rsp - 256) & 0xFFFFFFFFFFFFFFF0) - 8;
//     if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRSTATUS, &io_regs)){
//         fprintf(stderr, "Error getting register set: %s\n", strerror(errno));
//         exit(-1);
//     }
//     if (ptrace(PTRACE_GETREGSET, tid, (void *)NT_PRSTATUS, &io_regs)){
//         fprintf(stderr, "Error getting register set: %s\n", strerror(errno));
//         exit(-1);
//     }

//     int status;
//     ptrace(PTRACE_SINGLESTEP, tid, NULL, 0);
//     waitpid(tid, &status, 0);

//     if (!WIFSTOPPED(status)){
//         if (WIFEXITED(status)){
//             int num = WEXITSTATUS(status);
//             printf("[tracer][error] tracee exits normally, exit num = %d\n", num);
//         }
//         if (WIFSIGNALED(status)){
//             int num = WTERMSIG(status);
//             printf("[tracer][error] tracee deliviers a signal, sig num = %d\n", num);
//         }
//         exit(-1);
//     }else{
//         int sig = WSTOPSIG(status);
//         if (sig != SIGTRAP){
//             char *sig_str = strdup(strsignal(sig));
//             if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRSTATUS, &io_old_regs)){
//                 fprintf(stderr, "Error setting register set: %s\n", strerror(errno));
//                 exit(-1);
//             }
//             if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRFPREG, &io_fregs)){
//                 fprintf(stderr, "Error setting fp register set: %s\n", strerror(errno));
//                 exit(-1);
//             }
//             return false;
//         }
//     }
//     if (ptrace(PTRACE_GETREGSET, tid, (void *)NT_PRSTATUS, &io_regs)){
//         fprintf(stderr, "Error getting register set: %s\n", strerror(errno));
//         exit(-1);
//     }

//     //struct user_regs_struct *regs_new=(struct user_regs_struct *)io_regs.iov_base;
//     if (s.regs.rip <= (long long unsigned)lib_addr){
//         if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRSTATUS, &io_old_regs)){
//             fprintf(stderr, "Error setting register set: %s\n", strerror(errno));
//             exit(-1);
//         }
//         if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRFPREG, &io_fregs)){
//             fprintf(stderr, "Error setting fp register set: %s\n", strerror(errno));
//             exit(-1);
//         }

// #ifdef DEBUG_INFO
//         printf("---------------------------------\n");
// #endif
//         return false;
//     }
//     return true;
// }

// void xobo::PtraceController::ptrace_cont(pid_t tid, ThreadState &s){
//     struct iovec io_regs;
//     io_regs.iov_base = &s.regs;
//     io_regs.iov_len = sizeof(s.regs);
//     struct iovec io_old_regs;
//     io_old_regs.iov_base = &s.old_regs;
//     io_old_regs.iov_len = sizeof(s.old_regs);
//     struct iovec io_fregs;
//     io_fregs.iov_base = &s.fregs;
//     io_fregs.iov_len = sizeof(s.fregs);
//     printf("[tracer] after a PTRACE_SINGLESTEP, do a PTRACE_CONT\n");
//     int status;
//     ptrace(PTRACE_CONT, tid, NULL, NULL);
//     int threadid = waitpid(tid, &status, 0);
//     if (!WIFSTOPPED(status)){
//         printf("[tracer][error] thread %d delivers a non-SIGSTOP signal\n", threadid);
//         if (WIFEXITED(status)){
//             int num = WEXITSTATUS(status);
//             printf("[tracer][error] tracee exits normally, exit num = %d\n", num);}
//         if (WIFSIGNALED(status)){
//             int num = WTERMSIG(status);
//             printf("[tracer][error] tracee exits by signal, sig num = %d\n", num);
//         }
//         exit(-1);
//     }else{
//         int sig = WSTOPSIG(status);
//         char *sig_str = strdup(strsignal(sig));
//         if (sig != SIGSTOP){
//             printf("[tracer][error] after PTRACE_CONT, thread %d delivers a non-SIGSTOP signal: %s\n", threadid, sig_str);
//             if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRSTATUS, &io_old_regs)){
//                 fprintf(stderr, "Error setting register set: %s\n", strerror(errno));
//                 exit(-1);
//             }
//             if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRFPREG, &io_fregs)){
//                 fprintf(stderr, "Error setting fp register set: %s\n", strerror(errno));
//                 exit(-1);
//             }
//             return;
//         }
//         if (ptrace(PTRACE_GETREGSET, tid, (void *)NT_PRSTATUS, &io_regs)){
//             fprintf(stderr, "Error getting register set: %s\n", strerror(errno));
//             exit(-1);
//         }
// #ifdef DEBUG_INFO
//         printf("[tracer] after PTRACE_CONT, tracee delivers a signal %s\n", sig_str);
//         printf("[tracer] PC = %llx\n", s.regs.rip);
// #endif
//     }
//     if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRSTATUS, &io_old_regs)){
//         fprintf(stderr, "Error setting register set: %s\n", strerror(errno));
//         exit(-1);
//     }
//     if (ptrace(PTRACE_SETREGSET, tid, (void *)NT_PRFPREG, &io_fregs)){
//         fprintf(stderr, "Error setting fp register set: %s\n", strerror(errno));
//         exit(-1);
//     }
//     printf("[tracer] machine code insertion finishes!\n");
//     return;
// }


bool xobo::PtraceController::ptrace_single_step(pid_t tid, void *lib_addr, ThreadState &s) {
    // setting the IP points to function in library
    ptrace(PTRACE_GETREGS, tid, NULL, &s.regs);
    ptrace(PTRACE_GETFPREGS, tid, NULL, &s.fregs);
    s.old_regs = s.regs;
    s.regs.rip = (long)lib_addr;
    s.regs.rsp = ((s.regs.rsp - 256) & 0xFFFFFFFFFFFFFFF0) - 8;

    if (ptrace(PTRACE_SETREGS, tid, NULL, &s.regs) != 0) {
        XOBO_ERROR("error in PTRACE_SETREGS");
        exit(-1);
    }

    ptrace(PTRACE_GETREGS, tid, NULL, &s.regs);
    int status;
    ptrace(PTRACE_SINGLESTEP, tid, NULL, 0);
    waitpid(tid, &status, 0);

    if (!WIFSTOPPED(status)) {
        if (WIFEXITED(status)) {
            int num = WEXITSTATUS(status);
            XOBO_ERROR("tracee exits normally, exit num = " + std::to_string(num));
        }
        if (WIFSIGNALED(status)) {
            int num = WTERMSIG(status);
            XOBO_ERROR("tracee deliviers a signal, sig num = " + std::to_string(num));
        }
        exit(-1);
    } else {
        int sig = WSTOPSIG(status);
        if (sig != SIGTRAP) {
            char *sig_str = strdup(strsignal(sig));

            // XOBO_ERROR("tracee deliver a signal " + std::string(sig_str));
            // XOBO_ERROR("this is wrong, the signal delivered should be SIGTRAP");

            if (ptrace(PTRACE_SETREGS, tid, NULL, &s.old_regs) != 0) {
                XOBO_ERROR("error in PTRACE_SETREGS");
                exit(-1);
            }
            if (ptrace(PTRACE_SETFPREGS, tid, NULL, &s.fregs) != 0) {
                XOBO_ERROR("error in PTRACE_SETFPREGS");
                exit(-1);
            }
            return false;
        }
    }
    ptrace(PTRACE_GETREGS, tid, NULL, &s.regs);
#ifdef DEBUG_INFO
    std::cout << "[XOBO] receive SIGSTOP from tracee (lib code), tracee finished a SINGLESTEP!" << std::endl;
    std::cout << "[XOBO] after SINGLESTEP, RIP = " << s.regs.rip << std::endl;
#endif
    if (s.regs.rip <= (long long unsigned)lib_addr) {
        if (ptrace(PTRACE_SETREGS, tid, NULL, &s.old_regs) != 0) {
            XOBO_ERROR("error in PTRACE_SETREGS");
            exit(-1);
        }
        if (ptrace(PTRACE_SETFPREGS, tid, NULL, &s.fregs) != 0) {
            XOBO_ERROR("error in PTRACE_SETFPREGS");
            exit(-1);
        }
#ifdef DEBUG_INFO
        std::cout << "----------------------------------" << std::endl;
#endif
        return false;
    }
    return true;
}

void xobo::PtraceController::ptrace_cont(pid_t tid, ThreadState &s) {
    XOBO_INFO("after a PTRACE_SINGLESTEP, do a PTRACE_CONT");
    int status;
    ptrace(PTRACE_CONT, tid, NULL, NULL);
    int threadid = waitpid(tid, &status, 0); // tracee线程实际在跑insert_machine_code()，当raise(SIGSTOP)时 

    if (!WIFSTOPPED(status)) {
        XOBO_ERROR("thread " + std::to_string(threadid) + " delivers a non-SIGSTOP signal");
        if (WIFEXITED(status)) {
            int num = WEXITSTATUS(status);
            XOBO_ERROR("tracee exits normally, exit num = " + std::to_string(num));
        }
        if (WIFSIGNALED(status)) {
            int num = WTERMSIG(status);
            XOBO_ERROR("tracee exits by signal, sig num = " + std::to_string(num));
        }
        exit(-1);
    } else {
        int sig = WSTOPSIG(status);
        char *sig_str = strdup(strsignal(sig));
        if (sig != SIGSTOP) {
            XOBO_ERROR("after PTRACE_CONT, thread " + std::to_string(threadid) + " delivers a non-SIGSTOP signal: " + std::string(sig_str));
            if (ptrace(PTRACE_SETREGS, tid, NULL, &s.old_regs) != 0) {
                XOBO_ERROR("error in PTRACE_SETREGS");
                exit(-1);
            }
            if (ptrace(PTRACE_SETFPREGS, tid, NULL, &s.fregs) != 0) {
                XOBO_ERROR("error in PTRACE_SETFPREGS");
                exit(-1);
            }
            return;
        }
        ptrace(PTRACE_GETREGS, tid, NULL, &s.regs);

        XOBO_INFO("after PTRACE_CONT, tracee delivers a signal " + std::string(sig_str));
        XOBO_INFO("RIP = " + std::to_string(s.regs.rip));
    }
    if (ptrace(PTRACE_SETREGS, tid, NULL, &s.old_regs) != 0) {
        XOBO_ERROR("error in setting registers of the target process");
        exit(-1);
    }
    if (ptrace(PTRACE_SETFPREGS, tid, NULL, &s.fregs) != 0) {
        XOBO_ERROR("error in setting floating point registers of the target process");
        exit(-1);
    }
    XOBO_INFO("machine code insertion finishes!");
    return;
}

void xobo::PtraceController::instrument_process(std::vector<pid_t> tids, void *lib_addr_) {
    PtraceController controller;

    std::vector<pid_t> tids_have_code_insertion;
    PtraceController::ThreadState state;

    for (pid_t tid : tids) {
        if (!controller.ptrace_single_step(tid, lib_addr_, state)) continue;
        controller.ptrace_cont(tid, state);
        break;
    }

    for (pid_t tid : tids) {
        ptrace(PTRACE_DETACH, tid, nullptr, nullptr);
    }
}
