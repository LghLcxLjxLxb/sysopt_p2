# XOBO: X86-64 Online Binary Optimizer

## Table of Contents
- [Introduction](#introduction)
- [Project Overview](#project-overview)
- [Architecture](#architecture)
- [Core Components](#core-components)
  - [Driver Module](#driver-module)
  - [Core Module](#core-module)
  - [Instrumentation Module](#instrumentation-module)
  - [Analysis Module](#analysis-module)
  - [Utils Module](#utils-module)
- [How XOBO Works](#how-xobo-works)
- [Setup and Usage](#setup-and-usage)
- [Examples](#examples)
- [Technical Details](#technical-details)
- [Glossary](#glossary)

## Introduction

XOBO (X86-64 Online Binary Optimizer) is a sophisticated tool that optimizes running programs without requiring them to be recompiled or restarted. Refactoring upon the OCOLOS framework, XOBO has been redesigned to specifically support the X86-64 instruction set architecture, offering user-friendliness, nice-modularity, and low stop-of-the-world time.

XOBO stands out from traditional optimization tools because it works "online" - meaning it can optimize software in runtime. This is extremely valuable for long-running server applications like databases, where downtime can be costly.

## Project Overview

### What is XOBO?

XOBO is an online code layout optimization system for the X86-64 platform. It can optimize unmodified applications at runtime without requiring any source code modifications, recompilation, or application restarts.

### What Problems Does XOBO Solve?

Modern server applications often run continuously for long periods. Over time, performance can degrade due to suboptimal code layout. Traditional optimization methods require stopping the application, which can lead to:
- Service interruptions
- Lost transactions or connections
- Downtime costs

XOBO solves these problems by:
1. Analyzing the running application to identify performance bottlenecks
2. Creating optimized versions of the critical code sections
3. Seamlessly replacing the original code with optimized versions at runtime
4. Doing all of this with little stop-of-the-world time, and bring negligible performance overhead during replacement

### Core Features

- **Non-intrusive optimization**: Works with unmodified binaries
- **Runtime code replacement**: No application downtime required
- **Performance profiling**: Uses Linux perf to identify hot code paths
- **BOLT integration**: Leverages LLVM's Binary Optimization and Layout Tool for optimizations
- **Thread-aware**: Safely deals with multi-threaded applications

## Architecture

XOBO consists of several interconnected modules that work together to analyze and optimize running applications. The high-level architecture includes:

```
┌────────────────┐     ┌────────────────┐     ┌────────────────┐
│  Target Binary │────>│  XOBO Analyzer │────>│  BOLT Optimizer│
└────────────────┘     └────────────────┘     └────────────────┘
                               │                      │
                               ▼                      ▼
                       ┌────────────────┐    ┌────────────────┐
                       │ Code Extractor │<───│ Optimized Code │
                       └────────────────┘    └────────────────┘
                               │
                               ▼
                       ┌────────────────┐
                       │Runtime Inserter│
                       └────────────────┘
                               │
                               ▼
                       ┌────────────────┐
                       │Optimized Binary│
                       └────────────────┘
```

### Component Interaction Flow

1. The **XOBO Analyzer** examines the target binary (e.g., MySQL server)
2. Performance data is collected and fed to the **BOLT Optimizer**
3. BOLT generates optimized versions of frequently used functions
4. The **Code Extractor** prepares the optimized code for insertion
5. The **Runtime Inserter** safely replaces the original code with optimized versions
6. The target application continues running with improved performance

## Core Components

XOBO's functionality is organized into several key modules, each responsible for specific aspects of the optimization process.

### Driver Module

The Driver module contains the entry points for the XOBO system and orchestrates the entire optimization process.

#### Key Files:
- **ExtractCallSites.cpp**: Extracts call site information from the target binary
- **Tracer.cpp**: The main application that manages the optimization process

#### Key Classes:
- **TracerProcess**: Orchestrates the optimization and code replacement process

#### Example (from Tracer.cpp):
```cpp
void TracerProcess::run() {
    spawn_target_process();
    lib_addr_ = communication::get_library_address(server.descriptor());
    std::thread t = std::thread(communication::send_data_path,
                                env_.getValue<std::string>("directories.tmp_data_dir", ""),
                                18000);
    std::unordered_map<uint64_t, xobo::func_info> bolted_func = create_BOLT();
    pause_and_inject(bolted_func);
    t.join();
}
```

This method in the TracerProcess class:
1. Spawns the target process (e.g., a MySQL server)
2. Gets the address of the optimization library
3. Creates optimized functions using BOLT
4. Pauses the target process and injects the optimized code

### Core Module

The Core module provides fundamental functionality for the optimization process, including communication, infrastructure management, and runtime operations.

#### Key Files:
- **Communication.cpp**: Handles communication between XOBO components
- **Infrastructure.cpp**: Provides data structures and utilities for optimization
- **Runtime.cpp**: Manages runtime aspects of the optimization process
- **WriteFiles.cpp**: Handles file operations for storing optimization data

#### Key Classes:
- **DataProcess**: Processes function information and manages optimization data
- **RuntimeEnvironment**: Provides access to the runtime configuration

#### Example (from Infrastructure.cpp):
```cpp
void DataProcess::pre_process(pid_t target_pid, std::unordered_map<uint64_t, xobo::func_info> bolted_func) {
    clean_files();
    bolted_func_ = std::move(bolted_func);
    std::unordered_map<uint64_t, func_info> func_with_addr = get_func_with_original_addr();
    unmoved_func_ = get_unmoved_func(func_with_addr, bolted_func_);
    func_heap_ = change_func_to_heap(func_with_addr);
    addr_bolted_func_ = get_moved_addr_to_array(bolted_func_);
    // write bolted_func_ to bolted_functions_bin
    xobo::ElfProcessor::write_functions(
        env_.getValue<std::string>("directories.tmp_file.bolted_binary", "").c_str(),
        env_.getValue<std::string>("directories.tmp_file.bolted_functions_bin", "").c_str(),
        addr_bolted_func_.data(),
        addr_bolted_func_.size());
}
```

This method prepares the optimization process by:
1. Cleaning temporary files
2. Getting information about functions in the target binary
3. Identifying which functions will be optimized (bolted)
4. Preparing data structures for code replacement
5. Writing optimized functions to binary files for later insertion

### Instrumentation Module

The Instrumentation module handles the actual process of pausing the target application and replacing code segments at runtime.

#### Key Files:
- **PtracePause.cpp**: Uses the ptrace system call to safely pause and manipulate the target process
- **ReplaceFunction.cpp**: Handles the mechanics of replacing original functions with optimized ones

#### Key Classes:
- **PtraceController**: Controls the target process using ptrace for code replacement

#### Example (from PtracePause.cpp):
```cpp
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
```

This function:
1. Finds all threads in the target process
2. Attaches to each thread using ptrace
3. Waits for the threads to stop
4. Returns the thread IDs for further manipulation

### Analysis Module

The Analysis module is responsible for analyzing the target binary and its performance characteristics to guide the optimization process.

#### Key Files:
- **Benchmark.cpp**: Handles performance benchmarking of the target application
- **ExtractMachineCode.cpp**: Extracts machine code from the target binary for analysis

#### Key Features:
- Performance profiling
- Code extraction and analysis
- Identification of optimization candidates

### Utils Module

The Utils module provides common utilities and helper functions used throughout the XOBO system.

#### Key Files:
- **Utils.cpp**: Contains general utility functions
- **CommandPattern.cpp**: Implements the command pattern for operations

#### Key Features:
- String manipulation
- File operations
- Command execution
- Data conversion utilities

## How XOBO Works

XOBO optimizes running applications through a multi-stage process:

### 1. Initialization and Configuration

XOBO starts by reading its configuration file (`config.json`), which specifies:
- Paths to required binaries (perf, objdump, BOLT tools)
- The target server binary (e.g., mysqld)
- Commands to start the server and run benchmarks
- Optimization parameters

### 2. Call Site Extraction

The `ExtractCallSites` executable analyzes the target binary to identify all call sites. This information is essential for correctly optimizing function calls.

### 3. Server Launch and Profiling

The `Tracer` executable:
1. Launches the target server process
2. Runs benchmarks to generate realistic workloads
3. Uses Linux perf to collect performance data

### 4. Code Optimization with BOLT

XOBO uses LLVM's Binary Optimization and Layout Tool (BOLT) to:
1. Analyze the performance data
2. Create optimized versions of frequently used functions
3. Generate a new binary with improved code layout

### 5. Runtime Code Replacement

The most critical phase is the actual code replacement:
1. XOBO pauses all threads in the target process using ptrace (all threads are in the same thread group)
2. Try and find a safe thread to execute the code replacement dynamic library (libReplacement.so), see `PtraceController::ptrace_single_step` for more details
3. Carefully replaces original functions with optimized versions, see `ReplaceFunction.cpp` for details
4. Resumes execution of all threads

### 6. Continued Execution

The target application continues running with the optimized code, resulting in improved performance without any service interruption.

## Setup and Usage

### Prerequisites

Before using XOBO, you'll need to install several dependencies:
- Linux Perf: `sudo apt-get install linux-tools-common linux-tools-generic`
- libunwind (1.7+ version): [https://github.com/libunwind/libunwind](https://github.com/libunwind/libunwind)
- binutils (for objdump): [https://ftp.gnu.org/gnu/binutils/](https://ftp.gnu.org/gnu/binutils/)
- boost: `sudo apt-get install libboost-all-dev`

### Installing BOLT

XOBO requires a customized version of LLVM's BOLT tool:

```bash
git clone git@github.com:lyf-g/llvm.git
cd llvm
mkdir build && cd build
cmake -G "Unix Makefiles" ../llvm -DLLVM_TARGETS_TO_BUILD="X86;AArch64" -DLLVM_ENABLE_ZLIB=ON -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_ASSERTIONS=ON -DLLVM_ENABLE_PROJECTS="clang;lld;bolt" 
make
```

### Building XOBO

To build XOBO:

```bash
git clone git@github.com:lyf-g/xobo.git
cd xobo
mkdir build && cd build
cmake ..
make
```

This will produce two executables (`Tracer` and `ExtractCallSites`) and one shared library (`libReplacement.so`).

### Configuration

Edit the `config.json` file to specify:
- Paths to required binaries
- The target application
- Benchmark commands
- Temporary data directory
- Optimization parameters

Example configuration:
```json
{
    "binaries": {
        "perf": "/usr/bin/perf",
        "nm": "/usr/local/bin/nm",
        "objdump": "/usr/bin/objdump",
        "perf2bolt": "/path/to/perf2bolt",
        "llvm-bolt": "/path/to/llvm-bolt",
        "server": "/path/to/mysqld"
    },
    "directories": {
        "tmp_data_dir": "/path/to/data/dir/",
        "lib": "/path/to/build/lib/"
    },
    "commands": {
        "server_cmd": "/path/to/mysqld --user=root",
        "init_benchmark_cmd": "/usr/bin/sysbench ... prepare",
        "run_benchmark_cmd": "/usr/bin/sysbench ... run"
    },
    "generals": {
        "perf_profile_time": "60",
        "LBR": false,
        "BOLT_Param": [
            "-reorder-blocks=ext-tsp",
            "-reorder-functions=hfsort+",
            "-split-functions=0",
            "-dyno-stats"
        ]
    }
}
```

### Running XOBO

1. Extract call sites from the target binary:
   ```bash
   ./bin/ExtractCallSites
   ```

2. Run the tracer to optimize the application:
   ```bash
   ./bin/Tracer
   ```

## Examples

### Optimizing MySQL

XOBO can be used to optimize a running MySQL server. Here's a simplified workflow:

1. Start with a fresh MySQL installation
2. Configure XOBO to point to the MySQL binary
3. Run `ExtractCallSites` to analyze the MySQL binary
4. Start `Tracer`, which will:
   - Launch MySQL
   - Run sysbench to generate a realistic workload
   - Collect performance data
   - Create optimized versions of frequently used functions
   - Replace the original functions with optimized versions
5. MySQL continues running with improved performance

The benchmark results (stored in `build/benchmark_output.txt`) would typically show an improvement in transactions per second after optimization.

## Technical Details

### Code Layout Optimization

Code layout optimization reorganizes the binary code to improve performance by:
- Placing frequently executed code together to improve CPU cache utilization
- Reordering basic blocks to reduce branch mispredictions
- Aligning branch targets to improve instruction fetching
- Optimizing function call sequences

### Ptrace Implementation

XOBO uses the Linux ptrace system call to:
1. Attach to all threads in the target process
2. Pause execution at a safe point
3. Inspect and modify the process's memory
4. Replace original code with optimized versions
5. Resume execution

This requires careful handling of thread states, call stacks, and register values to ensure the process continues running correctly after optimization.

### Call Stack Analysis

Before replacing functions, XOBO analyzes the call stack of all threads to ensure it doesn't replace functions that are currently in use. This is critical for maintaining application stability during optimization.

### Binary Instrumentation

XOBO uses binary instrumentation techniques to:
1. Extract information about the target binary
2. Identify function boundaries and call sites
3. Insert optimized code at runtime
4. Update references to the replaced functions

## Glossary

- **BOLT**: Binary Optimization and Layout Tool, part of the LLVM project
- **Call Site**: A location in the code where a function is called
- **Code Layout**: The arrangement of code in memory, which affects performance
- **LBR**: Last Branch Record, a CPU feature that records branch information
- **OCOLOS**: Online COde Layout Optimization System, the predecessor to XOBO
- **Online Optimization**: Optimizing a program while it's running
- **Ptrace**: A system call that allows one process to control another
- **Thread ID (TID)**: A unique identifier for a thread within a process
- **Unwinding**: The process of inspecting the call stack of a running program
- **X86-64**: The 64-bit version of the x86 instruction set architecture 